#!/usr/bin/env bash
# Three-host AtlasRoute lab (spec §6.2 layout): execution / market / collector.
# Run from a workstation that can SSH to all three hosts (Ubuntu 24.04 x86-64; root).
#
#   ./lab.sh setup        toolchain on EXEC, packages everywhere, EXEC -> MARKET SSH key
#   ./lab.sh build        sync this checkout to EXEC, build atlas-engine + atlas-marketlab
#   ./lab.sh bundles      write lab bundles with real IPs (committed bundles untouched)
#   ./lab.sh deploy       copy binaries, bundles and tools to MARKET and COLLECTOR
#   ./lab.sh mirror-up    GENEVE mirror of EXEC<->MARKET traffic to COLLECTOR
#   ./lab.sh run NAME     capture on COLLECTOR, run scenario NAME across hosts, audit
#   ./lab.sh all NAME...  setup, build, bundles, deploy, mirror-up, then run each NAME
#   ./lab.sh mirror-down | status
#
# Hosts come from deploy/lab/hosts.env (git-ignored; see hosts.env.example), or from the
# file named by LAB_HOSTS. Optional overrides (defaults are the home-lab GENEVE setup):
#   LAB_RUNS        local results directory (default deploy/lab/runs)
#   CAPTURE_FILTER  collector dumpcap filter (default: GENEVE from EXEC plus IP fragments)
#   CAPTURE_DEV     collector capture interface (default: the route towards EXEC)
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
hosts_file="${LAB_HOSTS:-$here/hosts.env}"
[[ -f "$hosts_file" ]] || { echo "lab: copy hosts.env.example to hosts.env and set the hosts" >&2; exit 2; }
# shellcheck disable=SC1090
source "$hosts_file"
: "${EXEC_HOST:?}" "${MARKET_HOST:?}" "${COLLECTOR_HOST:?}"
: "${LAB_DIR:=/opt/atlaslab}" "${JOBS:=4}" "${VNI:=6081}" "${LAB_RUNS:=$here/runs}"
ip_of() { echo "${1#*@}"; }
EXEC_IP=$(ip_of "$EXEC_HOST") MARKET_IP=$(ip_of "$MARKET_HOST") COLLECTOR_IP=$(ip_of "$COLLECTOR_HOST")
: "${CAPTURE_FILTER:=src host $EXEC_IP and (udp port $VNI or (ip[6:2] & 0x1fff != 0))}"
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=10)
on() { local host=$1; shift; "${SSH[@]}" "$host" "$@"; }
say() { printf '\n== %s\n' "$*"; }
toolchain_env='export PATH=/opt/atlas/llvm/bin:/opt/atlas/cmake/bin:/opt/atlas/ninja:/opt/atlas/python/bin:$PATH ATLAS_TOOLCHAIN=/opt/atlas'

cmd_setup() {
  say "packages on all hosts"
  for host in "$EXEC_HOST" "$MARKET_HOST" "$COLLECTOR_HOST"; do
    on "$host" 'export DEBIAN_FRONTEND=noninteractive; apt-get update -qq >/dev/null 2>&1;
      apt-get install -y -qq rsync python3 tshark sysstat iproute2 curl >/dev/null 2>&1; echo "$(hostname): ok"'
  done
  say "pinned toolchain on EXEC (dev/install-toolchain.sh, natively)"
  rsync -az --delete --exclude .git --exclude build --exclude 'deploy/demo/artifacts' \
    --exclude 'deploy/lab/runs' --exclude notes "$root/" "$EXEC_HOST:$LAB_DIR/"
  on "$EXEC_HOST" "set -e; test -x /opt/atlas/llvm/bin/clang++ && { echo 'toolchain present'; exit 0; }
    export DEBIAN_FRONTEND=noninteractive
    apt-get install -y -qq build-essential unzip libssl-dev zlib1g-dev libffi-dev libbz2-dev \
      liblzma-dev libsqlite3-dev libreadline-dev uuid-dev pkg-config >/dev/null 2>&1
    dpkg -i $LAB_DIR/.cache/os/libtinfo5*.deb >/dev/null
    ln -sfn $LAB_DIR/.cache/archives /archives; ln -sfn $LAB_DIR/dev /install
    TAR_OPTIONS=--no-same-owner sh /install/install-toolchain.sh >/root/atlas-toolchain.log 2>&1
    /opt/atlas/llvm/bin/clang++ --version | head -1"
  say "SSH key EXEC -> MARKET (run_3host.py starts marketlab over SSH)"
  local key
  key=$(on "$EXEC_HOST" 'test -f ~/.ssh/id_ed25519 || ssh-keygen -q -t ed25519 -N "" -f ~/.ssh/id_ed25519; cat ~/.ssh/id_ed25519.pub')
  on "$MARKET_HOST" "mkdir -p ~/.ssh && grep -qxF '$key' ~/.ssh/authorized_keys 2>/dev/null || echo '$key' >> ~/.ssh/authorized_keys"
  on "$EXEC_HOST" "ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new $MARKET_HOST hostname"
}

cmd_build() {
  say "sync checkout to EXEC:$LAB_DIR"
  rsync -az --delete --exclude .git --exclude build --exclude 'deploy/demo/artifacts' \
    --exclude 'deploy/lab/runs' --exclude 'deploy/lab/bundles' --exclude notes "$root/" "$EXEC_HOST:$LAB_DIR/"
  say "build atlas-engine + atlas-marketlab (Release, pinned Clang 18.1.8, -j$JOBS)"
  on "$EXEC_HOST" "set -e; $toolchain_env; cd $LAB_DIR
    cmake --preset linux-release >/root/atlas-configure.log 2>&1 || { tail -30 /root/atlas-configure.log; exit 1; }
    ninja -C build/linux-release -j$JOBS atlas-engine atlas-marketlab 2>&1 | tail -3
    ls -la build/linux-release/engine/atlas-engine build/linux-release/marketlab/atlas-marketlab"
}

cmd_bundles() {
  say "lab bundles: market $MARKET_IP, engine $EXEC_IP"
  on "$EXEC_HOST" "set -e; cd $LAB_DIR; rm -rf deploy/lab/bundles
    for b in scenarios/engine-demo/bundles/*/ scenarios/catalog-contract-v2/publisher/; do
      name=\$(basename \$b)
      python3 deploy/lab/make_lab_bundle.py --market-ip $MARKET_IP --exec-ip $EXEC_IP \
        --source \$b --out deploy/lab/bundles/\$name | sed 's|^.*/bundles/||'
    done"
}

cmd_deploy() {
  say "EXEC -> MARKET: binaries, bundles, scenario tooling (same path: $LAB_DIR)"
  on "$EXEC_HOST" "rsync -az --delete --exclude .cache --exclude evidence --exclude runs \
    --exclude 'build/linux-release/*' --include 'build/' --include 'build/linux-release/' \
    $LAB_DIR/ $MARKET_HOST:$LAB_DIR/ && rsync -az $LAB_DIR/build/linux-release/marketlab/atlas-marketlab \
    $MARKET_HOST:$LAB_DIR/build/linux-release/marketlab/ && echo ok"
  say "capture tools -> COLLECTOR"
  on "$COLLECTOR_HOST" "mkdir -p $LAB_DIR/deploy $LAB_DIR/captures"
  rsync -az "$root/deploy/capture" "$COLLECTOR_HOST:$LAB_DIR/deploy/"
}

cmd_mirror_up() {
  say "GENEVE mirror: EXEC $EXEC_IP <-> MARKET $MARKET_IP traffic copied to COLLECTOR $COLLECTOR_IP (VNI $VNI)"
  on "$COLLECTOR_HOST" "ip link del atl-mirror 2>/dev/null; ip link add atl-mirror type geneve id $VNI remote $EXEC_IP &&
    ip link set atl-mirror mtu 1500 up && echo collector: atl-mirror up"
  on "$EXEC_HOST" "set -e; dev=\$(ip route get $MARKET_IP | awk '{for(i=1;i<NF;i++) if(\$i==\"dev\") print \$(i+1)}')
    ip link del atl-mirror 2>/dev/null || true
    ip link add atl-mirror type geneve id $VNI remote $COLLECTOR_IP; ip link set atl-mirror mtu 1500 up
    tc qdisc del dev \$dev clsact 2>/dev/null || true; tc qdisc add dev \$dev clsact
    tc filter add dev \$dev ingress protocol ip flower src_ip $MARKET_IP action mirred egress mirror dev atl-mirror
    tc filter add dev \$dev egress protocol ip flower dst_ip $MARKET_IP action mirred egress mirror dev atl-mirror
    echo exec: mirroring \$dev both directions"
}

cmd_mirror_down() {
  on "$EXEC_HOST" "dev=\$(ip route get $MARKET_IP | awk '{for(i=1;i<NF;i++) if(\$i==\"dev\") print \$(i+1)}')
    tc qdisc del dev \$dev clsact 2>/dev/null; ip link del atl-mirror 2>/dev/null; echo exec: mirror removed"
  on "$COLLECTOR_HOST" "ip link del atl-mirror 2>/dev/null; echo collector: removed"
}

cmd_run() {
  local name="${1:?scenario name}" run
  run="$(date -u +%Y%m%dT%H%M%SZ)-$name"
  local out="$LAB_RUNS/$run"
  mkdir -p "$out"
  say "run $run"
  on "$COLLECTOR_HOST" "set -e; mkdir -p $LAB_DIR/captures/$run; cd $LAB_DIR/captures/$run
    dev=${CAPTURE_DEV:-\$(ip route get $EXEC_IP | awk '{for(i=1;i<NF;i++) if(\$i==\"dev\") print \$(i+1)}')}
    nohup dumpcap -q -i \$dev -s 0 -n -f '$CAPTURE_FILTER' \
      -b filesize:102400 -b files:20 -w lab.pcapng >dumpcap.log 2>&1 & echo \$! > dumpcap.pid
    for i in \$(seq 50); do ls lab_*.pcapng >/dev/null 2>&1 && break; sleep 0.1; done; ls lab_*.pcapng >/dev/null"
  echo "collector capture ready"
  local status=0
  on "$EXEC_HOST" "cd $LAB_DIR && python3 deploy/lab/run_3host.py --market-host $MARKET_HOST \
    --scenario $name --build build/linux-release --run-dir runs/$run" | tee "$out/run.log" || status=$?
  sleep 1
  on "$COLLECTOR_HOST" "cd $LAB_DIR/captures/$run; kill -INT \$(cat dumpcap.pid); sleep 1; grep -i dropped dumpcap.log || true"
  say "collector audit (filter: $CAPTURE_FILTER)"
  scp -q -o BatchMode=yes "$EXEC_HOST:$LAB_DIR/runs/$run/publisher/configuration.json" "$out/configuration.json"
  scp -q -o BatchMode=yes "$out/configuration.json" "$COLLECTOR_HOST:$LAB_DIR/captures/$run/"
  on "$COLLECTOR_HOST" "cd $LAB_DIR/captures/$run; capinfos -c -d -u lab_*.pcapng 2>/dev/null | grep -E 'Number|Data size|duration'
    python3 $LAB_DIR/deploy/capture/capture_audit.py --manifest configuration.json --json audit.json lab_*.pcapng;
    sha256sum lab_*.pcapng audit.json > MANIFEST.sha256" | tee "$out/audit.txt" || true
  for file in audit.json MANIFEST.sha256 dumpcap.log; do
    scp -q -o BatchMode=yes "$COLLECTOR_HOST:$LAB_DIR/captures/$run/$file" "$out/" || true
  done
  rsync -az --exclude publisher --exclude 'engine/*.atjr' "$EXEC_HOST:$LAB_DIR/runs/$run/" "$out/engine-run/" || true
  echo "lab: results in $out (scenario exit $status)"
  return "$status"
}

cmd_status() {
  for host in "$EXEC_HOST" "$MARKET_HOST" "$COLLECTOR_HOST"; do
    on "$host" "printf '%-12s %s ' \$(hostname) \$(hostname -I | awk '{print \$1}'); ip -br link show atl-mirror 2>/dev/null | awk '{printf \"mirror:%s \", \$2}';
      pgrep -a 'atlas-|dumpcap' | awk '{printf \"%s \", \$2}'; echo"
  done
}

case "${1:-}" in
  setup) cmd_setup ;;
  build) cmd_build ;;
  bundles) cmd_bundles ;;
  deploy) cmd_deploy ;;
  mirror-up) cmd_mirror_up ;;
  mirror-down) cmd_mirror_down ;;
  run) shift; cmd_run "$@" ;;
  status) cmd_status ;;
  all) shift; cmd_setup; cmd_build; cmd_bundles; cmd_deploy; cmd_mirror_up
       for name in "$@"; do cmd_run "$name" || true; done ;;
  *) sed -n '2,19p' "$0"; exit 2 ;;
esac
