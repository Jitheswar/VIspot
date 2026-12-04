#!/usr/bin/env python3
"""Grade a quality run (see scripts/quality-run.sh) and check visual parity.

Usage: quality-report.py NAME SECONDS            (grade target/quality/NAME)
       quality-report.py --golden-add PNG LABEL  (add a known-good screen)

Visual parity: every screenshot of the run is matched to the closest image in
the golden set (target/quality/golden/*.png, gitignored: game imagery is never
committed) by per-tile mean absolute difference (16x9 tiles at 1920x1080). A
screenshot with the same layout as a golden screen (95% of tiles agree) whose
worst tile differs beyond PARITY_MAX is a visual regression: localized damage
such as missing text or a wrong texture. Screens matching nothing are new
(reported, not failed).
"""
import glob
import os
import re
import shutil
import statistics
import sys

import numpy as np
from PIL import Image

GOLDEN = 'target/quality/golden'
# Tile metric: 1920x1080 grayscale, 16x9 tiles of 120x120, mean |difference|
# per tile. Calibrated on repeat captures of the same screen: worst tile <= 1.9
# (subtle animation); different screens: worst tile >= 19.5.
SAME_LAYOUT_P95 = 5.0   # 95% of tiles agree: this is the same screen
PARITY_MAX = 6.0        # worst tile within ~3x the measured noise


def gray(path):
    return np.asarray(Image.open(path).convert('L').resize((1920, 1080), Image.BILINEAR), dtype=np.float64)


def tile_diff(a, b):
    return np.abs(a - b).reshape(9, 120, 16, 120).mean(axis=(1, 3))


def parity(shots):
    golden = {os.path.basename(p)[:-4]: gray(p) for p in sorted(glob.glob(f'{GOLDEN}/*.png'))}
    rows, regressions, matched = [], 0, 0
    for t, p in shots:
        g = gray(p)
        best = None
        for label, ref in golden.items():
            d = tile_diff(g, ref)
            cand = (float(d.max()), float(np.percentile(d, 95)), label)
            if best is None or cand < best:
                best = cand
        if best and best[1] <= SAME_LAYOUT_P95:
            matched += 1
            ok = best[0] <= PARITY_MAX
            regressions += 0 if ok else 1
            rows.append(f'| {t} s | {best[2]} | worst tile {best[0]:.1f}, p95 {best[1]:.1f} | {"ok" if ok else "REGRESSION"} |')
        else:
            rows.append(f'| {t} s | (new screen) | ' + (f'closest {best[2]} p95 {best[1]:.1f}' if best else 'no goldens') + ' | - |')
    return rows, regressions, matched, len(golden)


def grade(name, secs):
    out = f'target/quality/{name}'
    log = f'.cache/logs/q-{name}.log'
    t = open(log, 'rb').read().decode('latin1') if os.path.exists(log) else ''
    run = open(f'{out}/run.txt').read() if os.path.exists(f'{out}/run.txt') else ''
    count = lambda p: len(re.findall(p, t))
    oom = int((open(f'{out}/nvrm_oom.txt').read().strip() if os.path.exists(f'{out}/nvrm_oom.txt') else '') or 0)
    faults, excs, killed = count(r'fault: AV'), count(r'fault: exception'), 'rc=137' in run
    gpu_hang = 'GPU hang (NVIDIA Xid)' in t
    frozen = os.path.exists(f'{out}/frozen.txt')
    stats = re.findall(r'stats draws: (.*)', t)
    last_stats = stats[-1] if stats else 'n/a'
    skips_ok = bool(stats) and not re.search(r'[1-9]\d* skip', last_stats)
    untrans, slow_pso = count(r'UNTRANSLATED|not translated'), count(r'creation running for \d+ s')
    gaps = [float(x) for x in re.findall(r'present-to-present ([0-9.]+) ms', t)]
    pres = re.findall(r'PresentX submitted (\d+) DXGI presents \(([0-9.]+)/s', t)
    stalled = re.findall(r'FIRST IN FLIGHT[^\n]* frame (\d+) RUNNING', t)
    last_frame = int(pres[-1][0]) if pres else 0
    stalled_frame = int(stalled[-1]) if stalled and int(stalled[-1]) >= last_frame else None
    stable = not (faults or excs or killed or gpu_hang or frozen)
    stability = 'FAIL' if not stable else 'UNVERIFIED' if stalled_frame is not None else 'PASS'
    stalled_note = f', unfinished GPU work at frame {stalled_frame}' if stalled_frame is not None else ''
    tex = re.findall(r'texture images=(\d+) uploads=(\d+) subresources=\d+ bytes=(\d+)', t)
    bcfail = count(r'BCPack BC\d decode failed')
    mem = []
    if os.path.exists(f'{out}/mem.csv'):
        for line in open(f'{out}/mem.csv').readlines()[1:]:
            f = line.strip().split(',')
            if len(f) >= 3 and all(x.isdigit() for x in f):
                mem.append(tuple(int(x) for x in f) + (0,) * (4 - len(f)))
    vram = max((m[1] for m in mem), default=0)
    rss = max((m[2] for m in mem), default=0)

    host = [m for m in mem if len(m) >= 10 and m[2] > 0]
    if len(host) >= 2:
        available = min(m[7] for m in host)
        swap_peak = max(m[8] for m in host)
        swap_growth = swap_peak - host[0][8]
        written_pages = host[-1][9] - host[0][9]
        swap_written = max(0, written_pages) * os.sysconf('SC_PAGE_SIZE') / (1024 * 1024)
        host_summary = (f'minimum available {available} MiB; system swap peak {swap_peak} MiB '
                        f'(+{swap_growth} MiB from first live sample); {swap_written:.0f} MiB swapped out')
    else:
        host_summary = 'insufficient host-memory samples'

    def slope(col):
        # Only while the run is live (shutdown releases memory) and only for runs
        # long enough to judge: the 2nd half must span at least 5 minutes.
        pts = [(m[0], m[col]) for m in mem if m[col] > 0 and m[0] <= secs - 15]
        pts = pts[len(pts) // 2:]
        if len(pts) < 6 or pts[-1][0] - pts[0][0] < 300:
            return None
        x = np.array([p[0] for p in pts], float)
        y = np.array([p[1] for p in pts], float)
        return float(np.polyfit(x, y, 1)[0] * 60)

    vs, rs = slope(1), slope(2)
    # Average CPU cores busy while the game ran (cumulative user+system time).
    # The last stretch where the counter keeps rising (it resets when a
    # process exits or starts).
    cpu_pts = []
    for m in mem:
        if m[3] <= 0 or m[0] > secs - 15:
            continue
        if cpu_pts and m[3] < cpu_pts[-1][1]:
            cpu_pts = []  # a previous run's process was still exiting
        cpu_pts.append((m[0], m[3]))
    cores = ((cpu_pts[-1][1] - cpu_pts[0][1]) / (cpu_pts[-1][0] - cpu_pts[0][0])
             if len(cpu_pts) >= 2 and cpu_pts[-1][0] > cpu_pts[0][0] else None)
    fmt = lambda v: 'n/a' if v is None else f'{v:+.1f} MiB/min'
    leak_judged = vs is not None and rs is not None
    leak_ok = leak_judged and vs < 5.0 and rs < 5.0

    captured_times = {int(t) for t in re.findall(r'^shot (\d+)$', run, re.MULTILINE)}
    shots = [(t, f'target/q-{name}_{t}.png') for t in sorted(captured_times)
             if os.path.isfile(f'target/q-{name}_{t}.png')]
    # A dark, nearly uniform frame can contain a loading spinner and still
    # show no scene. Allow one trailing sample for a transition or fade.
    blank_times = []
    blank_run = blank_worst = picture_count = 0
    thumbs = []
    for ts, p in shots:
        small = Image.open(p).convert('RGB').resize((320, 180))
        px = np.asarray(small.convert('L'), dtype=np.int16)
        scene = px[8:-8, 8:-8]
        background = np.median(scene)
        is_blank = background < 48 and (np.abs(scene - background) <= 4).mean() >= 0.98
        if is_blank:
            blank_times.append(ts)
            if picture_count:
                blank_run += 1
                blank_worst = max(blank_worst, blank_run)
        else:
            picture_count += 1
            blank_run = 0
        thumbs.append(small)
    if thumbs:
        cols = 4
        grid = Image.new('RGB', (cols * 320, ((len(thumbs) + cols - 1) // cols) * 180))
        for i, im in enumerate(thumbs):
            grid.paste(im, ((i % cols) * 320, (i // cols) * 180))
        grid.save(f'{out}/screens.png')
    prow, regressions, matched, ngold = parity(shots)

    v = lambda ok: 'PASS' if ok else 'FAIL'
    lines = [
        f'# Quality run `{name}` ({secs} s, scripts/inputs/auto.txt)', '',
        '| Area | Result | Verdict |', '|---|---|---|',
        f'| Stability | access violations {faults}, other exceptions {excs}, killed {killed}, '
        f'GPU hang {gpu_hang}, watchdog freeze {frozen}{stalled_note} | {stability} |',
        f'| GPU memory | NVRM out-of-memory events {oom}; VRAM peak {vram} MiB of 6144 | {v(oom == 0)} |',
        f'| RAM | game RSS peak {rss} MiB | {v(0 < rss < 12000)} |',
        f'| System memory pressure | {host_summary} | info |',
        f'| CPU | game process keeps {"n/a" if cores is None else f"{cores:.2f}"} cores busy on average (lower is better) | info |',
        f'| Leaks | growth over the 2nd half: VRAM {fmt(vs)}, RAM {fmt(rs)} (must stay < 5 MiB/min) | '
        f'{v(leak_ok) if leak_judged else "n/a (run too short)"} |',
        f'| Shaders | untranslated events {untrans}; pipeline compiles > 30 s {slow_pso} | {v(untrans == 0)} |',
        f'| Draw coverage | {last_stats[:200]} | {v(skips_ok)} |',
        f'| Textures | last {tex[-1] if tex else "n/a"} (images, uploads, bytes); BCPack failures {bcfail} | {v(bcfail == 0)} |',
        f'| Present cadence | sampled mean intervals: median {statistics.median(gaps) if gaps else 0:.2f} ms, '
        f'worst {max(gaps) if gaps else 0:.2f} ms; last rate {pres[-1][1] if pres else "n/a"}/s | info |',
        '| Gameplay smoothness | Requires frame telemetry from confirmed in-world play | UNVERIFIED |',
        f'| Picture | {picture_count}/{len(shots)} samples with visible detail; '
        f'blank/dark-uniform at {", ".join(f"{ts} s" for ts in blank_times) or "none"}; '
        f'longest blank run after first picture {blank_worst} | {v(picture_count > 0 and blank_worst < 2)} |',
        f'| Visual parity | {matched} screenshots matched {ngold} golden screens, {regressions} regressions | '
        f'{v(regressions == 0) if matched else "UNVERIFIED"} |',
        '', '## Visual parity', '', '| Shot | Closest golden screen | Tile difference | Result |', '|---|---|---|---|', *prow,
        '', f'Screens: `{out}/screens.png`; memory samples: `{out}/mem.csv`; log: `{log}`',
    ]
    open(f'{out}/report.md', 'w').write('\n'.join(lines) + '\n')
    print('\n'.join(lines))


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] == '--golden-add':
        os.makedirs(GOLDEN, exist_ok=True)
        shutil.copy(sys.argv[2], f'{GOLDEN}/{sys.argv[3]}.png')
        print(f'golden screen {sys.argv[3]} <- {sys.argv[2]}')
    elif len(sys.argv) == 3:
        grade(sys.argv[1], int(sys.argv[2]))
    else:
        sys.exit(__doc__)
