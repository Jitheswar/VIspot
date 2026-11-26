#!/usr/bin/env bash
# REA CLI wrapper: supported Node runtime + all REA/Ghidra state kept in the repo.
# Usage: scripts/rea.sh <rea args...>   e.g. scripts/rea.sh decompile "$GAME/game_scarlett_master.exe" 0x1455de048
#
# REA's Ghidra backend stages a transient copy of the target binary in its
# session root. Owner decision (2026-11-26): allowed only inside the repo.
# REA ignores TMPDIR values containing a dot-prefixed path element (e.g.
# .cache) and falls back to /tmp, so the session root is target/rea/tmp
# (gitignored, no dot elements). Stray session dirs are removed on exit.
set -uo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
node_bin="${VISPOT_REA_NODE_BIN:-$HOME/.local/share/mise/installs/node/26.13.1/bin}"
tmp="$root/target/rea/tmp"
r="$root/.cache/rea"
mkdir -p "$tmp" "$r/xdg-cache" "$r/xdg-data"
case "$tmp" in */.*) echo "rea.sh: session root $tmp contains a dot element; REA would fall back to /tmp" >&2; exit 2 ;; esac
cleanup() {
  # Only remove session dirs no live Ghidra process still uses.
  for d in "$tmp"/rea-ghidra-*; do
    [ -d "$d" ] || continue
    pgrep -f -- "$d" >/dev/null 2>&1 || rm -rf -- "$d"
  done
}
trap cleanup EXIT
PATH="$node_bin:$PATH" TMPDIR="$tmp" XDG_CACHE_HOME="$r/xdg-cache" XDG_DATA_HOME="$r/xdg-data" \
  rea "$@"
