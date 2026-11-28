# Benchmarks (owner's machine: RTX 3050 6 GB Laptop, i5 13th gen, 15 GB RAM)

Measured with `scripts/quality-run.sh NAME SECONDS 60` (Series S profile,
1080p, unattended input `scripts/inputs/auto.txt`). Reports stay in the
gitignored `target/quality/NAME/report.md`; the numbers below are copied from them.

## AMD-only instruction fast paths (`VISPOT_AMD_FAST=1`, 2026-11-29)

Hypothesis: CLZERO / MONITORX / MWAITX traps (#UD on Intel, emulated by
xmem) cause the intro lag. Fast paths in `shims/xmem/amd_fast.c`: one trap per
CLZERO loop instead of one per 64-byte line; MWAITX waits in one trap until
the monitored line changes (cap 200 us).

Micro-benchmark (`tests/win/xmem_amd.c`, Wine 11.20):

| | trap per line / per wait | fast path |
|---|---|---|
| CLZERO loop, cost per 64-byte line | 1213 ns | 2.4 ns |
| title-style wait loop, 30 ms wait | 10,144 MWAITX iterations | 148 |

Game A/B, 300 s each (`amd0` off, `amd1` on):

| | off | on |
|---|---|---|
| CLZERO traps | > 8.4 M | ~131 k loops |
| MONITORX/MWAITX traps | > 8.4 M | ~262 k |
| first intro frame window (avg over 120 presents) | 55.2 ms | 55.5 ms |
| windows slower than 40 ms | 8 of 68 | 10 of 68 |
| median frame interval | 33.33 ms | 33.34 ms |
| game CPU (cores busy, 60-280 s) | 3.15 | 3.05 |
| visual parity | 0 regressions | 1 flagged: loading star at another animation phase (not damage) |
| NVRM out-of-memory events | 0 | 6 (story-loading memory pressure, tracked separately) |

Verdict: traps drop about 40x, but frame pacing and CPU use do not measurably
change, so trap overhead is **not** the cause of the intro lag. The fast paths
stay opt-in (off by default). Next intro-lag suspects: video decode / upload
path and first-use pipeline compiles in the first windows.
