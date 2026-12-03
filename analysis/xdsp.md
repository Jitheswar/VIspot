# XDsp (`chad.dll`): the audio convolution / FFT accelerator on the CPU

Status (2026-12-01; XAPU and PipeWire output: [audio.md](audio.md)): implemented in `shims/chad/chad.c`, tested by `tests/win/xdsp.c`
(`tests/win/run.sh` entry `xdsp`). It replaces the accept-and-do-nothing stub. That stub crashed the
title at the first story cutscene (story-loading.md §12.5, run hrI).

## 1. What the API is

XDsp is the hardware convolution-reverb / FFT unit of Xbox Series X|S. Sources: the GDKX reference
`xdspaudio/*` and the `xdsp-overview*` pages, the header `mf_x/xdspaudio.h` and the samples
`SimpleXDSPConv` / `SimpleXDSPFFT`. All of them are in the gitignored `target/gdkx/`; only facts are
used here.

- **Connect.** `XDspConnect[WithMaximumStreamLimit](baseBuffer, length, aggregateIrSeconds,
  [maxStreams, maxChannels], &client)` registers one 64 KiB..500 MiB buffer for every command buffer.
  Limits: 8 clients, 128 s of aggregate IR in total, 256 streams. Convolution needs
  `aggregateIrSeconds > 0`.
- **Activate.** `XDspActivate(client, &params, &status, &stream)` creates one stream with
  `XDspActivationParameters`. With `pack(1)` the struct is 28 bytes: `type`, `options`,
  `blockFrameCount`, `channelCount` and `impulseResponseLengthInFloats` (u32 each), then the
  `impulseResponse` pointer at offset 20.
  - **Types:** 1 Convolution, 2 forward FFT, 3 inverse FFT.
  - **Options:** 2 Deinterleaved, 4 Polar, 8 StereoImpulseResponse.
  - **Block sizes:** 512 or 1024 for convolution; 512, 1024 or 2048 for the FFTs.
  - It returns a pointer to the stream's `XDspStatus`. That is 16 bytes:
    `{lastSubmittedCommandSequence, lastProcessedCommandSequence, firstFailedCommandSequence,
    HRESULT result}`.
  - The caller may free the IR when Activate returns.
- **Submit.** `XDspSubmitCommand(stream, &cmd, &sequence)` takes an `XDspCommand` (32 bytes:
  `beginScale`, `endScale`, `input`, `output`, `blockBufferMultiplier`). It returns sequence 1, 2,
  ... per stream.
  - A command's output is ready once `status->lastProcessedCommandSequence` reaches its sequence.
  - A hardware fault sets `firstFailed` and `result` (`XDSP_E_DEVICE_FATAL_ERROR`).
- **Deactivate and disconnect.** `XDspDeactivate` fails with `XDSP_E_PENDING_RESULTS` while
  commands are outstanding. `XDspDisconnect` fails with `XDSP_E_NOT_ALL_HANDLES_DEACTIVATED`.

## 2. How the title uses it (REA)

- **Connect** at boot: `XDspConnectWithMaximumStreamLimit(base, 0x60000, 24 s, 128 streams,
  1 channel)`.
- **Convolution streams** (reverb).
  - The activation wrapper is `FUN_1411d4750`, reached through `FUN_1411d4720(table, clientIndex,
    &params, &status, &stream)`.
  - The caller `FUN_14003b770` activates type 1 with `blockFrameCount` 1024. The channel count is
    1 or 2. Option 2 is set for stereo, plus 8 when the IR asset is stereo. The IR length is the
    asset's byte size / 4, and the pointer is the asset data.
  - The asset is therefore in the frequency-domain layout of §3, made offline by the GDK tool.
- **Job state machine** `FUN_144e5acc0`:
  - **State 4** copies 1024 input frames into the base buffer. It submits
    `{1.0, 1.0, in, out, NULL}` and stores the returned sequence at `+0x78`.
  - **State 5** runs on the next audio tick. It requires `status->result == 0` **and**
    `status->lastProcessedCommandSequence == ` the stored sequence. If either fails, it takes its
    error path and outputs silence.
  - Otherwise it consumes 1024 output frames as 4 x 256.
  - The stub returned S_OK from Activate without writing `*status`, so `[+0x68]` stayed NULL and
    state 5 faulted on `status->result` (`AV read 0xc`, game+0x4e5ad4d). It had not written the
    stream handle either, so Submit was called with handle 0.
- **Forward FFT stream** (spectrum analysis), set up by `FUN_1443b3920`.
  - Activation: type 2, block 1024, 1 channel, no IR.
  - The consumer `FUN_1443b3cc0` has the same contract: `result == 0` and lastProcessed equal to
    the last submitted. It then copies 1024 floats per command result.

So the title needs a command to be complete by its next poll. `chad.dll` processes each command
synchronously inside Submit and publishes `lastProcessed` (after a memory barrier) before it
returns.

## 3. The convolution IR layout (measured with the GDK tool)

`TransformImpulseResponseTool.exe` (GDKX `bin/`) was run under Wine on synthetic IRs: deltas at 0,
5 and 1500, and a 12,000-sample decaying noise IR, at blocks 512 and 1024. Its output (float WAV,
interleaved re/im) matches the following model to float precision (max relative error 1.6e-7 per
block):

- **Blocks.** Per IR channel there are `ceil(L/B) + 1` data blocks plus one trailing block, each B
  complex values (2B floats). The trailing block is all zero; with a quality argument it holds the
  reduction table. Examples: L = 12,000, B = 1024 gives 14 blocks; B = 512 gives 26.
- **Block contents.** Block q is bins 0..B-1 of the unnormalized 2B-point FFT of the window
  `[h((q-1)B .. qB-1) | h(qB .. (q+1)B-1)]`, with h(<0) = 0.
  - The Nyquist bin is not stored, and DC has a zero imaginary part.
  - A unit impulse gives block 0 = (-1)^k and block 1 = 1.
- **Reduction table.** A block whose first word is `0xFFFFACE1` is a reduction table: up to 15
  `{u16 cut-off bins, u16 first block}` entries (GDKX `xdsp-overview-ir-reduction`). It is not IR
  data.

This layout is exactly what a zero-latency block convolution with a zero-padded input needs:

    X_n = FFT2B([x_n | 0]),   out_n = IFFT2B( sum_q X_(n-q) * H_q )[B .. 2B-1] / 2B

- For output sample t of block n, an input sample j of block n-q lies `qB + t - j` taps back.
  That tap is in `h_q` when `j <= t`, else in `h_(q-1)`. Window q holds exactly those two
  partitions, and the circular wrap only touches outputs 0..B-2, which are discarded.
- A unit IR gives out = in (unity gain, no latency).
- The one deviation from exact linear convolution is the missing Nyquist bin, which the data
  cannot supply. It amounts to the term `sum_q X_(n-q)[B] H_q[B] (-1)^(B+t) / 2B`, which is
  negligible for audio. `tests/win/xdsp.c` models it, so the test can demand 1e-4 relative error;
  the measured error is ~2e-7.

## 4. What `chad.dll` implements

- **Clients.** Up to 8, with the documented argument checks and the aggregate-IR limit. Each
  client has one 64-byte-aligned `XDspStatus` per stream slot (`maxStreams`). The status memory
  stays valid until `XDspDisconnect`, so a late poll never reads freed memory.
- **Activate.** Checks the type, block size and channels, and checks the IR range is committed
  memory. It copies the IR (the title may free it) and parses reduction tables into per-block
  cut-offs. Over-limit requests are accepted and logged, not refused: they would only make the
  title lose the effect. These are IR lengths outside the documented 9-blocks..16-s range, and a
  stereo stream on a 1-channel client.
- **Convolution.**
  - Mono, stereo interleaved and stereo deinterleaved; a mono IR is applied to both channels, a
    stereo IR per channel.
  - The output ramps from `beginScale` to `endScale` (`out[i] *= begin + i * (end - begin) / B`,
    per the reference).
  - `XDspSubmitCommandWithEnvelope` applies one gain per IR block (per-channel lists padded to 16
    bytes). The title does not import it.
- **FFT.**
  - Forward: `input * blockBufferMultiplier` gives B/2 bins (re, im) of the unnormalized B-point
    DFT, or (magnitude, phase) with the polar option.
  - Inverse: the reverse, scaled 1/B.
  - The output size (B floats) and the bin spacing (sample rate / B) match how the title's
    consumer and `SimpleXDSPFFT` read it.
  - The exact polar layout and the hardware's DC/Nyquist handling are not documented. The title
    uses neither.
- **Completion.** Submit never queues: `lastSubmitted`, then processing, then `lastProcessed =
  sequence`. Deactivate never sees pending work.
- **Cost.** One 2B-point FFT and IFFT per channel per command, plus B complex multiply-adds per
  IR block (fewer with reduction tables). Even the title's whole 24 s aggregate IR at 48 kHz is
  about 1.2 M complex multiply-adds per 21 ms block.
- **Diagnostics.** `VISPOT_XDSP_SUBMIT_FAIL=1` still refuses every submission.

Not covered: the hardware's command queue depth (`XDSP_E_QUEUE_FULL`) and fault injection.
Commands cannot fail on the CPU.

## 5. Validation

- `tests/win/xdsp.c` (passes, ~6 s). It builds tool-layout IRs with its own double FFT and checks
  the following against direct time-domain convolution:
  - title-shaped convolution (block 1024, mono, 8 commands) with a reduction-table trailer;
  - ramp; stereo deinterleaved with a stereo IR; interleaved with a mono IR;
  - forward FFT with a Hann multiplier, Cartesian and polar, and the inverse FFT round trip;
  - status and sequence after every Submit;
  - Disconnect with an active stream, double Deactivate, Submit after Deactivate.
- **Title runs** (story-loading.md §12.12): the boot Connect and the cutscene's two convolution
  activations (block 1024, 71 and 81 IR blocks) now succeed with valid status blocks. hrI faulted
  on exactly these. Both complete runs then hit an unrelated GPU hang (Xid 109) before the audio
  job submitted its first command, so in-title submission is still to be observed.

## 6. Handoff (2026-12-01)

- **Implemented** (`shims/chad/chad.c`, all exports the title imports, plus `XDspConnect` and
  `XDspSubmitCommandWithEnvelope`):
  - clients, and streams with a valid `XDspStatus*` and handle;
  - sequences, completed synchronously inside Submit;
  - convolution in the measured GDK IR layout (§3), including reduction tables, ramps, stereo
    and envelopes;
  - forward and inverse FFT (Cartesian and polar);
  - the documented argument and lifecycle errors.
- **Verified.**
  - `tests/win/xdsp.c` passes: about 2e-7 relative error against direct convolution with the
    dropped Nyquist bin modelled, plus the status/sequence contract after every Submit,
    FFT/IFFT and lifecycle. The parent reports that it also passes on x109-title-va.
  - `shims/build.sh` builds with -Werror.
  - The IR layout matches the GDKX TransformImpulseResponseTool output to 1.6e-7.
- **Unverified.**
  - No in-title `XDspSubmitCommand` has been seen yet, so the audio-job state 5 path is
    unexercised.
  - The polar layout and the DC/Nyquist handling of the FFT types are guesses; the title does
    not use polar.
  - That audio stays intact: the xapu, acphal and FAudio code is unchanged, but no audio was
    checked in these runs.
  - The full `tests/win/run.sh` pass was started on this branch; its result was not collected
    before the handoff.
- **Runs so far** (900 s quality runs; story-loading.md §12.12). Did the title get past the
  cutscene audio crash? **Not shown yet.**
  - Boot Connect and the cutscene's two convolution activations (block 1024, 71 and 81 IR
    blocks) now succeed with valid status blocks, where hrI faulted.
  - Then xdsp1 died on Xid 109 on `eb53b2276964d7db` at frame 6,787, followed by the title's
    watchdog at `game+0x23cf683`.
  - xdsp3 (with `VISPOT_CS_SKIP=eb53b2276964d7db`) hit another Xid 109, then the xmem stall
    monitor faulted while unwinding stacks.
  - Neither run submitted a DSP command. No AV in the audio path.
- **Next steps.**
  1. Collect or re-run `tests/win/run.sh` on this branch; the d3d12_texture_upload and
     d3d12_residency failures are pre-existing on x109-title-va.
  2. Once the eb53b2 hang is fixed, or on any run that passes frame ~6,900, confirm the log shows
     `chad: XDspSubmitCommand first command on stream` with no fault at `game+0x4e5ad4d`, and
     listen to the cutscene audio (reverb present, no silence).
  3. Fix the xmem stall-monitor unwind fault (`xmem.dll+0x72eb` -> ntdll AV read 0x1a during
     `stall:` stack dumps): it kills runs that would otherwise survive a GPU stall.
