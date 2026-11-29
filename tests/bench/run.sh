#!/usr/bin/env bash
# Builds and runs the native constant-ring placement microbenchmark
# (tests/bench/ring_read.c). Hardware-dependent: local only, not in CI.
# Usage: tests/bench/run.sh [BUFFER_MIB=32] [DRAWS=2000]
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/target/bench"; mkdir -p "$out"
glslc --target-env=vulkan1.3 -O -o "$out/ring_read.spv" "$root/tests/bench/ring_read.comp"
cc -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror -o "$out/ring_read" "$root/tests/bench/ring_read.c" -lvulkan
# Keep driver shader caches inside the repo.
export XDG_CACHE_HOME="$root/.cache" __GL_SHADER_DISK_CACHE_PATH="$root/.cache/nv" MESA_SHADER_CACHE_DIR="$root/.cache/mesa"
"$out/ring_read" "$out/ring_read.spv" "${1:-32}" "${2:-2000}"
