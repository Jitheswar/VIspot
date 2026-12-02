# Audio: XAPU Opus windows, PipeWire output, CPU cost

Status (2026-12-02): `xapu.dll` follows the GDKX XAPU reference for everything the
title uses; title audio reaches PipeWire as stereo float at 48 kHz. Sources: GDKX
`reference/audio/xapu/*` and `features/console/audio/overviews/xapu-overview*.md`
(gitignored `target/gdkx/`; only facts are used here). XDsp (`chad.dll`) is in
[xdsp.md](xdsp.md).

## 1. How the title drives XAPU

- One client: `XApuConnect(DecodeOpus, 256 streams, 2 queued/stream, 1,064,960 B,
  options DisableFifoOrdering)`. No DecodeConvertOpus or ConvertPCM, so pitch and
  the HSRC are never used: the title resamples and mixes on the CPU itself.
- Per stream: Activate (mono or stereo), then one Process command per 20 ms Opus
  packet, then the result is polled with `XApuDequeueResult`.
- Packet windows seen in title runs (sparse log, `first`/`requested`/`output`):
  - first packet of a stream: `firstFrameIndex 312, frameCount 960` -> 648 frames;
  - every later packet: `0, 960` -> 960 frames.
  - 312 is libopus' encoder lookahead at 48 kHz (`OPUS_GET_LOOKAHEAD`), i.e. the
    stream's pre-skip. The title supplies it; the shim must not skip on its own.

## 2. What the GDKX reference specifies, and what the shim does

| Rule (GDKX) | Shim |
| --- | --- |
| `firstFrameIndex`: first decoded frame copied out; preroll packets (index >= frames in the packet) decode but produce no output | decode the whole packet (decoder state always advances), drop `first`, clamp |
| `frameCount`: truncates the output **after** `firstFrameIndex`; `0xFFFFFFFF` = no truncation; 0..960 for an end-of-stream or loop-point packet | `min(decoded - first, frameCount)` |
| DecodeOpus output: exactly the selected window of this packet (no residual) | yes; `state`/`stateData` stay 0 (they are for the converting types) |
| Planar output: DecodeOpus puts R at `outputFrameCount`; DecodeConvertOpus/ConvertPCM at `maxFrameCountPerOutput` | yes (fixed 2026-12-02: was `n` for all types) |
| ConvertPCM `DeinterleavedInput`: R starts at `inputData + inputDataLength / 2` | yes (fixed: was read as interleaved) |
| Reset: back to the activated state (decoder and converter); the Decoder option resets only the decoder, DecodeConvertOpus only, keeping decoded frames | yes (fixed: Reset without the option did not reset the Opus decoder, so a reset-and-preroll seek or loop decoded with stale prediction state) |
| `totalExecutionTime` in microseconds | yes (fixed: was QPC ticks, 10x too large) |
| `XApuDisconnect` returns `XAPU_E_PENDING_RESULTS` while results wait | yes (fixed) |
| Completion signal: one 3 ms timer for all completed commands | the event is set at once (commands complete synchronously); earlier is allowed |

Not modelled: pitch/HSRC (unused by the title) and the HSRC's ~5-frame group delay.

## 3. Regression tests

`tests/win/xapu_opus.c` (`tests/win/run.sh` entry `xapu_opus`, or lock-free and
GPU-free with `tests/win/xapu-unit.sh`, about 10 s):

- mono packet windows (full, preroll, `first 64 / count 384`) against an
  independent libopus decode;
- a title-shaped **stereo stream**: L = rising chirp, R = falling chirp, 25 packets
  driven exactly like the title (first 312, then 960, last packet truncated). It
  demands the exact source length (23,171 frames: nothing dropped or repeated),
  sample-exact equality with the reference decode after the pre-skip, best
  cross-correlation lag 0 against the **source** signal (so the 312 pre-skip is
  right, not just self-consistent) and no L/R swap (cross-correlation < 0.1);
- Reset gives a fresh decoder; Disconnect with a pending result fails;
- planar DecodeOpus and planar ConvertPCM (input and output midpoints, stateData);
- `totalExecutionTime` summed over the stream is below the wall time (microseconds).

Every new check fails on the previous DLL (e18ff92): planar midpoint/stateData,
microseconds, Reset. Decode cost in the test: about 1-2 ms CPU per 0.48 s of
160 kbit/s stereo, i.e. ~0.3% of one core per stream.

## 4. Watching a title run

- `scripts/audio-monitor.py --sid <session>` attaches to the game of one session
  (e.g. a `setsid` wrapper around `scripts/quality-run.sh`) and prints every 10 s:
  per-thread CPU (run %, runnable wait %, switches), each game PipeWire node from
  `pw-top` (quantum, rate, format, ERR = xruns), and every 30 s two seconds of
  per-channel RMS/peak, zero-filled dropout gaps and the largest sample step
  (`scripts/audio-pcm-stats.py`; nothing is written to disk).
- `xapu.dll` logs every 10 s: packets, frames, decode CPU (% of one core), the
  number of `XApuDequeueResult` calls and how many found the queue empty (a
  busy-wait shows up as a huge empty count), and the enqueuing thread's CPU.

## 5. Title-run evidence (run au4, 2026-12-03, 900 s quality run)

The run went legal notices -> loading screens and was stopped by the known Xid 109
GPU hang at ~770 s (`CTX SWITCH TIMEOUT`; another delegate owns it). No Bink video
played (Bink workers stayed idle), so video A/V sync was not observable.

- **Windows.** All 13 sparse-logged Process commands match the title pattern
  (`312/960 -> 648` once, `0/960 -> 960` otherwise); no XAPU command errors.
  The 10 s stats windows covered 4,562 packets / 4.36 M frames (90.8 s of
  audio). In every window, `packets * 960 - output frames` is an exact multiple
  of 312 (e.g. 2,888 packets -> 2,772,168 frames = one stream start; 517 -> 491,328
  = 16 starts): every decoded frame was delivered except exactly one pre-skip per
  stream start. Nothing is dropped, repeated or truncated.
- **PipeWire.** The title's stream node (it moved 108 -> 105 at ~345 s) ran at
  F32LE, 2 ch, 48 kHz, quantum 256. `pw-top` ERR (xruns) stayed **0** in all 105
  samples on both nodes, and processing used about 1% of each quantum (W/Q, B/Q
  0.00-0.01).
- **PCM.** Digital silence on the loading screens. UI sounds on the legal screens
  are mono content with identical L/R (peaks 0.13 and 0.07). A stereo bed at
  622 s (L/R RMS 0.0069/0.0068, distinct peaks) had no zero-filled dropout gaps,
  and its largest sample step was 0.014, so there were no clicks. The prior
  delegate's run reached peaks near 0.296.
- **CPU.**
  - Opus decode took 0.002-0.37% of one core per 10 s window (peak window: 517
    packets in 37 ms).
  - The enqueuing thread used 2-6% of a core.
  - **No busy-waiting:** 0 of ~4,560 `XApuDequeueResult` calls found the queue
    empty, so the title checks the count before it dequeues.
  - Whole game: median 283% CPU during loading.
- **Remaining.**
  - Video A/V sync. Re-check on a run that plays the Bink intro (after "press
    A") or a cutscene. Look for the title's second stream node going R during
    the movie with ERR still 0.
  - In-game (in-world) audio and the XDsp reverb path (xdsp.md §6) need a run
    past the Xid 109 hang.
