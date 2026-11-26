#!/usr/bin/env bash
# Builds (once) an analyzed Ghidra project of the title exe inside the repo, for
# REA to reuse via REA_GHIDRA_PROJECT_PATH (REA's own first analysis of the
# ~115 MB exe does not finish within its session limits).
# Owner decision: Ghidra's project copy of the exe may live only inside the repo
# (target/rea/project, gitignored). Nothing is written to $HOME.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
game="${VISPOT_GAME_DIR:-$(sed -n 's/^VISPOT_GAME_DIR=//p' "$root/.vispot.local")}"
ghidra="${VISPOT_GHIDRA_DIR:-$HOME/.local/share/ghidra/ghidra_12.2_PUBLIC}"
java_home="${VISPOT_JAVA_HOME:-$HOME/.local/share/mise/installs/java/27.0.1.1+4}"
proj="$root/target/rea/project"; home="$root/target/rea/ghidra-home"; tmp="$root/target/rea/tmp"
mkdir -p "$proj" "$home" "$tmp"
avail_kib=$(awk '/MemAvailable/ {print $2}' /proc/meminfo)
heap_mib=$(( avail_kib * 7 / 10 / 1024 )); [ "$heap_mib" -lt 4096 ] && heap_mib=4096
export JAVA_HOME="$java_home" MAXMEM="${heap_mib}M"
export _JAVA_OPTIONS="-Duser.home=$home -Djava.io.tmpdir=$tmp"
# Ghidra also derives cache/config dirs from $HOME / XDG vars (not user.home).
export HOME="$home" XDG_CACHE_HOME="$home/.cache" XDG_CONFIG_HOME="$home/.config" XDG_DATA_HOME="$home/.local/share"
exec "$ghidra/support/analyzeHeadless" "$proj" vispot-title \
  -import "$game/game_scarlett_master.exe" -overwrite \
  -scriptPath "$root/scripts/ghidra" -preScript VispotLeanAnalysis.java \
  -analysisTimeoutPerFile "${VISPOT_GHIDRA_TIMEOUT_S:-21600}" \
  -log "$root/.cache/logs/ghidra-project.log"
