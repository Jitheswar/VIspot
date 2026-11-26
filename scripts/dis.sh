#!/usr/bin/env bash
# Disassemble a small window of the game exe (read-only) around a VA.
# Usage: scripts/dis.sh HEXVA [BYTES_BEFORE=0x80] [BYTES_AFTER=0x20] [FILE=game_scarlett_master.exe]
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
game="${VISPOT_GAME_DIR:-$(sed -n 's/^VISPOT_GAME_DIR=//p' "$root/.vispot.local")}"
va=$(( $1 )); before=$(( ${2:-0x80} )); after=$(( ${3:-0x20} ))
llvm-objdump -d --no-show-raw-insn --start-address=$((va-before)) --stop-address=$((va+after)) \
  "$game/${4:-game_scarlett_master.exe}" | grep -vE '^\s*$|int3$|file format|Disassembly'
