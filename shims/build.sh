#!/usr/bin/env bash
# Builds VIspot PE shim DLLs into target/win64-dlls/ with mingw-w64.
# Usage: shims/build.sh [dll ...]   (default: every shims/<dll>/ directory)
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
out="$root/target/win64-dlls"
cc="${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}"
mkdir -p "$out"
# Never rewrite DLLs mapped into a live title run: share scripts/run.sh's lock
# (bounded by VISPOT_RUN_LOCK_WAIT, default 1200 s).
mkdir -p "$root/.cache/run"
. "$root/scripts/run-lock.sh"
VISPOT_RUN_PRIO=${VISPOT_RUN_PRIO:-0} vispot_run_lock 8 "$root/.cache/run/run.lock" "${VISPOT_RUN_LOCK_WAIT:-1200}" || { echo "build.sh: a title run holds the lock" >&2; exit 75; }

# Export names as declared in source; PE file name casing follows the importer.
declare -A pe_name=(
  [xmem]=xmem.dll [d3d12_xs]=d3d12_xs.dll [xg_xs]=xg_xs.dll [xcrdapi]=XCRDAPI.dll
  [acphal]=AcpHal.dll [chad]=chad.dll [xapu]=xapu.dll [xgameruntime]=xgameruntime.dll [gameinput]=gameinput.dll
)

dlls=("$@")
if [ ${#dlls[@]} -eq 0 ]; then
  for d in "$root"/shims/*/; do
    n="$(basename "$d")"
    [ "$n" = include ] || dlls+=("$n")
  done
fi

for n in "${dlls[@]}"; do
  name="${pe_name[$n]:-$n.dll}"
  if [ "$n" = vispot_unix ]; then
    # Wine builtin PE + Linux .so pair (a Unixlib). Kept out of $out/*.dll,
    # which run.sh loads as native DLLs; run.sh loads this one as a builtin.
    mkdir -p "$out/unix"
    "$cc" -shared -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11 \
      -o "$out/unix/vispot_unix.dll" "$root/shims/vispot_unix/vispot_unix.c" -static-libgcc
    winebuild --builtin "$out/unix/vispot_unix.dll"
    "${VISPOT_HOST_CC:-gcc}" -shared -fPIC -O2 -Wall -Wextra -Werror -std=gnu11 \
      -o "$out/unix/vispot_unix.so" "$root/shims/vispot_unix/unix/vispot_unix_so.c"
    echo "built unix/vispot_unix.dll + .so"
    continue
  fi
  if [ "$n" = xg_xs ]; then
    "$root/shims/xg_xs/build.sh"
    echo "built $name"
    continue
  fi
  extra=()
  libs=()
  if [ "$n" = xapu ]; then
    # Opus decoding for the XAPU command channel: pinned static libopus.
    "$root/third_party/opus/build-opus.sh" >/dev/null
    extra=(-I"$root/target/opus-mingw/include")
    libs=("$root/target/opus-mingw/lib/libopus.a")
  fi
  if [ "$n" = d3d12_xs ]; then
    # vkexec.c needs the Vulkan headers only (no Linux libs): expose the system
    # copies to mingw through a private include dir.
    vkinc="${VISPOT_VULKAN_INCLUDE:-/usr/include}"; vki="$root/target/vk-include"; mkdir -p "$vki"
    for h in vulkan vk_video; do ln -sfn "$vkinc/$h" "$vki/$h"; done
    extra=(-I"$vki")
    # RDNA2 translator DLL loaded by vkexec.c (optional: the executor disables itself without it).
    "$root/crates/vispot-rdna2-capi/build-win.sh" >/dev/null || echo "build.sh: warning: vispot_rdna2.dll not built" >&2
  fi
  srcs=("$root/shims/$n"/*.c)
  defs=("$root/shims/$n"/*.def)
  [ -e "${defs[0]}" ] || defs=()
  "$cc" -shared -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -std=gnu11 -fno-strict-aliasing -I"$root/shims/include" "${extra[@]}" \
    -o "$out/$name" "${srcs[@]}" "${defs[@]}" "${libs[@]}" \
    -static-libgcc -Wl,--enable-stdcall-fixup -Wl,--kill-at -ldxguid
  if [ "$n" = d3d12_xs ]; then
    # Offline pipeline warming tool (scripts/precompile.sh).
    mkdir -p "$out/tools"
    "$cc" -O2 -Wall -Wextra -Werror -o "$out/tools/vispot_precompile.exe" "$root/shims/d3d12_xs/tools/precompile.c"
  fi
  echo "built $name"
done
