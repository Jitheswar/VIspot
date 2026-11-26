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
  # REA hardcodes a small checkpoint-lease directory under /tmp; remove it
  # when no Ghidra session is alive (nothing may persist outside the repo).
  pgrep -f AnalyzeHeadless >/dev/null 2>&1 || rm -rf -- "/tmp/rea-ghidra-checkpoint-leases-$(id -u)"
}
trap cleanup EXIT
# Analyzed programs are checkpointed so the (slow) first import of a large
# binary happens once; later queries reuse it. Dot-free path, gitignored.
# Prefer the pre-analyzed project from scripts/ghidra-project.sh when present
# (REA rejects combining it with a checkpoint dir).
if [ -z "${REA_GHIDRA_PROJECT_PATH:-}" ] && [ -z "${REA_GHIDRA_CHECKPOINT_DIR:-}" ] \
   && [ -f "$root/target/rea/project/vispot-title.gpr" ]; then
  export REA_GHIDRA_PROJECT_PATH="$root/target/rea/project/vispot-title.gpr"
fi
if [ -z "${REA_GHIDRA_PROJECT_PATH:-}" ]; then
  export REA_GHIDRA_CHECKPOINT_DIR="${REA_GHIDRA_CHECKPOINT_DIR:-$root/target/rea/checkpoints}"
  mkdir -p "$REA_GHIDRA_CHECKPOINT_DIR"
fi
# Ghidra heap from currently available memory (40%, at least 2 GiB); no fixed size.
if [ -z "${GHIDRA_HEADLESS_MAXMEM:-}" ]; then
  avail_kib=$(awk '/MemAvailable/ {print $2}' /proc/meminfo)
  heap_mib=$(( avail_kib * 4 / 10 / 1024 )); [ "$heap_mib" -lt 2048 ] && heap_mib=2048
  export GHIDRA_HEADLESS_MAXMEM="${heap_mib}M"
fi
# First analysis of the ~115 MB title exe exceeds REA's 330 s default.
export REA_GHIDRA_STARTUP_TIMEOUT_MS="${REA_GHIDRA_STARTUP_TIMEOUT_MS:-14400000}"
PATH="$node_bin:$PATH" TMPDIR="$tmp" XDG_CACHE_HOME="$r/xdg-cache" XDG_DATA_HOME="$r/xdg-data" \
  rea "$@"
