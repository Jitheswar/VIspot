#!/usr/bin/env bash
# Sandboxed VIspot launcher (interim shell form of vispot-launcher).
# - Game dir bind-mounted READ-ONLY; network namespace unshared (zero sockets).
# - Wine prefix, driver and shader caches confined to .cache/.
# - RLIMIT_CORE=0; dies with parent.
# Usage: scripts/run.sh [--headless] [--timeout SECS] [--] [wine program args...]
#   default program: G:\game_scarlett_master.exe (G: = game dir, read-only)
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
game="${VISPOT_GAME_DIR:-$(sed -n 's/^VISPOT_GAME_DIR=//p' "$root/.vispot.local" 2>/dev/null)}"
[ -n "$game" ] && [ -d "$game" ] || { echo "run.sh: VISPOT_GAME_DIR not resolved" >&2; exit 1; }

headless=0 timeout_s=0
while [ $# -gt 0 ]; do
  case "$1" in
    --headless) headless=1; shift ;;
    --timeout) timeout_s="$2"; shift 2 ;;
    --) shift; break ;;
    *) break ;;
  esac
done
[ $# -gt 0 ] || set -- 'G:\game_scarlett_master.exe'

c="$root/.cache"
mkdir -p "$c"/{wineprefix,pipelines,shaders,driver,saves,logs,run,xdg}
export WINEPREFIX="$c/wineprefix"
# One title run at a time (shared prefix, wineserver and GPU): parallel agents
# queue here, bounded by VISPOT_RUN_LOCK_WAIT seconds (default 1200).
. "$root/scripts/run-lock.sh"
vispot_run_lock 9 "$c/run/run.lock" "${VISPOT_RUN_LOCK_WAIT:-1200}" || { echo "run.sh: another title run holds the lock" >&2; exit 75; }
run_without_lock_fds() {
  vispot_run_without_lock_fds "$c/run/run.lock" "$@"
}
# A wineserver left over from the previous run (it lingers after exit) keeps
# that run's desktop process. After a --headless run (WAYLAND_DISPLAY unset)
# that desktop has no display driver, and the title's CreateWindowExA fails
# ("nodrv_CreateWindow"), so renderer init fails and the title faults at
# 0x145EB24BF. Every run therefore starts a fresh server (bounded wait).
# VISPOT_KEEP_WINESERVER=1 skips this (diagnostics only).
if [ "${VISPOT_KEEP_WINESERVER:-0}" != 1 ]; then
  run_without_lock_fds wineserver -k >/dev/null 2>&1 || true
  run_without_lock_fds timeout 30 wineserver -w >/dev/null 2>&1 || true
fi
# Shim DLLs are symlinked into the private prefix's system32 (Wine only
# consults WINEDLLPATH for names that already exist there).
sys32="$WINEPREFIX/drive_c/windows/system32"
# Xbox titles see their package at G:. Map it to the game dir, which bwrap
# mounts read-only (a symlink inside the private prefix; nothing is copied).
prefix_version=2
if [ "$(cat "$WINEPREFIX/.vispot-init" 2>/dev/null)" != "$prefix_version" ]; then
  [ -d "$sys32" ] || WINEDEBUG=-all run_without_lock_fds wineboot -i >/dev/null 2>&1
  # Crashes print a text backtrace instead of opening winedbg's dialog.
  WINEDEBUG=-all run_without_lock_fds wine reg add 'HKCU\Software\Wine\WineDbg' /v ShowCrashDialog /t REG_DWORD /d 0 /f >/dev/null 2>&1
  echo "$prefix_version" > "$WINEPREFIX/.vispot-init"
fi
# Console profile: the title's device-type probe (and our XSystemGetDeviceType)
# reads OEM\ConsoleMode. VISPOT_CONSOLE=s (default): Xbox Series S (Lockhart,
# 0x60), which presents a 1920x1080 game plane plus an interface plane.
# VISPOT_CONSOLE=x: Series X (Anaconda, 0x64), one 3840x2160 plane. The value
# is read from system.reg (no Wine start) and rewritten only when it differs.
case "${VISPOT_CONSOLE:-s}" in
  s|S) console_mode=00000060 ;;
  x|X) console_mode=00000064 ;;
  *) echo "run.sh: VISPOT_CONSOLE must be s or x" >&2; exit 2 ;;
esac
current_mode="$(VISPOT_OEM_KEY='[Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM]' awk '
  index($0, ENVIRON["VISPOT_OEM_KEY"]) == 1 { s = 1; next } /^\[/ { s = 0 }
  s && /^"ConsoleMode"=dword:/ { sub(/^"ConsoleMode"=dword:/, ""); print; exit }' "$WINEPREFIX/system.reg" 2>/dev/null)"
if [ "$current_mode" != "$console_mode" ]; then
  WINEDEBUG=-all run_without_lock_fds wine reg add 'HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM' /v ConsoleMode /t REG_DWORD /d "0x$console_mode" /f >/dev/null 2>&1
  # Flush the registry to system.reg now, so the next run's check sees it.
  run_without_lock_fds timeout 30 wineserver -k >/dev/null 2>&1 || true
  run_without_lock_fds timeout 30 wineserver -w >/dev/null 2>&1 || true
  echo "run.sh: console profile ${VISPOT_CONSOLE:-s} (ConsoleMode 0x$console_mode)" >&2
fi
ln -sfn "$game" "$WINEPREFIX/dosdevices/g:"
shim_overrides=""
# VISPOT_DLL_DIR (e.g. a bisect worktree's target/win64-dlls) overrides the shim
# DLL directory for this run; the symlinks are re-pointed on every run.
dll_dir="${VISPOT_DLL_DIR:-$root/target/win64-dlls}"
for d in "$dll_dir"/*.dll; do
  [ -e "$d" ] || continue
  b="$(basename "$d")"
  ln -sfn "$d" "$sys32/$b"
  shim_overrides+="${shim_overrides:+,}${b%.dll}"
done
# VIspot's Unixlib (shims/vispot_unix): a Wine builtin, found through
# WINEDLLPATH once its PE half exists in system32. Callers disable the
# features that need it when it is missing (e.g. an older VISPOT_DLL_DIR).
builtin_overrides=""
if [ -f "$dll_dir/unix/vispot_unix.dll" ] && [ -f "$dll_dir/unix/vispot_unix.so" ]; then
  ln -sfn "$dll_dir/unix/vispot_unix.dll" "$sys32/vispot_unix.dll"
  export WINEDLLPATH="$dll_dir/unix${WINEDLLPATH:+:$WINEDLLPATH}"
  builtin_overrides="vispot_unix=b;"
else
  rm -f "$sys32/vispot_unix.dll"
fi
# D3D12 backend: vkd3d-proton d3d12/d3d12core + DXVK dxgi (paths overridable).
# Prefer the pinned build when both DLLs exist. VISPOT_VKD3D_REPO=0 uses
# the installed backend by default.
repo_vkd3d="$root/target/vkd3d-build/x64"
default_vkd3d=/usr/share/vkd3d-proton/x64
if [ "${VISPOT_VKD3D_REPO:-1}" = 1 ] && [ -f "$repo_vkd3d/d3d12.dll" ] && [ -f "$repo_vkd3d/d3d12core.dll" ]; then
  default_vkd3d="$repo_vkd3d"
fi
vkd3d_dir="${VISPOT_VKD3D_DIR:-$default_vkd3d}"
dxvk_dir="${VISPOT_DXVK_DIR:-/usr/share/dxvk/x64}"
for d in "$vkd3d_dir/d3d12.dll" "$vkd3d_dir/d3d12core.dll" "$dxvk_dir/dxgi.dll"; do
  if [ -f "$d" ]; then
    ln -sfn "$d" "$sys32/$(basename "$d")"
    b="$(basename "$d")"; shim_overrides+="${shim_overrides:+,}${b%.dll}"
  else
    echo "run.sh: warning: $d missing (D3D12 backend unavailable)" >&2
  fi
done
# Shims must win over Wine builtins of the same name (e.g. gameinput).
# BCPack decoding uses the owner's licensed GDKX PC-tools BCPack.dll when it has
# been extracted to the gitignored target/gdkx/xbtc/ (never committed). Without
# it XCRDAPI zero-fills BCPack requests.
if [ -z "${VISPOT_BCPACK_DLL:-}" ] && [ -f "$root/target/gdkx/xbtc/BCPack.dll" ]; then
  export VISPOT_BCPACK_DLL="Z:$(printf '%s' "$root/target/gdkx/xbtc/BCPack.dll" | tr '/' '\\')"
fi
# Texture layouts come from the owner's licensed GDKX PC-tools xg_xs.dll when it
# has been extracted to the gitignored target/gdkx/pc/ (never committed). Our shim
# is also named xg_xs.dll, so the official one is loaded from a renamed copy
# beside it. Without it xg_xs uses its clean-room AddrLib layouts.
# VISPOT_XG_DLL= (empty) forces the clean-room path.
official_xg="$root/target/gdkx/pc/xg_xs.dll"
if [ -z "${VISPOT_XG_DLL+set}" ] && [ -f "$official_xg" ]; then
  renamed_xg="$root/target/gdkx/pc/xg_xs_official.dll"
  cmp -s "$official_xg" "$renamed_xg" 2>/dev/null || cp -f "$official_xg" "$renamed_xg"
  export VISPOT_XG_DLL="Z:$(printf '%s' "$renamed_xg" | tr '/' '\\')"
fi
# XG hardware version follows the console profile: 4 Lockhart (S), 5 Anaconda (X).
if [ -z "${VISPOT_XG_HARDWARE:-}" ]; then
  case "${console_mode:-}" in 00000060) export VISPOT_XG_HARDWARE=4 ;; *) export VISPOT_XG_HARDWARE=5 ;; esac
fi
export WINEDLLOVERRIDES="mscoree,mshtml=;${shim_overrides:+$shim_overrides=n;}${builtin_overrides}${WINEDLLOVERRIDES:-}"
export WINEDEBUG="${WINEDEBUG:-err+all,fixme-all}"
export XDG_CACHE_HOME="$c/xdg"
export VKD3D_SHADER_CACHE_PATH="$c/pipelines"
# Per-pipeline stores and corpus are shared by all checkouts (scripts/shared-stores.sh).
. "$root/scripts/shared-stores.sh"
vispot_shared_stores "$c/pipelines"
export __GL_SHADER_DISK_CACHE_PATH="$c/driver" __GL_SHADER_DISK_CACHE=1
# The NVIDIA cache is wiped once it outgrows its size limit (~1 GB): giant
# RDNA2 compute binaries filled it and the next boot cold-compiled the title's
# ~32k graphics PSOs synchronously (~100 s before the first frames, run dc3a).
# It lives in .cache/driver, so keep it (VISPOT_DRIVER_CACHE_CLEANUP=1 restores
# the driver's cleanup).
[ "${VISPOT_DRIVER_CACHE_CLEANUP:-0}" = 1 ] || export __GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1
export MESA_SHADER_CACHE_DIR="$c/driver"
# Cap glibc malloc arenas so libnvidia-glcore/libnvidia-gpucomp do not retain
# dozens of sticky 64 MiB per-thread arenas on 15 GiB hosts.
export MALLOC_ARENA_MAX="${VISPOT_MALLOC_ARENA_MAX:-4}"
unset DISPLAY
if [ "$headless" = 1 ]; then unset WAYLAND_DISPLAY; fi

# Windowed runs: move the game silently to Hyprland workspace 5 (VISPOT_HYPR_WS overrides).
export VISPOT_RUN_ID="vispot-$$-$RANDOM"
# Unattended runs (no terminal: agents, scripts, CI) drive the menus with the
# repeating input script so they never stall waiting for a button press. A run
# started from a terminal (the owner playing) gets no injected input.
# VISPOT_INPUT_SCRIPT=none disables it; any other value is used as given.
if [ -z "${VISPOT_INPUT_SCRIPT:-}" ] && [ "$headless" = 0 ] && [ ! -t 0 ] && [ ! -t 1 ] && [ -f "$root/scripts/inputs/auto.txt" ]; then
  export VISPOT_INPUT_SCRIPT="$(tr -d '\n ' < "$root/scripts/inputs/auto.txt")"
elif [ "${VISPOT_INPUT_SCRIPT:-}" = none ]; then
  unset VISPOT_INPUT_SCRIPT
fi
if [ "$headless" = 0 ]; then
  # NVIDIA + Wayland: until a native Vulkan Wayland client has presented once
  # in the session, every swapchain Wine creates fails (vkCreateSwapchainKHR
  # VK_ERROR_UNKNOWN, white game window; seen after two boots on 2026-11-30).
  # Warm the path once per boot with a short native vkcube on the game's
  # workspace. Skipped without vkcube (vulkan-tools) or with VISPOT_WSI_WARM=0.
  boot_id=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null || true)
  warm_mark="$c/run/wsi-warm-$boot_id"
  if [ "${VISPOT_WSI_WARM:-1}" = 1 ] && [ -n "${WAYLAND_DISPLAY:-}" ] && [ -n "$boot_id" ] && [ ! -e "$warm_mark" ] &&
     command -v vkcube >/dev/null; then
    rm -f "$c"/run/wsi-warm-* 2>/dev/null || true
    if [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] && command -v hyprctl >/dev/null; then
      hyprctl dispatch "hl.dsp.exec_cmd(\"timeout 5 vkcube --wsi wayland --c 30\", { workspace = \"${VISPOT_HYPR_WS:-5} silent\" })" >/dev/null 2>&1 ||
        hyprctl dispatch exec "[workspace ${VISPOT_HYPR_WS:-5} silent] timeout 5 vkcube --wsi wayland --c 30" >/dev/null 2>&1 || true
      sleep 3
    else
      timeout 10 vkcube --wsi wayland --c 30 >/dev/null 2>&1 || true
    fi
    : > "$warm_mark"
  fi
  ws=$("$root/scripts/hypr-place.sh" pick || true)
  if [ -n "$ws" ]; then
    echo "run.sh: game window -> Hyprland workspace $ws" >&2
    "$root/scripts/hypr-place.sh" watch "$ws" "$VISPOT_RUN_ID" "${timeout_s/#0/3600}" 9>&- &
    trap 'kill $! 2>/dev/null' EXIT
  fi
fi

ulimit -c 0
# A GPU hang (NVIDIA Xid) ends the run. The device is lost, so nothing after
# it is useful. The lost device also floods the log with vkd3d shared-fence
# errors (1.4 GB in 10 min), and the run would hold the GPU lock until its
# timeout. Allow VISPOT_XID_GRACE seconds (default 30) for the hang report
# (GPU crumbs), then stop the title. VISPOT_XID_STOP=0 disables this.
if [ "${VISPOT_XID_STOP:-1}" = 1 ] && command -v journalctl >/dev/null; then
  (
    t0=$(date +%s) run_sh=$$
    while kill -0 "$run_sh" 2>/dev/null; do
      if journalctl -k -q -o cat --since "@$t0" 2>/dev/null | grep -q 'NVRM: Xid .*name=game_scarlett_m'; then
        echo "run.sh: GPU hang (NVIDIA Xid) in the kernel log; stopping the title in ${VISPOT_XID_GRACE:-30} s" >&2
        sleep "${VISPOT_XID_GRACE:-30}"
        pkill -TERM -P "$run_sh" -x timeout 2>/dev/null
        pkill -TERM -P "$run_sh" -x bwrap 2>/dev/null
        exit 0
      fi
      sleep 5
    done
  ) 9>&- &
fi
cmd=(bwrap --dev-bind / / --ro-bind "$game" "$game" --unshare-net --die-with-parent)
if [ -n "${VISPOT_MMAP_OWNERS:-}" ]; then
  cmd+=(--setenv LD_PRELOAD "$VISPOT_MMAP_OWNERS${LD_PRELOAD:+:$LD_PRELOAD}")
fi
# Allow large compiler allocations to return directly to the kernel on free.
# An unset override leaves the allocator's adaptive threshold in effect.
if [ -n "${VISPOT_MALLOC_MMAP_THRESHOLD:-}" ]; then
  cmd+=(--setenv MALLOC_MMAP_THRESHOLD_ "$VISPOT_MALLOC_MMAP_THRESHOLD")
fi
cmd+=(--chdir "$c/run" wine "$@")
if [ "$timeout_s" != 0 ]; then cmd=(timeout -k 5 "$timeout_s" "${cmd[@]}"); fi
run_without_lock_fds "${cmd[@]}"
