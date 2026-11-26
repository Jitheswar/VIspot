#!/usr/bin/env bash
# Hyprland placement for VIspot game windows (owner preference):
# open on the first FREE numbered workspace (>= 3), show it, never use the
# owner's workspaces. Usage:
#   ws=$(scripts/hypr-place.sh pick)            # choose + switch to workspace
#   scripts/hypr-place.sh watch WS RUN_ID SECS  # keep our windows on WS
set -euo pipefail
command -v hyprctl >/dev/null && [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] || exit 0
case "${1:-}" in
  pick)
    used=$(hyprctl workspaces -j | python3 -c 'import json,sys; print(" ".join(str(w["id"]) for w in json.load(sys.stdin) if w["windows"] > 0))')
    ws=3; while [[ " $used " == *" $ws "* ]]; do ws=$((ws + 1)); done
    hyprctl dispatch "hl.dsp.focus({ workspace = $ws })" >/dev/null 2>&1 ||
      hyprctl dispatch workspace "$ws" >/dev/null
    echo "$ws" ;;
  watch)
    ws="$2" id="$3" secs="${4:-600}"; end=$((SECONDS + secs))
    while [ $SECONDS -lt $end ]; do
      hyprctl clients -j | python3 -c '
import json, sys
ws, rid = int(sys.argv[1]), sys.argv[2]
for c in json.load(sys.stdin):
    try:
        env = open(f"/proc/{c["pid"]}/environ", "rb").read().split(b"\0")
    except OSError:
        continue
    if f"VISPOT_RUN_ID={rid}".encode() in env and c["workspace"]["id"] != ws:
        print(c["pid"])' "$ws" "$id" | while read -r pid; do
          hyprctl dispatch "hl.dsp.window.move({ workspace = $ws, window = \"pid:$pid\", follow = false })" >/dev/null 2>&1 ||
            hyprctl dispatch movetoworkspacesilent "$ws,pid:$pid" >/dev/null
        done
      sleep 1
    done ;;
esac
