#!/usr/bin/env bash
# XAPU regression test without the GPU or the shared run lock:
# builds xapu.dll and tests/win/xapu_opus.c, then runs the test in a private
# headless prefix (.cache/unit-prefix). Same checks as `tests/win/run.sh`'s
# xapu_opus entry; use this while a title run holds the lock.
#   tests/win/xapu-unit.sh        -> prints "PASS xapu opus: ..." or "FAIL ..."
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
cc="${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}"
out="$root/target/xapu-unit"; mkdir -p "$out"
"$root/third_party/opus/build-opus.sh" >/dev/null
opus=(-I"$root/target/opus-mingw/include")
"$cc" -shared -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11 -fno-strict-aliasing \
  -I"$root/shims/include" "${opus[@]}" -o "$out/xapu.dll" "$root/shims/xapu/xapu.c" \
  "$root/target/opus-mingw/lib/libopus.a" -static-libgcc -Wl,--enable-stdcall-fixup -Wl,--kill-at
"$cc" -O2 -Wall -Wextra -Werror "${opus[@]}" -o "$out/xapu_opus.exe" "$root/tests/win/xapu_opus.c" \
  "$root/target/opus-mingw/lib/libopus.a"
export WINEPREFIX="$root/.cache/unit-prefix" XDG_CACHE_HOME="$root/.cache/xdg" WINEDEBUG=-all \
  WINEDLLOVERRIDES="mscoree,mshtml="
unset DISPLAY WAYLAND_DISPLAY
[ -d "$WINEPREFIX/drive_c/windows/system32" ] || timeout 300 wineboot -i >/dev/null 2>&1
set +e
result="$(timeout 120 wine "$out/xapu_opus.exe" 2>&1 | grep -E '^(PASS|FAIL|stereo)')"
wineserver -k 2>/dev/null
set -e
echo "$result"
grep -q '^PASS xapu opus' <<<"$result" && ! grep -q '^FAIL' <<<"$result"
