#!/usr/bin/env bash
# Offline pipeline warming (`vispot precompile`): compiles RDNA2 compute
# shaders (.cache/pipelines/corpus/<xx>/*.cjob) into
# .cache/pipelines/compute-store and recorded mesh PSOs (.mjob) into
# .cache/pipelines/store, so the next title boot creates them from driver
# binaries instead of compiling. Resumable and incremental: stored pipelines
# are skipped, an interrupted run keeps what it finished (atomic writes).
# Takes the run lock like scripts/run.sh.
# Usage: scripts/precompile.sh [THREADS=logical CPUs] [TIMEOUT_SECS=14400]
# Optional: VISPOT_PRECOMPILE_ONLY=compute|mesh|all (default all).
# Honors VISPOT_DLL_DIR / VISPOT_VKD3D_DIR like run.sh.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
dll_dir="${VISPOT_DLL_DIR:-$root/target/win64-dlls}"
exe="$dll_dir/tools/vispot_precompile.exe"
[ -f "$exe" ] || { echo "precompile.sh: $exe missing (shims/build.sh d3d12_xs)" >&2; exit 1; }
nm=$(find "$root/.cache/pipelines/corpus/" -maxdepth 2 -name '*.mjob' 2>/dev/null | wc -l || true)
nc=$(find "$root/.cache/pipelines/corpus/" -maxdepth 2 -name '*.cjob' 2>/dev/null | wc -l || true)
echo "precompile.sh: $nc compute (.cjob) + $nm mesh (.mjob) corpus records"
# Long background work: queue behind tests and title runs.
export VISPOT_RUN_PRIO=${VISPOT_RUN_PRIO:-2}
# Giant compute modules compile last, in the order title runs first needed
# them (cold compiles and dispatch waits in .cache/logs), so a partly warmed
# store already covers the boot.
first="$root/.cache/pipelines/precompile-first.txt"
if [ -z "${VISPOT_PRECOMPILE_FIRST:-}" ]; then
  ls -tr "$root"/.cache/logs/*.log 2>/dev/null | xargs -r grep -ohE \
    'RDNA2 compute pipeline [0-9a-f]{16}: compiling|dispatch waited [0-9]+ ms for compute PSO #[0-9]+ \([0-9a-f]{16}' \
    | grep -oE '[0-9a-f]{16}' | awk '!s[$0]++' > "$first.tmp" && mv "$first.tmp" "$first" || true
  [ -s "$first" ] && export VISPOT_PRECOMPILE_FIRST="Z:$first"
fi
# Offline, nothing else competes for host memory: one more giant compile than
# in the title (compile admission still keeps the memory reserve).
export VISPOT_MESH_GIANT_COMPILES="${VISPOT_MESH_GIANT_COMPILES:-3}"
# Long background work: queue behind tests and title runs.
export VISPOT_RUN_PRIO=${VISPOT_RUN_PRIO:-2}
exec "$root/scripts/run.sh" --headless --timeout "${2:-14400}" -- "$exe" "${1:-0}"
