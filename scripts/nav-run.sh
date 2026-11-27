#!/usr/bin/env bash
# Bounded title run + workspace-5 screenshots at the given seconds after the game starts.
# Usage: scripts/nav-run.sh NAME RUNSECS T1 T2 ...  (log: .cache/logs/NAME.log, shots: target/NAME_T.png)
# Pair with VISPOT_INPUT_SCRIPT (analysis/input.md) to drive menus without touching focus.
cd "$(dirname "$0")/.."
name=$1 secs=$2; shift 2
timeout $((secs + 1300)) scripts/run.sh --timeout "$secs" > .cache/logs/$name.log 2>&1 &
pid=$!
for i in $(seq 1 1400); do ps -eo comm | grep -q '^game_scarlett_m' && break; kill -0 $pid 2>/dev/null || exit 1; sleep 1; done
start=$(date +%s)
for t in "$@"; do
  while [ $(( $(date +%s) - start )) -lt $t ]; do kill -0 $pid 2>/dev/null || break 2; sleep 1; done
  id=$(hyprctl clients -j | python3 -c "import json,sys
for c in json.load(sys.stdin):
  if c.get('workspace',{}).get('id')==5: print(c.get('stableId','')); break")
  [ -n "$id" ] && grim -T "$id" target/${name}_$t.png 2>/dev/null && echo "shot $t"
done
wait $pid; echo "run rc=$?"
