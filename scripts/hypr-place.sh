#!/usr/bin/env bash
# Hyprland placement for VIspot game windows (owner preference, 2026-11-27):
# test runs go to workspace 5 silently (owner never has focus switched), never to
# the owner's active workspace. Override with
# VISPOT_HYPR_WS (e.g. a workspace number) when a visible run is wanted.
# Usage:
#   ws=$(scripts/hypr-place.sh pick)            # choose the target workspace
#   scripts/hypr-place.sh watch WS RUN_ID SECS  # keep our windows on WS
set -euo pipefail
command -v hyprctl >/dev/null && [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] || exit 0
case "${1:-}" in
  pick)
    echo "${VISPOT_HYPR_WS:-5}" ;;
  watch)
    ws="$2" id="$3" secs="${4:-600}"; end=$((SECONDS + secs))
    while [ $SECONDS -lt $end ]; do
      hyprctl clients -j | python3 -c '
import json, sys
ws, rid = sys.argv[1], sys.argv[2]
for c in json.load(sys.stdin):
    try:
        env = open(f"/proc/{c["pid"]}/environ", "rb").read().split(b"\0")
    except OSError:
        continue
    if f"VISPOT_RUN_ID={rid}".encode() in env and c["workspace"]["name"] != ws and str(c["workspace"]["id"]) != ws:
        print(c["pid"])' "$ws" "$id" | while read -r pid; do
          # Hyprland >= 0.56 Lua dispatchers. The window is not floated by
          # default: a floated 1920x1080 game window left vkCreateSwapchainKHR
          # failing (VK_ERROR_UNKNOWN, white window) on the 2026-11-30 session.
          # VISPOT_HYPR_FLOAT=1 restores floating.
          [ "${VISPOT_HYPR_FLOAT:-0}" = 1 ] && hyprctl dispatch "hl.dsp.window.float({ window = \"pid:$pid\", action = \"enable\" })" >/dev/null 2>&1 || true
          hyprctl dispatch "hl.dsp.window.move({ workspace = \"$ws\", window = \"pid:$pid\", follow = false })" >/dev/null 2>&1 ||
            hyprctl dispatch movetoworkspacesilent "$ws,pid:$pid" >/dev/null 2>&1 || true
        done
      sleep 0.3
    done ;;
esac
