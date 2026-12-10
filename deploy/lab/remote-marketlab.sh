#!/bin/bash
# Run atlas-marketlab on the market host for run_3host.py (started over SSH).
#
#   remote-marketlab.sh RUN_DIR atlas-marketlab ARGS...
#
# The market process gets no stdin. When the SSH channel's stdin delivers a line or
# closes, marketlab receives SIGINT, which seals the run (reports drained, result and
# journal written). The script exits with marketlab's own status.
set -u
run_dir="$1"
shift
mkdir -p "$run_dir"
exec 3<&0
"$@" </dev/null &
market=$!
( read -r _ <&3; kill -INT "$market" 2>/dev/null ) &
watcher=$!
wait "$market"
status=$?
kill "$watcher" 2>/dev/null
exit "$status"
