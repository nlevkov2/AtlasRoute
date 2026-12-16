#!/bin/sh
# Gather every remaining validation diagnostic into ci-logs/ at the end of a CI job.
#
# The foundations workflow runs this on the runner host in an always-run step, after the
# container outputs have been returned to the runner user. It collects:
#   - each build tree still present under build/ (the failing or cancelled step's tree, or
#     the final fuzz tree), through tools/ci-retain-logs.sh into ci-logs/<preset>/;
#   - every file under evidence/ that the run created or rewrote (libFuzzer transcripts,
#     live-socket observations), copied with its path into ci-logs/evidence-outputs/.
#
# Usage: sh tools/ci-collect-logs.sh   (from the repository root; needs git and GNU cp)
#
# It never deletes or edits build trees or evidence. It keeps going after any failure so
# that whatever can be retained is retained. Individual copy errors are reported as before
# and do not affect the exit status. If ci-logs/ itself cannot be written - as in run
# 48219176717, where root-owned container output made the host mkdir fail - every log
# would be silently missing from the artifact, so that case exits 1 after collecting
# what it can. Its status only ever adds a failure; it cannot clear an earlier one.
set -u
status=0

# Report one unwritable destination as a CI annotation and remember the failure.
destination_failed() {
    # Show the owner of the path, or of its parent when the path could not be created.
    owner=$(ls -ldn "$1" 2>/dev/null || ls -ldn "$(dirname "$1")" 2>/dev/null || echo 'no ci-logs directory')
    echo "::error::$1 is not writable by $(id -u):$(id -g) [$owner]; its diagnostics are missing from the artifact"
    status=1
}

mkdir -p ci-logs/evidence-outputs && test -w ci-logs/evidence-outputs ||
    destination_failed ci-logs/evidence-outputs

for tree in build/*/; do
    test -d "$tree" || continue
    preset=$(basename "$tree")
    # ci-retain-logs.sh is diagnostic-only and always exits 0, so check its destination.
    sh tools/ci-retain-logs.sh "$preset"
    test -d "ci-logs/$preset" && test -w "ci-logs/$preset" || destination_failed "ci-logs/$preset"
done

# Tests and fuzz_smoke.py write their outputs over the committed copies under evidence/.
# Keep every file the run created or changed; each holds the last suite that wrote it.
{ git diff --name-only -z -- evidence; git ls-files -z --others --exclude-standard -- evidence; } |
    xargs -0 -r cp --parents -t ci-logs/evidence-outputs || echo 'Some evidence outputs could not be copied.'

echo "CI_LOGS collected: $(find ci-logs -type f 2>/dev/null | wc -l | tr -d ' ') files under ci-logs/"
exit "$status"
