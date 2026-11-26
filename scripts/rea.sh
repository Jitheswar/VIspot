#!/usr/bin/env bash
# REA CLI wrapper: supported Node runtime + all REA/Ghidra state kept in .cache/rea.
# Usage: scripts/rea.sh <rea args...>   e.g. scripts/rea.sh decompile "$GAME/game_scarlett_master.exe" 0x1455de048
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
node_bin="${VISPOT_REA_NODE_BIN:-$HOME/.local/share/mise/installs/node/26.13.1/bin}"
r="$root/.cache/rea"; mkdir -p "$r/tmp" "$r/xdg-cache" "$r/xdg-data"
PATH="$node_bin:$PATH" TMPDIR="$r/tmp" XDG_CACHE_HOME="$r/xdg-cache" XDG_DATA_HOME="$r/xdg-data" \
  exec rea "$@"
