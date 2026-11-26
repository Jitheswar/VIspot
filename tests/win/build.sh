#!/usr/bin/env bash
# Builds Windows-side test programs into target/win-tests/.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/target/win-tests"; mkdir -p "$out"
cc="${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}"
"$cc" -O2 -Wall -Werror -o "$out/d3d12_smoke.exe" "$root/tests/win/d3d12_smoke.c" -ld3d12 -ldxgi -ldxguid
"$cc" -O2 -Wall -Werror -o "$out/placeholder_probe.exe" "$root/tests/win/placeholder_probe.c"
echo "built $out/{d3d12_smoke,placeholder_probe}.exe"
