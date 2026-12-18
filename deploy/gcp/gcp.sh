#!/usr/bin/env bash
# AtlasRoute three-host lab on Google Cloud (spec §6.2 layout, adapted to a free-trial project):
#   atlas-exec n2-standard-4, atlas-market n2-standard-2, atlas-collector n2-standard-2
#   (8 vCPUs in all, the free-trial limit), Ubuntu 24.04, one zone, one custom VPC.
# Capture uses classic VPC Packet Mirroring: EXEC <-> MARKET traffic, both directions, is
# cloned to an internal passthrough load balancer whose only backend is COLLECTOR.
# Packet Mirroring delivers the original packets (no GENEVE); Network Security Integration
# (the GENEVE out-of-band path in spec §6.2) is not used.
#
#   ./gcp.sh preflight      account, project, compute API, quota, image, local files
#   ./gcp.sh up             VPC, firewall, the three VMs, root SSH, ssh config, hosts.env
#   ./gcp.sh mirror-up      collector load balancer + Packet Mirroring policy on EXEC
#   ./gcp.sh mirror-check   probe EXEC -> MARKET and show what COLLECTOR receives
#   ./gcp.sh lab            deploy/lab/lab.sh setup, build, bundles, deploy on the GCP hosts
#   ./gcp.sh run [NAME...]  run scenarios (default: all 18) with the GCP capture filter
#   ./gcp.sh verify         check the latest GCP run of each scenario against release-cab2a78
#   ./gcp.sh collect        copy the collector's pcaps into deploy/lab/runs/gcp
#   ./gcp.sh dashboard [stop]  Miguel's dashboard on EXEC following each run live, reached
#                           only through an SSH tunnel: http://localhost:8090 (DASH_PORT)
#   ./gcp.sh status | ssh-config | stop | start
#   ./gcp.sh down [--yes]   collect, then delete every resource this script created
#
# Settings (environment): PROJECT (default: gcloud config), REGION=us-central1,
# ZONE=us-central1-a, SSH_SOURCE (default: this machine's public IP/32), SSH_KEY.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
state="$HOME/.config/atlasroute-gcp"   # hosts.env, ssh.conf, known_hosts (outside the repo: lab.sh rsyncs the repo to EXEC)
runs="$root/deploy/lab/runs/gcp"       # git-ignored, and excluded from lab.sh's rsync
: "${PROJECT:=$(gcloud config get-value project 2>/dev/null || true)}"
: "${REGION:=us-central1}" "${ZONE:=us-central1-a}" "${SSH_KEY:=$HOME/.ssh/id_ed25519}"
: "${EXEC_TYPE:=n2-standard-4}" "${MARKET_TYPE:=n2-standard-2}" "${COLLECTOR_TYPE:=n2-standard-2}"
: "${IMAGE_FAMILY:=ubuntu-2404-lts-amd64}" "${IMAGE_PROJECT:=ubuntu-os-cloud}"
NET=atlas-net SUBNET=atlas-subnet RANGE=10.40.0.0/24
EXEC_IP=10.40.0.10 MARKET_IP=10.40.0.20 COLLECTOR_IP=10.40.0.30
VMS=(atlas-exec atlas-market atlas-collector)
IG=atlas-collector-ig HC=atlas-collector-hc BS=atlas-collector-bs FR=atlas-collector-fr PM=atlas-mirror
CAPTURE_FILTER="host $EXEC_IP and host $MARKET_IP"
SCENARIOS=(first-trade first-trade-t0 two-segment denomination equity-route deep-depth1 deep-depth2
  twap-cl twap-nes vwap-cl vwap-nes refusal fence-uncovered fence-missing late-group
  late-group-within gap-unrecovered gap-post-running)
SUMMARY="$root/evidence/engine-demo/release-cab2a78/summary.json"
: "${DASH_PORT:=8090}"
LAB=/opt/atlaslab
tunnel_pattern="ssh -o BatchMode=yes -o ExitOnForwardFailure=yes -f -N -L $DASH_PORT:127.0.0.1:8088 root@$EXEC_IP"
include_line="Include $state/ssh.conf"

say() { printf '\n== %s\n' "$*"; }
die() { echo "gcp: $*" >&2; exit 1; }
g() { gcloud --quiet --project="$PROJECT" "$@"; }
exists() { g "$@" >/dev/null 2>&1; }
need_project() { [[ -n "$PROJECT" ]] || die "no project: run 'gcloud config set project PROJECT_ID' (or set PROJECT=)"; }
ip_for() { case $1 in atlas-exec) echo $EXEC_IP ;; atlas-market) echo $MARKET_IP ;; atlas-collector) echo $COLLECTOR_IP ;; esac; }
type_for() { case $1 in atlas-exec) echo $EXEC_TYPE ;; atlas-market) echo $MARKET_TYPE ;; atlas-collector) echo $COLLECTOR_TYPE ;; esac; }
disk_for() { case $1 in atlas-exec) echo 60GB ;; atlas-market) echo 30GB ;; atlas-collector) echo 40GB ;; esac; }
lab() { LAB_HOSTS="$state/hosts.env" LAB_RUNS="$runs" CAPTURE_FILTER="$CAPTURE_FILTER" "$root/deploy/lab/lab.sh" "$@"; }
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=10)

cmd_preflight() {
  local bad=0
  say "local"
  command -v gcloud >/dev/null || die "gcloud not installed"
  for f in "$SSH_KEY" "$SSH_KEY.pub" "$root/deploy/lab/lab.sh" "$root/.cache/archives" "$SUMMARY"; do
    [[ -e "$f" ]] && echo "ok   $f" || { echo "MISSING $f"; bad=1; }
  done
  ssh-keygen -y -P '' -f "$SSH_KEY" >/dev/null 2>&1 && echo "ok   key has no passphrase" ||
    { grep -q "$(ssh-keygen -lf "$SSH_KEY.pub" | awk '{print $2}')" <<<"$(ssh-add -l 2>/dev/null)" && echo "ok   key loaded in ssh-agent" ||
      { echo "WARN key needs a passphrase and is not in ssh-agent: run ssh-add $SSH_KEY"; bad=1; }; }
  say "account and project"
  local account; account=$(gcloud auth list --filter=status:ACTIVE --format='value(account)' 2>/dev/null)
  [[ -n "$account" ]] || die "not signed in: run 'gcloud auth login'"
  echo "account: signed in"; need_project; echo "project: $PROJECT  region: $REGION  zone: $ZONE"
  say "compute API (enabling it needs billing linked to the project)"
  g services enable compute.googleapis.com && echo "compute.googleapis.com enabled"
  say "regional quota ($REGION): need CPUS>=8, N2_CPUS>=8, IN_USE_ADDRESSES>=3"
  g compute regions describe "$REGION" --format=json | python3 -c '
import json, sys
q = {x["metric"]: x for x in json.load(sys.stdin)["quotas"]}
need = {"CPUS": 8, "N2_CPUS": 8, "IN_USE_ADDRESSES": 3, "SSD_TOTAL_GB": 130, "DISKS_TOTAL_GB": 0,
        "INSTANCE_GROUPS": 1, "INTERNAL_FORWARDING_RULES_PER_REGION": 0, "PACKET_MIRRORINGS": 1, "REGIONAL_INSTANCE_GROUP_MANAGERS": 0}
bad = 0
for m, n in need.items():
    if m not in q:
        print(f"  {m:40} (not listed)"); continue
    lim, used = q[m]["limit"], q[m]["usage"]
    flag = "" if lim - used >= n else "   <-- too low"
    bad |= bool(flag)
    print(f"  {m:40} limit {lim:>8g} used {used:>6g}{flag}")
sys.exit(bad)' || bad=1
  g compute project-info describe --format=json | python3 -c '
import json, sys
q = {x["metric"]: x for x in json.load(sys.stdin)["quotas"]}
x = q.get("CPUS_ALL_REGIONS") or {"limit": 1e9, "usage": 0}
lim, used = x["limit"], x["usage"]
print("  %-40s limit %8g used %6g%s" % ("CPUS_ALL_REGIONS", lim, used, "   <-- too low" if lim - used < 8 else ""))
sys.exit(1 if lim - used < 8 else 0)' || bad=1
  say "zone and image"
  for t in "$EXEC_TYPE" "$MARKET_TYPE"; do g compute machine-types describe "$t" --zone "$ZONE" --format='value(name,guestCpus,memoryMb)' || bad=1; done
  g compute images describe-from-family "$IMAGE_FAMILY" --project "$IMAGE_PROJECT" --format='value(name)' || bad=1
  say "running VMs in the project (the free trial allows 8 vCPUs at once)"
  g compute instances list --format='table(name,zone.basename(),machineType.basename(),status)'
  echo "SSH will be allowed from: ${SSH_SOURCE:-$(my_ip)}"
  ((bad == 0)) && echo $'\npreflight: OK' || die "preflight found problems (above)"
}

my_ip() { echo "$(curl -fsS --max-time 5 https://checkip.amazonaws.com | tr -d '[:space:]')/32"; }

cmd_up() {
  need_project; mkdir -p "$state" "$runs"
  local src="${SSH_SOURCE:-$(my_ip)}"
  [[ "$src" =~ ^[0-9.]+/[0-9]+$ ]] || die "could not work out the SSH source address ($src); set SSH_SOURCE=a.b.c.d/32"
  say "network $NET / $SUBNET $RANGE ($REGION), MTU 1500 like the home lab"
  exists compute networks describe $NET || g compute networks create $NET --subnet-mode=custom --mtu=1500
  exists compute networks subnets describe $SUBNET --region "$REGION" ||
    g compute networks subnets create $SUBNET --network $NET --region "$REGION" --range $RANGE
  say "firewall: all traffic inside $RANGE, SSH from $src, health checks to COLLECTOR"
  exists compute firewall-rules describe atlas-internal || g compute firewall-rules create atlas-internal \
    --network $NET --direction INGRESS --allow tcp,udp,icmp --source-ranges $RANGE
  if exists compute firewall-rules describe atlas-ssh; then
    g compute firewall-rules update atlas-ssh --source-ranges "$src"
  else
    g compute firewall-rules create atlas-ssh --network $NET --direction INGRESS --allow tcp:22 --source-ranges "$src"
  fi
  exists compute firewall-rules describe atlas-health || g compute firewall-rules create atlas-health \
    --network $NET --direction INGRESS --allow tcp:22 --source-ranges 35.191.0.0/16,130.211.0.0/22 --target-tags atlas-collector
  say "VMs ($ZONE)"
  for vm in "${VMS[@]}"; do
    if exists compute instances describe "$vm" --zone "$ZONE"; then echo "$vm exists"; continue; fi
    g compute instances create "$vm" --zone "$ZONE" --machine-type "$(type_for "$vm")" \
      --subnet $SUBNET --private-network-ip "$(ip_for "$vm")" \
      --image-family "$IMAGE_FAMILY" --image-project "$IMAGE_PROJECT" \
      --boot-disk-size "$(disk_for "$vm")" --boot-disk-type pd-balanced \
      --tags "atlas,$vm" --no-service-account --no-scopes \
      --metadata enable-oslogin=FALSE \
      --metadata-from-file "startup-script=$here/startup.sh,atlas-root-key=$SSH_KEY.pub" \
      --format='table(name,machineType.basename(),networkInterfaces[0].networkIP,networkInterfaces[0].accessConfigs[0].natIP,status)'
  done
  cmd_ssh_config
  say "waiting for root SSH on all three"
  for vm in "${VMS[@]}"; do
    local ip; ip=$(ip_for "$vm")
    for _ in $(seq 60); do "${SSH[@]}" "root@$ip" true 2>/dev/null && break; sleep 5; done
    "${SSH[@]}" "root@$ip" 'echo "$(hostname) $(hostname -I) $(nproc) vCPU $(free -g | awk "/Mem/{print \$2}") GB"' ||
      die "root SSH to $vm failed (check: gcloud compute instances get-serial-port-output $vm --zone $ZONE | grep atlas)"
  done
  echo $'\nup: done. Next: ./gcp.sh mirror-up'
}

cmd_ssh_config() {
  # The lab scripts address hosts by internal IP (bundles bind to it); this maps each internal
  # IP to the VM's external address for SSH from this machine.
  need_project; mkdir -p "$state"
  printf 'EXEC_HOST=root@%s\nMARKET_HOST=root@%s\nCOLLECTOR_HOST=root@%s\nJOBS=4\n' \
    $EXEC_IP $MARKET_IP $COLLECTOR_IP > "$state/hosts.env"
  : > "$state/ssh.conf.new"
  for vm in "${VMS[@]}"; do
    local ext; ext=$(g compute instances describe "$vm" --zone "$ZONE" --format='value(networkInterfaces[0].accessConfigs[0].natIP)')
    [[ -n "$ext" ]] || die "$vm has no external IP (is it running?)"
    printf 'Host %s\n  HostName %s\n  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n  StrictHostKeyChecking accept-new\n  UserKnownHostsFile %s\n\n' \
      "$(ip_for "$vm")" "$ext" "$SSH_KEY" "$state/known_hosts" >> "$state/ssh.conf.new"
    echo "$vm  $(ip_for "$vm") -> $ext"
  done
  mv "$state/ssh.conf.new" "$state/ssh.conf"
  : > "$state/known_hosts"   # external IPs change on stop/start; host keys are re-learned
  touch "$HOME/.ssh/config"
  if ! grep -qxF "$include_line" "$HOME/.ssh/config"; then
    cp "$HOME/.ssh/config" "$state/ssh-config.backup"
    { echo "$include_line"; cat "$state/ssh-config.backup"; } > "$HOME/.ssh/config"
    echo "added '$include_line' as line 1 of ~/.ssh/config (backup: $state/ssh-config.backup)"
  fi
}

cmd_mirror_up() {
  need_project
  say "collector: unmanaged instance group -> internal passthrough load balancer (mirroring collector)"
  exists compute instance-groups unmanaged describe $IG --zone "$ZONE" || {
    g compute instance-groups unmanaged create $IG --zone "$ZONE"
    g compute instance-groups unmanaged add-instances $IG --zone "$ZONE" --instances atlas-collector; }
  exists compute health-checks describe $HC --region "$REGION" ||
    g compute health-checks create tcp $HC --region "$REGION" --port 22
  exists compute backend-services describe $BS --region "$REGION" || {
    g compute backend-services create $BS --region "$REGION" --load-balancing-scheme internal --protocol tcp \
      --health-checks $HC --health-checks-region "$REGION"
    g compute backend-services add-backend $BS --region "$REGION" --instance-group $IG --instance-group-zone "$ZONE"; }
  exists compute forwarding-rules describe $FR --region "$REGION" ||
    g compute forwarding-rules create $FR --region "$REGION" --network $NET --subnet $SUBNET \
      --backend-service $BS --load-balancing-scheme internal --ip-protocol TCP --ports all --is-mirroring-collector
  say "Packet Mirroring policy: atlas-exec, both directions, peer $MARKET_IP/32 only"
  exists compute packet-mirrorings describe $PM --region "$REGION" ||
    g compute packet-mirrorings create $PM --region "$REGION" --network $NET --collector-ilb $FR \
      --mirrored-instances "projects/$PROJECT/zones/$ZONE/instances/atlas-exec" \
      --filter-cidr-ranges "$MARKET_IP/32" --filter-direction both
  mkdir -p "$runs"
  { g compute packet-mirrorings describe $PM --region "$REGION" --format=json
    g compute forwarding-rules describe $FR --region "$REGION" --format=json
    g compute instances list --filter='name~^atlas-' --format=json; } > "$runs/environment.json"
  g compute packet-mirrorings describe $PM --region "$REGION" \
    --format='yaml(name,enable,collectorIlb.url.basename(),mirroredResources,filter)'
  echo "environment saved to $runs/environment.json. Next: ./gcp.sh mirror-check"
}

cmd_mirror_check() {
  say "COLLECTOR listens (tcpdump, not SSH) while EXEC sends 5 UDP probes and 3 pings to MARKET"
  "${SSH[@]}" "root@$COLLECTOR_IP" "command -v tcpdump >/dev/null || { apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq tcpdump; } >/dev/null 2>&1
    nohup timeout 12 tcpdump -nn -l -i any 'not tcp port 22 and not host 169.254.169.254' </dev/null >/tmp/mirror-check.txt 2>/dev/null &
    sleep 2; echo listening"
  "${SSH[@]}" "root@$EXEC_IP" "for i in 1 2 3 4 5; do echo atlas-probe-\$i > /dev/udp/$MARKET_IP/40000; sleep 0.2; done; ping -c 3 -i 0.3 $MARKET_IP | tail -1"
  sleep 11
  "${SSH[@]}" "root@$COLLECTOR_IP" "f=/tmp/mirror-check.txt; grep -E '$EXEC_IP|$MARKET_IP' \$f | head -24; echo ---
    raw=\$(grep -vE 'Geneve|VXLAN' \$f)
    echo \"original UDP probes seen: \$(echo \"\$raw\" | grep -c '$EXEC_IP.[0-9]* > $MARKET_IP.40000: UDP')/5\"
    echo \"original ICMP echo seen: \$(echo \"\$raw\" | grep -c 'ICMP echo') (expect 6: 3 requests + 3 replies)\"
    echo \"encapsulated frames:     \$(grep -cE 'Geneve|VXLAN' \$f) (expect 0 on GCP Packet Mirroring)\""
}

cmd_lab() {
  [[ -f "$state/hosts.env" ]] || die "run ./gcp.sh up first"
  lab setup; lab build; lab bundles; lab deploy
}

cmd_run() {
  [[ -f "$state/hosts.env" ]] || die "run ./gcp.sh up first"
  local names=("$@") failed=()
  ((${#names[@]})) || names=("${SCENARIOS[@]}")
  for name in "${names[@]}"; do lab run "$name" || failed+=("$name"); dashboard_audit "$name" || echo "dashboard: could not load the capture audit of $name (the run itself is not affected)" >&2; done
  echo; echo "gcp: ran ${#names[@]} scenario(s); non-zero exit: ${failed[*]:-none}"
  ((${#failed[@]} == 0))
}

cmd_verify() {
  local dirs=()
  for name in "${SCENARIOS[@]}"; do
    local d; d=$(ls -d "$runs"/*Z-"$name" 2>/dev/null | sort | tail -1 || true)
    [[ -n "$d" ]] && dirs+=("$d")
  done
  ((${#dirs[@]})) || die "no GCP runs in $runs"
  python3 "$here/verify_runs.py" "$SUMMARY" "${dirs[@]}"
}

cmd_dashboard() {
  # server.py listens on EXEC's loopback only; nothing is opened in the firewall.
  # Every process started here is stopped by its pid (pid files in /root on EXEC).
  if [[ "${1:-}" == stop ]]; then
    pkill -f "^$tunnel_pattern\$" 2>/dev/null && echo "tunnel closed" || echo "no tunnel"
    "${SSH[@]}" "root@$EXEC_IP" "for f in /root/atlas-dashboard.pid /root/atlas-follow.pid; do
        test -f \$f && kill \$(cat \$f) 2>/dev/null; rm -f \$f; done; echo 'dashboard stopped on EXEC'" || true
    return
  fi
  [[ -f "$state/hosts.env" ]] || die "run ./gcp.sh up first"
  say "dashboard/server.py on EXEC (127.0.0.1:8088), following the newest run"
  "${SSH[@]}" "root@$EXEC_IP" "set -e
    for f in /root/atlas-dashboard.pid /root/atlas-follow.pid; do test -f \$f && kill \$(cat \$f) 2>/dev/null || true; rm -f \$f; done
    mkdir -p $LAB/runs; rm -rf $LAB/live; mkdir -p $LAB/live; rm -f $LAB/live-audit.json
    cd $LAB
    nohup python3 dashboard/server.py --host 127.0.0.1 --port 8088 --run-dir $LAB/live \
      --evidence-dir $LAB/evidence/engine-demo/release-cab2a78 --capture-audit $LAB/live-audit.json \
      </dev/null >/root/atlas-dashboard.log 2>&1 &
    echo \$! > /root/atlas-dashboard.pid
    # Re-point $LAB/live at each new run's engine directory as soon as run_3host.py creates it.
    nohup bash -c 'base=\$(ls $LAB/runs | sort | tail -1); while true; do now=\$(ls $LAB/runs | sort | tail -1)
      if [ -n \"\$now\" ] && [ \"\$now\" != \"\$base\" ]; then rm -rf $LAB/live; ln -sfn $LAB/runs/\$now/engine $LAB/live; base=\$now; fi
      sleep 0.1; done' </dev/null >/dev/null 2>&1 &
    echo \$! > /root/atlas-follow.pid
    for i in \$(seq 50); do curl -fs http://127.0.0.1:8088/v1/health >/dev/null && break; sleep 0.2; done
    curl -fsS http://127.0.0.1:8088/v1/health; echo"
  pkill -f "^$tunnel_pattern\$" 2>/dev/null || true
  $tunnel_pattern </dev/null >/dev/null 2>"$state/tunnel.log" || { cat "$state/tunnel.log" >&2; die "SSH tunnel failed (is port $DASH_PORT free? set DASH_PORT=...)"; }
  echo "dashboard: http://localhost:$DASH_PORT  (SSH tunnel only; ./gcp.sh dashboard stop to close)"
  echo "it switches to each new run as ./gcp.sh run starts it; reload the page for a new scenario"
}

dashboard_audit() {
  # After a run, hand its capture audit to a running dashboard (no-op when none is running).
  local d; d=$(ls -d "$runs"/*Z-"$1" 2>/dev/null | sort | tail -1 || true)
  [[ -n "$d" && -f "$d/audit.json" ]] || return 0
  "${SSH[@]}" "root@$EXEC_IP" "test -f /root/atlas-dashboard.pid" 2>/dev/null || return 0
  scp -q -o BatchMode=yes "$d/audit.json" "root@$EXEC_IP:$LAB/live-audit.json" && echo "dashboard: capture audit of $(basename "$d") loaded"
}

cmd_collect() {
  say "collector pcaps -> $runs/<run>/capture/"
  for d in "$runs"/*Z-*/; do
    local run; run=$(basename "$d")
    rsync -az -e "ssh -o BatchMode=yes" "root@$COLLECTOR_IP:/opt/atlaslab/captures/$run/" "$d/capture/" && echo "$run"
  done
}

cmd_status() {
  need_project
  g compute instances list --filter='name~^atlas-' --format='table(name,machineType.basename(),status,networkInterfaces[0].networkIP,networkInterfaces[0].accessConfigs[0].natIP)'
  g compute packet-mirrorings list --format='table(name,region.basename(),enable)' 2>/dev/null || true
  if [[ -f "$state/hosts.env" ]] && [[ -n "$(g compute instances list --filter='name=atlas-exec AND status=RUNNING' --format='value(name)')" ]]; then
    lab status || true
  fi
}

cmd_stop() { need_project; g compute instances stop "${VMS[@]}" --zone "$ZONE"; echo "stopped (disks still billed; external IPs change on start)"; }
cmd_start() { need_project; g compute instances start "${VMS[@]}" --zone "$ZONE"; cmd_ssh_config; }

cmd_down() {
  need_project
  if [[ "${1:-}" != --yes ]]; then
    read -r -p "Delete every atlas-* resource in project $PROJECT? [y/N] " ok; [[ "$ok" == y ]] || exit 1
  fi
  pkill -f "^$tunnel_pattern\$" 2>/dev/null && echo "dashboard tunnel closed" || true
  [[ -f "$state/hosts.env" ]] && { cmd_collect || echo "collect failed; continuing"; }
  say "deleting (missing resources are skipped)"
  del() { exists "$@" describe "${del_args[@]}" && g "$@" delete "${del_args[@]}" && echo "deleted: $* ${del_args[0]}" || true; }
  del_args=("$PM" --region "$REGION"); del compute packet-mirrorings
  del_args=("$FR" --region "$REGION"); del compute forwarding-rules
  del_args=("$BS" --region "$REGION"); del compute backend-services
  del_args=("$HC" --region "$REGION"); del compute health-checks
  del_args=("$IG" --zone "$ZONE"); del compute instance-groups unmanaged
  local live=(); for vm in "${VMS[@]}"; do exists compute instances describe "$vm" --zone "$ZONE" && live+=("$vm"); done
  ((${#live[@]})) && g compute instances delete "${live[@]}" --zone "$ZONE" --delete-disks=all && echo "deleted VMs: ${live[*]}"
  for fw in atlas-internal atlas-ssh atlas-health; do del_args=("$fw"); del compute firewall-rules; done
  del_args=("$SUBNET" --region "$REGION"); del compute networks subnets
  del_args=("$NET"); del compute networks
  if grep -qxF "$include_line" "$HOME/.ssh/config" 2>/dev/null; then
    grep -vxF "$include_line" "$HOME/.ssh/config" > "$state/ssh-config.tmp" && cat "$state/ssh-config.tmp" > "$HOME/.ssh/config" && rm "$state/ssh-config.tmp"
    echo "removed the Include line from ~/.ssh/config"
  fi
  say "left in the project"
  g compute instances list --filter='name~^atlas-' --format='value(name)'
  g compute packet-mirrorings list --format='value(name)' 2>/dev/null || true
  echo "down: done (results stay in $runs)"
}

case "${1:-}" in
  preflight) cmd_preflight ;;
  up) cmd_up ;;
  ssh-config) cmd_ssh_config ;;
  mirror-up) cmd_mirror_up ;;
  mirror-check) cmd_mirror_check ;;
  lab) cmd_lab ;;
  run) shift; cmd_run "$@" ;;
  verify) cmd_verify ;;
  collect) cmd_collect ;;
  dashboard) shift; cmd_dashboard "$@" ;;
  status) cmd_status ;;
  stop) cmd_stop ;;
  start) cmd_start ;;
  down) shift; cmd_down "$@" ;;
  *) sed -n '2,25p' "$0"; exit 2 ;;
esac
