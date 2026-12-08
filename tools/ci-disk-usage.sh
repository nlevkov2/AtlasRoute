#!/bin/sh
# Read-only storage diagnostics for the CI host and offline test containers.
# Report filesystem capacity/inodes, cache/build directories and Docker's own
# accounting without pruning shared state or masking the caller's test status.
set -eu
echo "DISK_USAGE ${1:-unspecified-phase}"
df -h . /tmp
df -i . /tmp
for directory in .cache/archives .cache/os build /opt/atlas; do
    if test -d "$directory"; then
        du -sh "$directory"
    fi
done
if command -v docker >/dev/null 2>&1; then
    # Docker accounting can race snapshot unpacking. Preserve its error output,
    # but keep this informational query from preventing the actual test suites.
    docker system df || echo 'Docker disk accounting unavailable.'
fi
