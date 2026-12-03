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
# Queue for the GPU before any timer starts. Otherwise the sampler and the
# nav-run/run.sh timeouts count the time spent waiting behind other agents'
# runs, and a long queue cuts the run short. run.sh underneath reuses this
# lock (scripts/run-lock.sh).
mkdir -p .cache/run
. scripts/run-lock.sh
vispot_run_lock 9 .cache/run/run.lock "${VISPOT_RUN_LOCK_WAIT:-5400}" ||
  { echo "quality-run.sh: GPU still busy after ${VISPOT_RUN_LOCK_WAIT:-5400} s (run lock)" >&2; exit 75; }
start_epoch=$(date +%s)
start_iso=$(date '+%Y-%m-%d %H:%M:%S')

# Resource sampler (bounded by the run's duration).
(
  end=$((SECONDS + secs + 120))
  echo "t,vram_mib,game_rss_mib,game_cpu_s,rss_anon_mib,rss_file_mib,rss_shmem_mib,sys_avail_mib,sys_swap_used_mib,sys_pswpout_pages" > "$out/mem.csv"
  echo "t,pid,rss_kib,pss_kib,pss_anon_kib,pss_file_kib,pss_shmem_kib,swap_kib,locked_kib,swap_pss_kib" > "$out/smaps-rollup.csv"
  tck=$(getconf CLK_TCK)
  while [ $SECONDS -lt $end ]; do
    # A wedged driver query must not stop the host-memory samples.
    v=$(timeout -k 1 2 nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits 2>/dev/null | head -1)
    elapsed=$(( $(date +%s) - start_epoch ))
    # Use one title PID for every memory column. A fault can briefly leave a
    # second same-name process during Wine's debugger handoff.
    p=$(pgrep -o -x game_scarlett_m)
    cpu=0
    sample=0,0,0,0
    if [ -n "$p" ]; then
      cpu=$(awk '{print $14 + $15}' "/proc/$p/stat" 2>/dev/null)
      sample=$(awk '
        /^VmRSS:/ {r=$2} /^RssAnon:/ {a=$2} /^RssFile:/ {f=$2} /^RssShmem:/ {s=$2}
        END {printf "%d,%d,%d,%d", r/1024, a/1024, f/1024, s/1024}
      ' "/proc/$p/status" 2>/dev/null)
      timeout -k 1 2 awk -v t="$elapsed" -v pid="$p" '
        { fields[$1] = $2 }
        END { if ("Rss:" in fields)
          printf "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", t, pid, fields["Rss:"], fields["Pss:"],
            fields["Pss_Anon:"], fields["Pss_File:"], fields["Pss_Shmem:"], fields["Swap:"], fields["Locked:"], fields["SwapPss:"] }
      ' "/proc/$p/smaps_rollup" 2>/dev/null >> "$out/smaps-rollup.csv"
    fi
    IFS=, read -r r a f s <<< "${sample:-0,0,0,0}"
    host=$(awk '
      /^MemAvailable:/ {available = $2}
      /^SwapTotal:/ {total = $2}
      /^SwapFree:/ {free = $2}
      /^pswpout / {written = $2}
      END {printf "%d,%d,%.0f", available / 1024, (total - free) / 1024, written + 0}
    ' /proc/meminfo /proc/vmstat)
    echo "$elapsed,${v:-0},${r:-0},$((${cpu:-0} / tck)),${a:-0},${f:-0},${s:-0},${host:-0,0,0}" >> "$out/mem.csv"
    sleep 5
  done
) &
sampler=$!

# Full smaps walks are more expensive than the rollup. Sample mapping owners
# separately so a slow attribution pass does not delay the RSS/swap samples.
owners=
if [ "${VISPOT_SMAPS_OWNERS:-0}" = 1 ]; then
  (
    echo "t,pid,owner,rss_kib,pss_kib,swap_kib,swap_pss_kib"
    while :; do
      p=$(pgrep -o -x game_scarlett_m)
      if [ -n "$p" ]; then
        elapsed=$(( $(date +%s) - start_epoch ))
        timeout -k 1 12 /usr/bin/python3 scripts/smaps-owners.py "$p" "$elapsed" "$log" 2>/dev/null
      fi
      sleep 20
    done
  ) 9>&- > "$out/smaps-owners.csv" &
  owners=$!
fi

shots=()
for ((t = every; t < secs; t += every)); do shots+=("$t"); done
# The run gets its own session (setsid without fork: pid == sid), so the
# freeze watchdog can stop exactly this run and nothing else.
VISPOT_INPUT_SCRIPT="$(tr -d '\n ' < scripts/inputs/auto.txt)" \
  setsid -w timeout $((secs + 1500)) scripts/nav-run.sh "q-$name" "$secs" "${shots[@]}" > "$out/run.txt" 2>&1 &
run_sid=$!

# Freeze watchdog: once the title has presented, a run with no new present
# progress line (logged every 120 presents) for VISPOT_STALL_STOP seconds
# (default 600, 0 = off) is frozen; stop it so it frees the GPU queue.
stall=${VISPOT_STALL_STOP:-600}
(
  [ "$stall" -gt 0 ] || exit 0
  live=.cache/logs/q-$name.log off=0 last=0 seen=0
  while kill -0 "$run_sid" 2>/dev/null; do
    sleep 30
    [ -f "$live" ] || continue
    size=$(stat -c %s "$live" 2>/dev/null || echo 0)
    [ "$size" -lt "$off" ] && off=0
    # Consume the whole chunk. With pipefail, grep -q can turn a match into
    # a failure by closing the pipe while the log reader is still writing.
    if dd if="$live" iflag=skip_bytes,count_bytes skip="$off" count="$((size - off))" status=none 2>/dev/null |
        grep -F "PresentX submitted" >/dev/null; then
      seen=1 last=$SECONDS
    fi
    off=$size
    if [ "$seen" = 1 ] && [ $((SECONDS - last)) -ge "$stall" ]; then
      echo "quality-run.sh: no presents for ${stall} s, stopping frozen run" | tee -a "$out/run.txt" > "$out/frozen.txt"
      pkill -TERM -s "$run_sid"; sleep 20; pkill -KILL -s "$run_sid"
      exit 0
    fi
  done
) &
watchdog=$!
wait "$run_sid"
if [ -n "$owners" ]; then
  kill "$owners" 2>/dev/null; wait "$owners" 2>/dev/null
fi
kill "$watchdog" "$sampler" 2>/dev/null; wait "$watchdog" "$sampler" 2>/dev/null
mv .cache/logs/"q-$name".log "$log" 2>/dev/null || true
journalctl -k --since "$start_iso" 2>/dev/null | grep -c "NV_ERR_NO_MEMORY" > "$out/nvrm_oom.txt" || echo 0 > "$out/nvrm_oom.txt"

# The system Python carries NumPy; a PATH-first mise Python may not.
"${VISPOT_PYTHON:-/usr/bin/python3}" scripts/quality-report.py "$name" "$secs"
