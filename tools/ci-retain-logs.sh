#!/bin/sh
# Preserve the validation diagnostics of one CI build tree before that tree is deleted.
#
# The foundations workflow deletes each finished build tree to keep the hosted runner's
# disk from filling, but CTest's full logs, CMake's configure log, Ninja's timing log and
# libFuzzer's reproducer files live inside those trees. This script copies exactly those
# small files into ci-logs/<preset>/, outside build/, so the workflow can upload them as an
# artifact whether the job passes, fails or is cancelled.
#
# Usage: sh tools/ci-retain-logs.sh <preset>
#   build/<preset> is read; ci-logs/<preset> receives the copies.
#
# It is diagnostic only: missing files are skipped, copy errors (for example on an already
# full disk) are reported and never change the caller's exit status. It never deletes or
# modifies the build tree; the caller removes the tree after this returns.
set -u
preset=${1:?usage: ci-retain-logs.sh <preset>}
tree="build/$preset"
destination="ci-logs/$preset"
mkdir -p "$destination" || { echo "CI_LOGS $preset: cannot create $destination"; exit 0; }

# Copy one file if it exists, flattening its path so files from different directories
# (Testing/Temporary/LastTest.log vs. CMakeFiles/...) cannot overwrite each other.
keep() {
    if test -f "$1"; then
        cp -p "$1" "$destination/$(printf '%s' "${1#"$tree"/}" | tr '/' '_')" ||
            echo "CI_LOGS $preset: could not copy $1"
    fi
}

if test -d "$tree"; then
    keep "$tree/CMakeCache.txt"
    keep "$tree/CMakeFiles/CMakeConfigureLog.yaml"
    keep "$tree/.ninja_log"
    for file in "$tree"/Testing/Temporary/*.log; do
        keep "$file"
    done
    # libFuzzer writes reproducers at -artifact_prefix, which fuzz_smoke.py sets to the tree root.
    for file in "$tree"/crash-* "$tree"/leak-* "$tree"/timeout-* "$tree"/oom-* "$tree"/slow-unit-*; do
        keep "$file"
    done
else
    echo "CI_LOGS $preset: $tree does not exist"
fi
echo "CI_LOGS $preset: $(find "$destination" -type f | wc -l | tr -d ' ') files retained"
exit 0
