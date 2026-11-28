#!/usr/bin/env bash
# Port quality scoreboard: plays the title unattended (scripts/inputs/auto.txt)
# and grades every area the owner cares about, in target/quality/NAME/report.md.
#
# Usage: scripts/quality-run.sh NAME [SECONDS=900] [SHOT_EVERY=60]
#
# Graded areas (see analysis/production-optimization.md):
#   stability  - crashes, unhandled exceptions, NVIDIA out-of-memory (kernel log)
#   shaders    - untranslated/placeholder pipelines, skipped draws/dispatches,
#                slow pipeline compiles (stutter source)
#   textures   - texture upload stats, detile time, BCPack decode failures
#   memory     - VRAM and game RAM peaks (sampled), NVRM OOM events
#   CPU        - CPU cores the game process keeps busy (user + system time)
#   leaks      - VRAM/RAM growth rate over the 2nd half (must stay flat)
#   smoothness - frame-time intervals (median / worst), presents per second
#   picture    - screenshots every SHOT_EVERY s; fully black frames are flagged
# Hardware-dependent; runs on the owner's machine, not in CI.
set -uo pipefail
cd "$(dirname "$0")/.."
name=${1:?usage: quality-run.sh NAME [SECONDS] [SHOT_EVERY]}
secs=${2:-900}
every=${3:-60}
out=target/quality/$name
mkdir -p "$out"
log=.cache/logs/q-$name.log
start_epoch=$(date +%s)
start_iso=$(date '+%Y-%m-%d %H:%M:%S')

# Resource sampler (bounded by the run's duration).
(
  end=$((SECONDS + secs + 120))
  echo "t,vram_mib,game_rss_mib,game_cpu_s" > "$out/mem.csv"
  tck=$(getconf CLK_TCK)
  while [ $SECONDS -lt $end ]; do
    v=$(nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits 2>/dev/null | head -1)
    r=$(ps -eo rss,comm | awk '$2 ~ /^game_scarlett_m/ {s+=$1} END {print int(s/1024)}')
    # Cumulative CPU seconds (user + system) of the game process.
    cpu=0
    for p in $(pgrep '^game_scarlett_m'); do
      cpu=$((cpu + $(awk '{print $14 + $15}' "/proc/$p/stat" 2>/dev/null || echo 0)))
    done
    echo "$(( $(date +%s) - start_epoch )),${v:-0},${r:-0},$((cpu / tck))" >> "$out/mem.csv"
    sleep 5
  done
) &
sampler=$!

shots=()
for ((t = every; t < secs; t += every)); do shots+=("$t"); done
VISPOT_INPUT_SCRIPT="$(tr -d '\n ' < scripts/inputs/auto.txt)" \
  timeout $((secs + 1500)) scripts/nav-run.sh "q-$name" "$secs" "${shots[@]}" > "$out/run.txt" 2>&1
kill "$sampler" 2>/dev/null; wait "$sampler" 2>/dev/null
mv .cache/logs/"q-$name".log "$log" 2>/dev/null || true
journalctl -k --since "$start_iso" 2>/dev/null | grep -c "NV_ERR_NO_MEMORY" > "$out/nvrm_oom.txt" || echo 0 > "$out/nvrm_oom.txt"

python3 scripts/quality-report.py "$name" "$secs"
