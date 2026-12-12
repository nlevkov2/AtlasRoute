#!/usr/bin/env bash
# AtlasRoute local demo stack: build, run, check and seal one market run with packet
# capture. See deploy/demo/README.md.
#
#   ./demo.sh build                 build the toolchain image (if missing) and demo image
#   ./demo.sh up [--dashboard] [--scenario FILE]
#                                   start a new run (capture first, then the market)
#   ./demo.sh smoke [SECONDS]       check readiness, REST snapshot and captured traffic
#   ./demo.sh down                  seal the run, stop everything, hash the artifacts
#   ./demo.sh replay                re-run the sealed run from its journal; output must match
#   ./demo.sh watch [FILE]          terminal viewer of a scripted market
#   ./demo.sh status | logs [SERVICE]
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
cd "$here"

: "${TOOLCHAIN_IMAGE:=atlasroute-task1a:local}"
: "${REST_PORT:=14001}"
export TOOLCHAIN_IMAGE REST_PORT
last_run_file="$here/artifacts/.last-run"

die() { echo "demo: $*" >&2; exit 1; }
compose() { docker compose -f "$here/compose.yaml" "$@"; }
current_run() {
  [[ -f "$last_run_file" ]] || die "no run yet; start one with ./demo.sh up"
  cat "$last_run_file"
}

cmd_build() {
  if ! docker image inspect "$TOOLCHAIN_IMAGE" >/dev/null 2>&1; then
    echo "demo: building toolchain image $TOOLCHAIN_IMAGE (one-time, offline)"
    (cd "$root" && python3 tools/bootstrap --verify-only && python3 tools/bootstrap_os --verify-only) \
      || die "locked caches missing: run 'python3 tools/bootstrap' and 'python3 tools/bootstrap_os' at the repo root"
    (cd "$root" && DOCKER_BUILDKIT=1 docker build --platform linux/amd64 --network=none \
      -f dev/Dockerfile -t "$TOOLCHAIN_IMAGE" .)
  fi
  compose build net
}

cmd_up() {
  local profiles=() scenario="scenarios/marketlab/demo.json"
  while (($#)); do
    case "$1" in
      --dashboard)
        [[ -f "$root/dashboard/index.html" ]] \
          || die "dashboard/index.html not found (it lives on miguel/api-and-analytics until merged)"
        profiles+=(--profile dashboard) ;;
      --scenario) scenario="${2:?--scenario needs a file under scenarios/}"; shift ;;
      *) die "unknown option $1" ;;
    esac
    shift
  done
  [[ -f "$root/$scenario" ]] || die "scenario $scenario not found"
  if compose ps --status running --quiet marketlab 2>/dev/null | grep -q .; then
    die "a run is already active ($(current_run)); seal it first with ./demo.sh down"
  fi
  export RUN_ID SCENARIO="$scenario"
  RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)"
  mkdir -p "$here/artifacts/$RUN_ID"
  echo "$RUN_ID" >"$last_run_file"
  echo "$scenario" >"$here/artifacts/$RUN_ID/scenario"
  echo "demo: run $RUN_ID, scenario $scenario"
  compose ${profiles[@]+"${profiles[@]}"} up -d --wait
  cat <<EOF
demo: market is ready
  REST       http://127.0.0.1:${REST_PORT}/health/ready
             http://127.0.0.1:${REST_PORT}/v1/market/snapshot
             http://127.0.0.1:${REST_PORT}/v1/fund
  WebSocket  ws://127.0.0.1:${WS_PORT:-14000}
  artifacts  deploy/demo/artifacts/$RUN_ID
EOF
  if ((${#profiles[@]:-0})); then echo "  dashboard  http://127.0.0.1:${DASHBOARD_PORT:-8080}"; fi
}

cmd_smoke() {
  local seconds="${1:-10}" run failures=0
  run="$(current_run)"
  echo "demo: smoke check of run $run"
  if curl -fsS "http://127.0.0.1:${REST_PORT}/health/ready" >/dev/null; then
    echo "  ok    readiness endpoint answers"
  else
    echo "  FAIL  readiness endpoint"; failures=$((failures + 1))
  fi
  if curl -fsS "http://127.0.0.1:${REST_PORT}/v1/market/snapshot" -o "$here/artifacts/$run/snapshot.json"; then
    echo "  ok    REST snapshot saved ($(wc -c <"$here/artifacts/$run/snapshot.json" | tr -d ' ') bytes)"
  else
    echo "  FAIL  REST snapshot"; failures=$((failures + 1))
  fi
  echo "  ...   letting the market run ${seconds}s"
  sleep "$seconds"
  # Count captured packets by destination port. The ring file being written may end in
  # a partial record; tshark reads everything before it, then exits non-zero ("cut
  # short"), which is expected here and not a failure. ICMP is excluded: until an engine
  # binds the feed ports, the kernel answers every datagram with a port-unreachable that
  # quotes the original UDP header and would otherwise be counted twice.
  local counts
  counts="$(compose exec -T capture sh -c \
    'for f in /artifacts/$RUN_ID/capture/lab_*.pcapng; do tshark -r "$f" -Y "!icmp" -T fields -e udp.dstport -e tcp.dstport 2>/dev/null || true; done' \
    | awk '{print $1}' | sort | uniq -c | sort -k2n)"
  check_port() { # port label
    local n
    n="$(awk -v p="$1" '$2==p {print $1}' <<<"$counts")"
    if [[ -n "$n" && "$n" -gt 0 ]]; then
      printf '  ok    %-34s %6s packets\n' "$2" "$n"
    else
      printf '  FAIL  %-34s no packets\n' "$2"; failures=$((failures + 1))
    fi
  }
  check_port 12003 "energy market data, feed A (UDP)"
  check_port 12004 "energy market data, feed B (UDP)"
  check_port 12006 "equity market data, feed A (UDP)"
  check_port 12007 "equity market data, feed B (UDP)"
  check_port 12009 "rates market data, feed A (UDP)"
  check_port 12010 "rates market data, feed B (UDP)"
  check_port 14001 "REST public feed (TCP)"
  if ((failures)); then
    echo "demo: smoke check FAILED ($failures)"
    return 1
  fi
  echo "demo: smoke check passed"
}

cmd_down() {
  local run
  run="$(current_run)"
  echo "demo: sealing run $run (SIGINT to the market, then stopping capture)"
  compose stop marketlab
  compose stop capture
  compose --profile dashboard --profile tools down
  local dir="$here/artifacts/$run"
  (cd "$dir" && find . -type f ! -name MANIFEST.sha256 -print0 | sort -z \
    | xargs -0 shasum -a 256 >MANIFEST.sha256)
  echo "demo: artifacts in deploy/demo/artifacts/$run"
  (cd "$dir" && find . -type f -exec ls -l {} + | awk '{printf "  %10s  %s\n", $5, $9}')
  if [[ -s "$dir/run/result.json" ]]; then
    echo "demo: run result recorded (run/result.json)"
  else
    echo "demo: WARNING no run/result.json; the run did not seal cleanly (see ./demo.sh logs marketlab)"
  fi
}

cmd_replay() {
  local run
  run="$(current_run)"
  [[ -s "$here/artifacts/$run/run/journal.atjr" ]] || die "run $run has no journal; seal it first with ./demo.sh down"
  echo "demo: replaying run $run from its journal (must reproduce every report and market-data byte)"
  docker run --rm --platform linux/amd64 --network none -v "$here/artifacts:/artifacts" \
    atlasroute-demo:local atlas-marketlab --replay "/artifacts/$run/run/journal.atjr" \
    --scenario "$(cat "$here/artifacts/$run/scenario")"
}

cmd_watch() {
  SCENARIO="${1:-scenarios/marketlab/demo.json}" compose --profile tools run --rm watch
}

case "${1:-}" in
  build) shift; cmd_build "$@" ;;
  up) shift; cmd_up "$@" ;;
  smoke) shift; cmd_smoke "$@" ;;
  down) shift; cmd_down "$@" ;;
  replay) shift; cmd_replay "$@" ;;
  watch) shift; cmd_watch "$@" ;;
  status) compose ps ;;
  logs) shift; compose logs --tail 200 "$@" ;;
  *) sed -n '2,12p' "$0"; exit 2 ;;
esac
