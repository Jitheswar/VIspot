#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
fixtures="$root/tests/win/spirv"
out="$root/target/win-tests/spirv"
export TMPDIR="$root/target/tmp"
mkdir -p "$out" "$TMPDIR"
for asm in "$fixtures"/*.spvasm; do
  spv="$out/$(basename "${asm%.spvasm}").spv"
  spirv-as --target-env vulkan1.3 "$asm" -o "$spv"
  spirv-val --target-env vulkan1.3 "$spv"
done
python3 "$fixtures/pack.py" "$out"
"${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}" -O2 -Wall -Wextra -Werror -I"$out" \
  -o "$out/vspv_test.exe" "$fixtures/test.c" -ld3d12 -ldxguid
"$root/scripts/run.sh" --headless --timeout 90 -- "$out/vspv_test.exe"
