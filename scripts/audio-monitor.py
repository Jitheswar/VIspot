#!/usr/bin/env python3
"""Watch a running title's audio without storing any audio.

Every PERIOD seconds: PipeWire state of each of the game's nodes from pw-top
(quantum, rate, format, ERR = xrun count), CPU of the busiest game threads
(from /proc schedstat: run %, runnable-wait %, context switches) and, every
PCM_EVERY seconds, 2 s of level/dropout statistics of each uncorked game
stream (scripts/audio-pcm-stats.py; nothing is written to disk).

Usage: scripts/audio-monitor.py [--seconds 900] [--period 10] [--pcm-every 30] [--sid SID]
It waits for the game process (comm game_scarlett_m; with --sid, only one in
that session, e.g. your own quality-run.sh) and stops when it exits.
"""
import argparse
import json
import pathlib
import subprocess
import sys
import time


def game_pid(sid=None):
    for proc in pathlib.Path('/proc').iterdir():
        if proc.name.isdigit():
            try:
                if (proc / 'comm').read_text().strip() != 'game_scarlett_m':
                    continue
                # /proc/PID/stat field 6 is the session id (after the "(comm)").
                if sid is None or int((proc / 'stat').read_text().rsplit(')', 1)[1].split()[3]) == sid:
                    return proc.name
            except OSError:
                pass
    return None


def threads(pid):
    out = {}
    for t in pathlib.Path(f'/proc/{pid}/task').glob('*'):
        try:
            run, wait, switches = map(int, (t / 'schedstat').read_text().split())
            out[t.name] = ((t / 'comm').read_text().strip(), run, wait, switches)
        except (OSError, ValueError):
            pass
    return out


def pw_nodes():
    try:
        text = subprocess.run(['pw-top', '-b', '-n', '2'], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    # The second iteration has the live numbers; keep the last line per node id.
    last = {}
    for line in text.splitlines():
        cols = line.split()
        if len(cols) >= 10 and cols[0] in 'RIS' and cols[1].isdigit() and 'game_scarlett' in line:
            last[cols[1]] = ' '.join(cols)
    return list(last.values())


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--seconds', type=int, default=900)
    ap.add_argument('--period', type=int, default=10)
    ap.add_argument('--pcm-every', type=int, default=30)
    ap.add_argument('--sid', type=int, help='only a game process in this session')
    args = ap.parse_args()
    end = time.monotonic() + args.seconds
    pid = None
    while pid is None and time.monotonic() < end:
        pid = game_pid(args.sid)
        time.sleep(1)
    if pid is None:
        print('no game process', file=sys.stderr)
        return 1
    t0, last_pcm = time.monotonic(), -1e9
    before, tb = threads(pid), time.monotonic()
    while time.monotonic() < end and pathlib.Path(f'/proc/{pid}').exists():
        time.sleep(args.period)
        after, ta = threads(pid), time.monotonic()
        span = ta - tb
        rows = []
        for tid, (name, run, wait, sw) in after.items():
            if tid in before:
                b = before[tid]
                rows.append(((run - b[1]) / 1e7 / span, tid, name, (wait - b[2]) / 1e7 / span, sw - b[3]))
        rows.sort(reverse=True)
        total = sum(r[0] for r in rows)
        stamp = f'[{ta - t0:7.1f}s]'
        print(f'{stamp} game CPU {total:.0f}% over {len(rows)} threads; top: ' +
              ', '.join(f'{tid}/{name} {cpu:.0f}% (wait {w:.0f}%, {sw} sw)' for cpu, tid, name, w, sw in rows[:6]),
              flush=True)
        for node in pw_nodes():
            print(f'{stamp} pw {node}', flush=True)
        before, tb = after, ta
        if ta - last_pcm >= args.pcm_every:
            last_pcm = ta
            try:
                streams = json.loads(subprocess.check_output(['pactl', '-f', 'json', 'list', 'sink-inputs']))
            except (OSError, subprocess.CalledProcessError, ValueError):
                streams = []
            for s in streams:
                if s['properties'].get('application.process.id') == pid and not s['corked']:
                    r = subprocess.run([sys.executable, str(pathlib.Path(__file__).with_name('audio-pcm-stats.py')),
                                        str(s['index']), '--seconds', '2'], capture_output=True, text=True)
                    for line in (r.stdout + r.stderr).splitlines():
                        print(f'{stamp} pcm {line}', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
