#!/usr/bin/env bash
# Offline pipeline warming (`vispot precompile`): compiles every recorded mesh
# PSO (.cache/pipelines/corpus, written by title runs) into the per-pipeline
# store (.cache/pipelines/store), so the next title boot creates them from
# driver binaries instead of compiling. Resumable and incremental: stored
# pipelines are skipped, an interrupted run keeps what it finished (atomic
# writes). Needs no game files. Takes the run lock like scripts/run.sh.
# Usage: scripts/precompile.sh [THREADS=logical CPUs] [TIMEOUT_SECS=14400]
# Honors VISPOT_DLL_DIR / VISPOT_VKD3D_DIR like run.sh.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
dll_dir="${VISPOT_DLL_DIR:-$root/target/win64-dlls}"
exe="$dll_dir/tools/vispot_precompile.exe"
[ -f "$exe" ] || { echo "precompile.sh: $exe missing (shims/build.sh d3d12_xs)" >&2; exit 1; }
n=$(ls "$root/.cache/pipelines/corpus" 2>/dev/null | wc -l)
echo "precompile.sh: $n corpus records"
# Long background work: queue behind tests and title runs.
export VISPOT_RUN_PRIO=${VISPOT_RUN_PRIO:-2}
exec "$root/scripts/run.sh" --headless --timeout "${2:-14400}" -- "$exe" "${1:-0}"
