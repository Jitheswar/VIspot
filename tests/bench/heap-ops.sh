#!/usr/bin/env bash
# Compare GPU accesses to VRAM, imported xmem-style pages and cached system RAM.
# Usage: tests/bench/heap-ops.sh (local GPU; shares the title run lock)
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/target/bench"
mkdir -p "$out" "$root/.cache/run"
export TMPDIR="$out"
export XDG_CACHE_HOME="$root/.cache" __GL_SHADER_DISK_CACHE_PATH="$root/.cache/nv" MESA_SHADER_CACHE_DIR="$root/.cache/mesa"
glslc --target-env=vulkan1.3 -O -o "$out/heap_ops.spv" "$root/tests/bench/heap_ops.comp"
spirv-val --target-env vulkan1.3 "$out/heap_ops.spv"
cc -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror -o "$out/heap_ops" "$root/tests/bench/ring_read.c" -lvulkan
source "$root/scripts/run-lock.sh"
vispot_run_lock 9 "$root/.cache/run/run.lock" "${VISPOT_RUN_LOCK_WAIT:-600}"
"$out/heap_ops" "$out/heap_ops.spv" 32 2000 --heap-ops
