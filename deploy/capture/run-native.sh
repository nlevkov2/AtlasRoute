#!/usr/bin/env bash
# Run one captured marketlab session natively on a Linux host (a lab box or a GCP VM),
# without Docker, and audit what was captured.
#
#   run-native.sh [--seconds N] [--scenario FILE] [--out DIR] [--interface IF]
#
# Expects, relative to the working directory: bin/atlas-marketlab, scenarios/ (with
# scenarios/shared/configuration-v1b.json) and this folder's capture_audit.py next to
# this script. Needs root (or CAP_NET_RAW) for dumpcap; uses pidstat when installed.
#
# Order matches the demo stack: capture first, market only once capture is writing,
# then SIGINT seals the market (reports drained, result written) before capture stops.
set -euo pipefail

seconds=60
scenario=scenarios/marketlab/demo.json
interface=lo
out="runs/$(date -u +%Y%m%dT%H%M%SZ)"
while (($#)); do
  case "$1" in
    --seconds) seconds="$2"; shift ;;
    --scenario) scenario="$2"; shift ;;
    --out) out="$2"; shift ;;
    --interface) interface="$2"; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
  shift
done
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
manifest=scenarios/shared/configuration-v1b.json
[[ -x bin/atlas-marketlab && -f "$manifest" && -f "$scenario" ]] \
  || { echo "run from a folder with bin/atlas-marketlab and scenarios/" >&2; exit 2; }
mkdir -p "$out/capture" "$out/run"
cp "$scenario" "$out/scenario.json"

echo "run: $out ($seconds s, $scenario, capture on $interface)"
dumpcap -q -i "$interface" -s 0 -n -b filesize:102400 -b files:20 \
  -w "$out/capture/lab.pcapng" 2>"$out/capture/dumpcap.log" &
capture_pid=$!
for _ in $(seq 50); do ls "$out"/capture/lab_*.pcapng >/dev/null 2>&1 && break; sleep 0.1; done
ls "$out"/capture/lab_*.pcapng >/dev/null 2>&1 || { echo "capture did not start" >&2; cat "$out/capture/dumpcap.log" >&2; exit 1; }
echo "  capture ready"

started=$(date +%s.%N)
bin/atlas-marketlab --scenario "$scenario" \
  --journal "$out/run/journal.atjr" --trace "$out/run/trace.atjr" \
  --result "$out/run/result.json" --truth "$out/run/truth.json" \
  >"$out/run/marketlab.log" 2>&1 &
market_pid=$!
if command -v pidstat >/dev/null; then
  pidstat -h -r -u -p "$market_pid" 5 >"$out/run/pidstat.log" 2>&1 &
  stat_pid=$!
fi
sleep "$seconds"
kill -0 "$market_pid" 2>/dev/null || { echo "marketlab exited early" >&2; tail "$out/run/marketlab.log" >&2; exit 1; }
curl -fsS http://127.0.0.1:14001/health/ready -o "$out/run/health.json" || true
kill -INT "$market_pid"
wait "$market_pid" && market_status=0 || market_status=$?
ended=$(date +%s.%N)
[[ -n "${stat_pid:-}" ]] && kill "$stat_pid" 2>/dev/null || true
sleep 0.5
kill -INT "$capture_pid"
wait "$capture_pid" || true
echo "  market exit $market_status after $(awk -v a="$started" -v b="$ended" 'BEGIN{printf "%.1f", b-a}') s"

{
  echo "== dumpcap"
  grep -iE 'packets|dropped' "$out/capture/dumpcap.log" || true
  echo "== capinfos"
  capinfos -c -d -u -x -y "$out"/capture/lab_*.pcapng 2>/dev/null || true
  if [[ -n "${stat_pid:-}" ]]; then
    echo "== marketlab cpu/mem (pidstat, 5 s samples): mean %CPU, max RSS MiB"
    awk '$NF == "atlas-marketlab" && $3 ~ /^[0-9]+$/ {n++; cpu += $8; if ($13 > rss) rss = $13}
         END {if (n) printf "%.1f%% over %d samples, %.0f MiB\n", cpu / n, n, rss / 1024}' "$out/run/pidstat.log"
  fi
  echo "== A/B completeness"
} | tee "$out/summary.txt"
audit_status=0
python3 "$here/capture_audit.py" --manifest "$manifest" --json "$out/audit.json" \
  "$out"/capture/lab_*.pcapng | tee -a "$out/summary.txt" || audit_status=$?
(cd "$out" && find . -type f ! -name MANIFEST.sha256 -print0 | sort -z | xargs -0 sha256sum >MANIFEST.sha256)
[[ -s "$out/run/result.json" ]] || { echo "no run/result.json: the run did not seal" | tee -a "$out/summary.txt"; exit 1; }
exit "$audit_status"
