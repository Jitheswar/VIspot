#!/usr/bin/env bash
# Build the Gfx10-backed shim or the Windows-side AddrLib comparison test.
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$dir/../.." && pwd)"
addr="$root/third_party/addrlib"
cxx="${VISPOT_MINGW_CXX:-x86_64-w64-mingw32-g++}"
out="${VISPOT_XG_OUT:-$root/target/win64-dlls}" # VISPOT_XG_OUT: private DLL dir
mkdir -p "$out" "$root/target/xg/tmp"
export TMPDIR="$root/target/xg/tmp"
common=(-std=gnu++17 -mbmi -mbmi2 -O2 -g -DDEBUG=0 -DLITTLEENDIAN_CPU -DADDR_FASTCALL=
        -I"$root/shims/include" -I"$addr/inc" -I"$addr/src" -I"$addr/src/core" -I"$addr/src/chip/gfx10"
        -ffunction-sections -fdata-sections -static -Wl,--gc-sections)
sources=("$addr/src/addrinterface.cpp" "$addr"/src/core/*.cpp "$addr/src/gfx10/gfx10addrlib.cpp")
if [ "${1:-}" = --test ]; then
  "$cxx" "${common[@]}" -o "$root/target/xg/xg-layout-test.exe" "$dir/tests/layout.cpp" "${sources[@]}"
else
  "$cxx" "${common[@]}" -shared -o "$out/xg_xs.dll" "$dir/xg_xs.cpp" "${sources[@]}"
fi
