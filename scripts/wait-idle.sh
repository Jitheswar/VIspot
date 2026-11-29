#!/usr/bin/env bash
# Wait until no title run or shim build is active, by taking the shared run
# lock (.cache/run/run.lock) the same way run.sh and shims/build.sh do.
# Use this instead of `pgrep -f <pattern>` loops: a pgrep -f loop matches its
# own command line (which contains the pattern) and never ends, which has
# deadlocked parallel agents.
# Usage: scripts/wait-idle.sh [TIMEOUT_SECS=3600]   (exit 75 on timeout)
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$root/.cache/run"
exec 9>"$root/.cache/run/run.lock"
flock -w "${1:-3600}" 9 || exit 75
