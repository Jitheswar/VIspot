# Story loading on the Series S profile (2026-11-28)

These are Series S boots with the setup script: about 30 press entries that get
through the setup and legal screens and confirm the terms. Story loading
starts at about 240 s. The notes below follow the blockers in the order they
appeared.

To reproduce:

```
VISPOT_INPUT_SCRIPT="$(cat scripts/inputs/legal-s.txt)" scripts/nav-run.sh NAME 900 300 600 900
```

The script alternates A and DDOWN through the setup screens. On the terms
screen it ticks the Privacy Policy box (DUP, DUP, A) and confirms (DDOWN,
DDOWN, A).

## 1. Host-memory imports fail silently (fixed)

vkd3d-proton's `vkd3d_import_host_memory` falls back to a fresh host-visible
allocation when importing the host pointer fails. It still reports the title
pointer as the CPU address, so the caller cannot tell that anything went
wrong.

A bad black-UI boot showed the failure only with `VKD3D_DEBUG=warn`:

```
Failed to allocate 1151307776 bytes on memory type 4, vr -1
Failed to import host memory, hr 0x8007000e
```

This was the second, overlapping 1.1 GB import (see native-pso.md, "Root
cause").

**Fix.** The pinned patch now makes the import fail with an ERR instead,
unless `VKD3D_CONFIG` explicitly asks for the fallback. `heap_for` then
retries once with only the pages the request needs.

## 2. Physical runs no longer overlap (fixed)

`VispotXMemMappedRun` imports the contiguous run of mapped pages that holds
an address. As the title maps more pages, the same base was imported again
and again with a growing size: up to 10 times per base in one boot, about
130 imports in all, each pinning the same pages again.

**Fix.**
- `VispotXMemContigRun` (xmem) reports which physical chunk backs an address,
  and the run of VA pages around it that map consecutive pages of that chunk.
- d3d12_xs imports each chunk's permanent whole-chunk view (256 MiB) once.
  Buffers and VA-only ranges are placed at their offset in the chunk.
- A range whose physical pages are not consecutive (e.g. it crosses a chunk
  boundary) still imports by VA. This happened 5–16 times per boot, versus
  about 130 run imports before.

**Check.** `VISPOT_IMPORT_VERIFY=N` copies the first N chunk placements and
VA lookups through the new heap on a private copy queue and compares them
with the CPU bytes. In the boots checked, every copy was identical (0 bytes
differ).

## 3. XAPU: Opus decoding (implemented)

The title connects one XAPU instance with these parameters:
- DecodeOpus;
- 256 streams, 2 queued commands per stream;
- 1,064,960 B of base data;
- DisableFifoOrdering.

It then sends an Activate command and Opus packets as Process commands, and
polls for results.

The previous stub wrote a fake handle into the out-parameters' `baseData`,
and every command returned E_NOTIMPL.

xapu.dll now follows the GDKX XAPU reference:
- It allocates `baseData` and the result event.
- It runs each command synchronously with libopus 1.5.2 (BSD-3, pinned and
  built by `third_party/opus/build-opus.sh`).
- Results queue FIFO, with `XAPU_E_PENDING_RESULTS` when the queue is empty.

The title's xapu.h structures are **4-byte packed**: a Process command's
`inputData` sits at +44. A naturally aligned read at +48 crashed inside
libopus.

`tests/win/xapu_opus.c` encodes a 440 Hz sine and checks the round trip
through xapu.dll.

## 4. Mesh pipeline compiles stall loading (worked around)

Story loading creates about 13,000 mesh-shader PSOs in 10 minutes.

- Most compile in 1–3 ms, served from the NVIDIA disk cache.
- A few dozen have 2.7–3.2 MB of translated mesh SPIR-V (about 160,000
  instructions, dominated by register-file load/bitcast/select) and
  0.5–2.4 MB pixel stages.
- The backend takes 37–67 s for each of those, and they are never served
  from the driver cache. A warm boot with a 10 GB cache recompiled them.
- The title's five PSO workers waited on them, so loading crawled.

**Workaround.**
- Mesh pipelines now translate and compile on a fixed worker pool (half the
  logical CPUs, `VISPOT_MESH_ASYNC_THREADS`); `VISPOT_MESH_ASYNC_BYTES=0`
  disables deferral.
- Queued jobs keep only copies of the native programs (5–11 KB) and
  translate right before their backend compile. Holding translated stages
  (0.3–3 MB each) for the ~7,000 jobs queued during story loading put about
  3 GB of translator output on the PE heap and exhausted the 15 GB host.
- The title gets its PSO object at once. Binds of a PSO that is still
  compiling skip their work. The first such bind moves its job to the queue
  front.
- A watchdog logs any creation that runs for more than 30 s. It dumps the
  translated stages to `.cache/mesh-hang/` for offline reproduction.

**Follow-ups.**
- **Smaller SPIR-V (partly done).** The translator now computes each wave64
  half's EXEC lane bit once per block, and the high half's lane index once.
  Total mesh SPIR-V is down 18% (361M to 295M words) and the largest module
  24% (950k to 723k words).
- **Persisting pipelines across boots (measured, opt-in only).**
  `VISPOT_PIPELINE_CACHE=1` switches vkd3d to application-cache mode and
  stores slow pipelines' `GetCachedBlob` data under `.cache/pipelines/vispot`.
  - The cold boot stored 958 blobs (724 MB).
  - That mode also loses the NVIDIA disk cache for every ordinary pipeline:
    mesh PSOs went from 1-3 ms to 23 ms-3.6 s each, and only about 2,000 were
    created in 15 minutes.
  - A per-PSO cache only for the giants needs a vkd3d-proton change, so it
    stays off by default.

## 5. Map of tiled placed textures (fixed)

At about 450 s, the title maps a tiled, multi-mip placed texture through
`ID3D12Resource::Map(0)` and writes a lookup table through the returned
pointer. It computes the tile and subresource offsets itself, using XG
layouts.

`res_map` only exposed linear, single-subresource placements. The texture
was therefore unmappable, and the title wrote through NULL at
`game+0x3259358`.

**Fix.** Map(0) of any placed texture now returns its base VA, as on the
console, and texture_upload.c detiles the title-memory writes.
`VISPOT_TEX_MAP_TILED=0` restores the old limit.

## 6. The title's hang watchdog

A title thread (`game+0x2215a60`) wakes once a second. If the main thread
signals no progress for 30 s, it calls the handler installed around long
waits (`game+0x1423cf620`). That handler names the thread "GPU Loc Sig" and
writes the marker `0x4d8bd421` to address 0.

With `VISPOT_PRESENT_PROBE=1` (a GPU readback every present), the wait at
`game+0x23cf6a0` for the event `DAT_14a210cf8` crossed 30 s at about 450 s
in 2 of 2 boots. Without the probe it did not. **Run long story boots
without per-present probes.**

## 7. Open: crash in world loading at about 630 s

`AV read 0x30 at game+0x6eb3f2`, on a job-system worker (`game+0x221c29c`).
The call chain is `+0x6eb1c8 ← +0x6e9b55 ← +0x6e93c6 ← +0x48b1594`: a NULL
object pointer in streamed world data.

xcl-reference §3 describes this symptom ("objects got garbage pointers, a
crash about 20 s into world loading") when DirectStorage destination page
lists are captured at EnqueueRequest instead of re-read when the request
runs. XCRDAPI still captures them at enqueue (`capture_destination_pages`).
That is the next suspect.

## Also seen

- Graphics translation gaps that leave placeholders (corpus, 1 in 9 sampled):
  VS feeding GS (25), `s_getpc_b64`, MIMG with 8 address dwords,
  `v_fmac_f16_e32`, `s_setreg_b32 hwreg`.
- Device slot 81 is `GetFrameStatisticsX`, polled once a frame and still
  unimplemented. Slot 61 (`CreateSamplerX`) is called 3 times and also
  unimplemented.

## Past story loading (2026-11-29)

Once the mesh-job queue stopped holding translated stages (commit 2ce912c),
story loading no longer exhausts host memory at ~410 s. The title then enters
the world, at about 280-370 s with `scripts/inputs/auto.txt`. Two blockers
follow:

- **GPU hang on the first title mesh draws.** Within seconds of the first
  two `DispatchMesh` calls, NVRM logs `Xid 109 CTX SWITCH TIMEOUT` and
  vkd3d-proton reports `VK_ERROR_DEVICE_LOST`. The title's 30 s GPU watchdog
  then writes NULL at `game+0x23cf683`. This is deterministic: 4 of 4 runs.
  `VISPOT_MESH_DRAW=0` (diagnostics only) still compiles mesh pipelines but
  skips the draws, and it removes the hang. **Fixed; see §8.**
- **Texture working set.** In the world the title keeps 22,000-27,000
  textures live (5.5-6.1 GB in title layout, ~4 GB distinct memory) and
  releases about 60. VRAM fills and 2-3 GB spill into pinned system memory.
  NVRM system-memory allocations then fail at 330-430 s.
  `VISPOT_MESH_GIANT_COMPILES=1` and `MALLOC_ARENA_MAX=2` do not change this.
  Fitting the texture set losslessly needs the residency work in
  production-optimization.md ("Unified console memory", technique 3), or
  backend images created at first use.

`VISPOT_ALLOC_TRACE=1` (xmem) attributes live virtual memory to call stacks.

## 8. Mesh-draw GPU hang (fixed, commit 5ba136c)

**Symptom.** Xid 109 (`CTX SWITCH TIMEOUT`) and device loss right after the
title's first `DispatchMesh` calls, in every run that reached the world.

**The program.** All early mesh draws use one PSO (shader id
`aa2a2ee0d26579bf`): a 128-lane wave64 NGG MS (128 vertices / 128
primitives) and its PS. `VISPOT_PSO_DUMP=<id>` dumps the native stages to
`.cache/pso-dump/`; `examples/stage_dump.rs` disassembles them and writes the
translated SPIR-V. Only wave 0 runs the `GS_ALLOC_REQ` blocks
(`v_cmpx_eq_u32 0, v0` + `s_cbranch_execz`); then every wave meets at one
whole-group `s_barrier` (`+0x7ac`). The only title loop iterates over a
light list (count 4 in the traced constant data, `VISPOT_MESH_TRACE=<id>`).

**Bisection** (temporary translator builds; ~80-150 s in the world counts as
clean, the runs then end in the separate VRAM exhaustion):

| barrier | dispatch-loop bound | other | result |
|---|---|---|---|
| in loop | none | | Xid 109 (4/4 + 1) |
| in loop | 4,096 (MS+PS) | | Xid 109 |
| dropped | 4,096 (MS+PS) | | clean |
| top level (phases) | none | | Xid 109 (3 runs) |
| top level | 4,096 (PS only) | | Xid 109 |
| top level | 4,096 (MS) | | clean (2 runs) |
| top level | 4,096 (MS) | debug record at the bound | clean, record never written |
| top level | 16 (MS) | debug record | records written (check) |
| in loop | none | registers zero-initialised | Xid 109 |
| top level | none | registers zero-initialised | Xid 109 |
| in loop | 2^31 (MS) | | Xid 109 |
| top level | 2^31 (MS) | | clean |

**Root cause.** Two things in the emitted mesh SPIR-V, both needed:
1. The waves reach the workgroup barrier on different iterations of the
   translator's `pc` dispatch loop: the barrier is not in uniform control
   flow, which SPIR-V requires.
2. The NVIDIA driver runs the unbounded dispatch loop of this program
   without end, although the title data ends it within ~70 iterations (the
   debug record written when a 4,096 bound is hit never appeared). A bound
   that is never reached makes it terminate.

**Fix (vispot-rdna2, mesh stage only).**
- A barrier that every path executes exactly once (its block post-dominates
  the entry and is in no loop) splits the dispatch loop into phases. Each
  invocation leaves the phase loop at the barrier, the barrier runs between
  the loops at function level, and the next loop resumes after it.
- Mesh dispatch loops also end after 2^31 iterations. A program that needs
  that many would run for seconds and trip the GPU watchdog first, so no
  result changes and no draw is skipped.
- Tests: `tests/gpu_mesh.rs` `divergent_barrier_runs_in_uniform_control_flow`
  (synthetic llvm-mc NGG snippet) and, on a GPU,
  `divergent_barrier_program_renders_exact_quads`.

**Also fixed.** Hybrid descriptor-table fetches added the 64-bit table
window and offset with a `u32` result type (invalid SPIR-V in every hybrid
graphics module; NVIDIA tolerated it). Unit test
`spirv::tests::hybrid_table_fetch_address_is_64_bit`.

**Validation.** Final build: 83 s after the first mesh draws without Xid
(run `mhfinal`); the title still showed its loading spinner and the run
ended in the separate VRAM exhaustion (`vkAllocateMemory` fault), so the
in-world picture and frame rate are not verified yet.

**Open.**
- Why the driver needs the bound is not understood; no other title mesh
  program has been checked in-world yet.
- Splitting compute programs the same way changed the GPU result of one
  FidelityFX shader (pass5, #7 in `tests/gpu.rs`: its stores after the
  barrier did not land). That holds with the barrier kept inside the second
  loop, after `spirv-opt -O`, and with zero-initialised registers, while the
  per-block code is identical. Compute keeps the single loop (59/59 on the
  GPU).

## 9. The spinner-only loading screen is the title's own frame (2026-11-29)

**Question.** During story loading the screen is a flat #20202c background
with a small spinner in the bottom-right corner, for minutes. Is loading art
missing (zero or stale textures, failed draws), or is that the real screen?

**Verdict: it is the title's frame; nothing is dropped or blanked by us.**
Evidence (Series S, `scripts/inputs/auto.txt`, run `pd4` built from committed
HEAD 210af09 via `VISPOT_DLL_DIR`, so no uncommitted work was involved):

- `VISPOT_PLANE_DUMP=20` (both PresentX planes every 20 s). From the end of the
  legal screens (~170 s) on, plane 0 (game, 1920x1080) is 0 % non-zero and
  plane 1 (interface, 3840x2160) is 100 % opaque #20202c plus the spinner
  (3-5 colours). Earlier screens (boot art at 60 s, legal screens) are in
  plane 1 with thousands of colours, so the plane path itself works.
- `VISPOT_DRAW_FP=5700` (~205 s, inside the spinner window): the title records
  exactly **three draws per frame** into plane 1, identical in all three traced
  frames:
  1. a full-screen triangle (PSO id `40a1c2b28b4bd1e8`, also the first draw of
     every menu frame);
  2. the fill: 30 indices, untextured, vertex colour `ff2c2020` (RGBA
     0x20,0x20,0x2c,0xff = the background);
  3. the spinner: 30 indices sampling one 32x32 BC3 texture (4 mips), colour
     `ffe6e6ff`.
  No other render target is drawn, and no draw references a large texture.
- Work counters (`stats draws`, every 600 presents) from present 4800 to 6000:
  slot-86 draws +1,800 = 3 per frame, slot-57 +0, **0 skipped** draws and
  dispatches. Draws that our layer skipped would not appear in the
  fingerprints, but they would appear here.

So no art draw is ever issued that could sample a zero texture (the earlier
hypothesis "an art quad sampling zeros is invisible under premultiplied
blend" is ruled out), and no draw is skipped. The boot "loading art" at
~60-70 s (eagle, coins) is a different screen and renders. Run g6 (VRAM
fixes, 8313caf) left this screen for the "Vice City, two years ago" cutscene
card by 360 s, so the remaining problem here is the loading time, not the
picture. Whether the console shows art on this screen we cannot check; if it
does, the title decides that itself before recording (it never asks for it
here). The quarantined golden `target/quality/golden-suspect/s_loading_spinner.png`
therefore matches what the title draws.

Ruled out on the way: per-unit residency (q-amd0, built before bf4d078/
fa075ef, already shows only the spinner at 180 s), BCPack (the GDKX decoder
loads and decodes in these runs).

Tools: `VISPOT_PLANE_DUMP=<seconds>` (present.c) writes downscaled PPM/PGM
files of both planes to `.cache/plane-dump/` and logs non-zero fractions; it
reads back without waiting, at most once per interval. `VISPOT_DRAW_FP=<present>`
needs a present number inside the window (loading starts between presents
~4,500 and ~4,950 with auto.txt).

## 9. Xid 109 after the story card (2026-11-29, open)

**Symptom.** Runs g4, g6, n1 (mesh draws off) and h1-h14 lose the device
3-6 min into story loading: the picture freezes (the green frame is the
post-device-loss present), NVRM logs `Xid 109 CTX SWITCH TIMEOUT` on the
graphics channel, the title's 30 s watchdog follows.

**Mechanism (proven offline).** On this RTX 3050 / driver 615.78 a shader
load from an *unmapped device address* does not give an MMU-fault Xid 31:
the context stalls and NVRM reports exactly `Xid 109 CTX SWITCH TIMEOUT`,
device lost after ~8 s (one-dispatch probe reading `0x21000`). A shader that
never ends looks the same. So Xid 109 here means "GPU work that never
completes", either kind.

**Finding the work.** `VISPOT_GPU_CRUMBS=1` (0a0cd44) brackets each translated
dispatch/draw with MARKER_IN/OUT writes and logs work started and not
finished. vkd3d-proton breadcrumbs (trace build, `VKD3D_CONFIG=breadcrumbs`)
agree: one pending direct-queue list, no other queue busy.

| Runs | First work in flight | Note |
|---|---|---|
| h1, h3 | slot-86 VS/PS draw `36478b7daa2b89c1` (144 idx x 17 inst) | PS has two waterfall loops |
| h2 | compute `4690a632f47c5160` (44 groups) | loop-free ISA |
| h6, h7, h8 | compute `aa20b54d7712cd51`, mesh `aa2a2ee0d26579bf`, compute `8e2a7a0fbf1bae99` | differing builds/timing |
| h5, h11 | compute `57a131cef0ee524b` (15x270), first dispatch of a new PSO | same predecessor sequence: deterministic |

**Rejected (in-game, each still hung; reverted):** wave-uniform scalar
loads (`OpGroupNonUniformBroadcastFirst`), a 2^30 bound on every dispatch
loop, `MaximallyReconvergesKHR` on every module. Helper invocations do take
part in ballots/shuffles on this GPU (probe), so waterfall loops are sound.

**Fixed: raw CPU addresses reaching the GPU.** `mem_translate_va` (root
CBV/SRV/UAV, views) only looked up existing ranges; a title VA in committed
memory no earlier call had imported went to the backend as the CPU address
itself (unmapped on the GPU). The untranslated-VA log showed 185 such root
UAVs from `XboxBvhBuilder.dll` per run and the root CBV of `57a131...`. It
now imports the surrounding title memory on a miss, as IA views already did,
and logs (with call stack) when the import fails.

**Still open: `57a131cef0ee524b`.** Wave32 compute, 16.8 KB ISA. Block 2 is a
grid-stride clear loop (`v0 += s9`, `v_cmpx_le_u32 0x1400, v0`,
`s_andn2_wrexec_b32`, `s_cbranch_scc1`); SCC is lowered correctly. The
stride `s9 = align32(cb[0x50]) * cb[0x54]` comes from its root CBV (expected
480 x 270: the program compares against 0x1df/0x10d). That CB lives at
`0x4975xxxx` in a 194 MB `XMemVirtualAlloc` graphics region (attrs 0x183) that
no placed resource covers, and it reads **all zero at record time and for
2 s after** (`VISPOT_CB_PEEK=<id>`), every frame. Zero stride = endless loop =
Xid 109. Next: find who should write that CB (a skipped slot-67 placeholder
compute, a copy/DMA/DirectStorage write landing in a backend-only copy, or an
alias of the same physical pages written through another VA; `VISPOT_WATCH`
on the CB address and the physical-alias tables are the tools).

**Black cutscene (owner observation).** Separate from the hang: presents keep
running for minutes before it, and world passes are not drawn: thousands of
indirect draws skipped with untranslated (still compiling) mesh PSOs and
slot-67 compute placeholders (`s_bfm_b64` 704 binds, `s_getpc_b64` 126,
non-immediate samplers 461, non-2D image ops 92 in h3).

## 10. Who writes 57a131's constants (2026-11-30, static analysis)

**Answer: FidelityFX writes them, correctly, into its own upload buffer.
Our root-CBV translation then sends the GPU to the wrong memory.** The
address the dispatch receives is a vkd3d-proton GPU VA. Numerically it falls
inside committed title memory, so `mem_translate_va` treats it as a title VA
and redirects the CBV to title pages that nobody writes.

Evidence (REA/Ghidra on `amd_fidelityfx_upscaler_xbox.dll`, the title exe, and
logs h10-h14; the game was not run):

- **The program is FSR.** The 16,832-byte ISA of `57a131cef0ee524b`
  (`.cache/pso-dump/57a131cef0ee524b-cs-code.bin`) is byte-identical to the
  blob at file offset `0xa67f8` of `amd_fidelityfx_upscaler_xbox.dll`
  (internal name `..._fsr4_full_720p1080p_input_sanitize_scarlett_opt2.dll`).
  Its predecessor in the hung list, `f85cd3a737249606` (47x1x1), is at
  `0x9be54`. PSOs #897-#903 (`0db36416...` 15x540, `e67577dd...` 15x270,
  `f85cd3a7...`, `57a131...`) are created lazily on the first `ffxDispatch`
  (stall stacks: upscaler `+0x56df` ← `+0xe93e` ← `+0xf52d` ← exe
  `0x1428f03e0`). The DLL is loaded at `0x6ffff8450000` here, so the
  `ID3D12PipelineStateX[6]/[11]` callers `0x6ffff845583f/870` are `+0x583f/+0x5870`.
- **The title side.** Exe `0x1428ef1d0` (the "FSRCreateMasks" setup) calls
  `ffxCreateContext` (import thunk `0x145f3ff90`, call `0x1428ef2cc`) with an
  upscale desc (type `0x10000`) and a DX12 backend desc (type `0x1000002`,
  device `[0x148759d00]`). It does not chain a type `0x1000003` desc, the only
  place that sets the DLL's external constant-allocator callback (stored at
  `0x1800beb38` by `0x18000cdae`). `ffxDispatch` is called from exe
  `0x1428f03db` in `0x1428ef700`. The title writes no FSR constants itself.
- **Who writes the constants.** The upscaler's compute-job recorder
  `0x1800059a0` (part `0x180006635`) sets each root CBV
  (`SetComputeRootConstantBufferView`, list `+0x148`; it uses the inline
  fast path only when the list's write pointer `[+0x18]` < end `[+0x30]`). The
  address comes from the external callback when one is set, else from
  `0x180001d10`. That function creates `FFX_DX12_DynamicRingBuffer` once:
  device slot 27 `CreateCommittedResource`, heap type 2 (UPLOAD), buffer of
  `frames x 0xc8000` bytes, state `0x8c3`. It `Map`s it (resource `+0x40`).
  Per CB it **memcpys the constants into the mapped pointer** at a 256-byte
  aligned ring offset and returns `GetGPUVirtualAddress()` (`+0x58`) plus that
  offset. So the CPU writes the constants at record time, through `Map`.
- **What our shim does with it.** Slot 27 (`dev_create_committed_resource`,
  memory.c) creates a plain vkd3d-proton upload buffer. Its `Map` pointer and
  `GetGPUVirtualAddress` are vkd3d's own (the shared-vtable hooks
  `res_map`/`res_gpu_va` pass buffers through). `rs_cbv` (vkexec.c) and the
  `ROOT_VA` wrappers then call `mem_translate_va`. That function first looks
  the value up in the title range map, then (since 8b7de9d) imports the title
  memory around any value that `VirtualQuery` reports as committed. NVIDIA
  device addresses here lie in the same low numeric range as title memory
  (e.g. backend VA `0xc250000` for an args buffer in h14, imports at
  `0x1329xxxxx`). The title's committed XMem regions cover `0x00cf0000`-`0x65af0000` (heaps 0, 4, 5)
  and `0x7fff0000`-`0xcfcf0000`. So the FSR ring's device address lands in
  title memory: `0x49750800` in heap 4 (`0x496f0000`, 194 MiB, attrs `0x183`)
  in h14, `0x484d0800` in heap 0 in h13. The low bits match (`...0800`, then
  `...2d00` the next frame) while the region differs. That fits a backend
  address that happens to fall in whatever title region sits there, not a
  title allocation. h14 logs the miss import (`imported title memory
  0x496f0000+0x110000 ... for va 0x49750000`) right before the CB peek, and
  the GPU then reads those never-written title pages: zero stride, endless
  loop, Xid 109. Before 8b7de9d the value could still be captured by an
  earlier title import covering the same numbers, which explains why h5 and
  h11 hung on the same dispatch.
- **Ruled out:** (b) GPU producers: the predecessors `0db36416`, `e67577dd`
  and `f85cd3a7` are all translated (cache hit, no placeholder), and FSR CBs
  are never GPU-written. (c) DirectStorage/page remaps: the ring is a
  committed upload buffer, not pool pages. (d) ExecuteIndirect: the dispatch
  is direct (15x270x1). The recorder takes the list `+0x1e8` path only for
  jobs with a command signature.

**Fix this implies.** Root CBV/SRV/UAV values and views can be *either* title
VAs *or* backend VAs, from any title or middleware resource made through
slots 27/127/CreateCommittedResourceX. Telling them apart by
`VirtualQuery(va)` is unsound. Two options:

1. Record the backend VA range `[GetGPUVirtualAddress, +Width)` of every
   committed (and reserved) buffer at creation (`mem_ledger_committed`). Make
   `translate_buffer_range`/`mem_translate_va` pass those through unchanged
   *before* any title lookup or import.
2. Better and closer to Xbox (GPU VA == CPU VA): back committed UPLOAD/READBACK
   buffers with title-style host memory and return that VA from both `Map`
   and `GetGPUVirtualAddress`, so FFX's VA is a genuine title VA.

Option 1 is the minimal change. Either fixes all four FSR passes (they all
read this ring; only `57a131` hangs on zeros). The same collision can hit any
backend-VA consumer, for example the `FFX_XBox_ComputeScratch` committed
buffer handed to list `+0x468`. Verification: `VISPOT_CB_PEEK=57a131cef0ee524b`
should log non-zero `cb[0x50]`/`cb[0x54]` (about 480/270, 32-aligned
derivation) at the *backend* address. The peek must read the vkd3d mapping,
not `cbv_title`.

### 9.1 Untranslated compute ops landed; 57a131 still reads zeros (2026-11-30)

**Hypothesis tested.** The zero root CBV of `57a131cef0ee524b` (grid-stride step) is written on
the GPU by a slot-67 compute pass that was bound as a placeholder. The ops that blocked most title
compute were implemented (rdna2-translator.md §11): `s_bfm_b64`, `s_getpc_b64` code tables and
long branches, `s_bitreplicate`, `v_permlane16`, SDWA f16, GLOBAL memory, `v_movrel*`,
`ds_append`, and others. The translator panic (`ds_append` without an address operand) and the
"unknown VOP2 opcode" decode failures (inline data after the last reachable instruction) are fixed.

**Runs** x109a / x109b (600 s, `auto.txt`, private DLLs = HEAD shims + new translator;
`VISPOT_CB_PEEK=57a131cef0ee524b`), against h14 (HEAD):

| | h14 | x109a | x109b (+ CopyTextureRegionX) |
|---|---|---|---|
| Compute PSOs translated / not translated | 923 / 1,805 | 1,146 / 1,582 | 1,146 / 1,582 |
| Translator panics / decode failures | 16 / 21 | 0 / 0 | 0 / 0 |
| Slot-67 placeholder bind log lines | 425 | 349 | 333 |
| 57a131 root CBV (+0x40.., 0-2 s after record) | zeros | zeros | zeros |
| Xid 109 (CTX SWITCH TIMEOUT) | yes | 8.5 min in | yes (~8 min in) |
| Cutscene picture | n/a | no (spinner, then black) | no (spinner, then black) |

Every remaining slot-67 placeholder is a non-immediate sampler, a non-2D compute image op
(`image_load_mip`, `image_sample_c_lz`, 3D), BVH intersection, an image atomic, or "too many binding
records": none of the newly implemented ops. So either the constant writer is one of those, or it is
not a slot-67 compute pass at all.

**Ruled out.** List slot 85 is `CopyTextureRegionX` (official GDKX order; it was traced as
unimplemented and dropped). It now forwards to the desktop copy. The title uses it for
texture-to-texture subresource copies on its boot thread, not for the 57a131 constants, so the
CB stays zero.

**Next leads.**
- Compute lists call slot 80 `DispatchX(x, y, z, flags)` and slot 148
  `AllocateFromCommandAllocatorX(size, align, out)`. Both are still unimplemented, so those
  dispatches are dropped. Their caller is the module at `0x6FFFF93xxxxx` whose PSOs are the
  untranslated DXIL placeholders (BVH-builder style). That makes them unlikely to be the 57a131
  writer, but they are work silently lost.
- `VISPOT_GPU_CRUMBS=1` plus a watch on the CB's physical pages (aliases through another VA) remains
  the way to find who should write `cb[0x50]`/`cb[0x54]`.

## 11. CPU crashes during story loading, 2026-11-30 (static analysis)

Sources: fault logger lines in `.cache/logs/q-all6.log` (crashes 1 and 3) and `q-pt1.log`
(crash 2); REA/Ghidra decompilation and small `scripts/dis.sh` windows. The game was not run. In
these runs `VISPOT_TEX_RECLAIM` was 0, so title-memory reclaim is **ruled out**.

### Crash 1: `AV write 0 at 0x140FF957D` (main thread 0150)

- **`0x144db7900`** is a jump to `0x145121550`, the title's per-frame lock of a multi-buffered
  constant buffer.
  - It picks the current copy from the set at `rcx`: index = frame counter mod 2 (or 3).
  - It stores that buffer object at `out+0x30`.
  - It tail-calls the lock body `0x145121690`, which writes the CPU pointer into `out[0]`.
  - The out struct is the zeroed local at `[rsp+0x30]`.
- **The lock body (`0x145121690`) has three paths:**
  1. Buffer class `0x980`: `ID3D12Resource::Map` through vtable +0x40.
  2. Any other class with a resource at `obj+0x20`: `Map`, plus an offset.
  3. No resource: `out = obj+0x38` (GPU-view VA of the data, translated through the CPU/GPU alias
     pair `DAT_149e1dac0`/`dad0`), and it **returns true unconditionally**.
- **`0x148fc7140` is a 44-byte (0x2c) constant buffer with 2 copies.**
  - It is created at `0x145b34940`, called once from init `0x140cc89c0`:
    `0x141d20d40` → `0x1415e6800` → `0x1424959d0`, which creates one buffer per copy.
  - Each copy is built by `0x140ad0ad0`, with flags 8 and class `0x1689 & 0x1f80 = 0x1680`.
  - Its data comes from the title GPU allocator `0x142474690` (kind 1, heap 2 / garlic, 0x2c
    bytes, 16-aligned), inside `0x14006dc20`.
  - Its gate `0x1455ac2b0` returns false (usage `+0xe = 8`, no tracking id at `+0x12`; flag 8
    also fails `0x144ec5500`). Therefore **no D3D12 resource is created** (`obj+0x20 = 0`) and the
    lock takes path 3.
  - The buffer *object* (0x60 B, vtable `0x1461e0360`, embedded view at +0x40) comes from the
    title's general allocator (`0x144d9c140` → `0x140003a10`, the TLS allocator +0x13a8 /
    `DAT_14aad45b0`).
- **Which copy is broken:** the caller reads size fields from copy 0 (`[0x148fc7140]`) without
  faulting. The out pointer can only be 0 if the selected copy's `+0x38` is 0, and `+0x38` is set
  only after a successful allocation (a failed one aborts creation). So the copy object read as
  zeros: class 0, `+0x20` 0, `+0x38` 0.
- **Our D3D12 code is not involved.** `res_map` and vkd3d `Map` are never called for this buffer,
  and neither is CreatePlacedResourceX.
- **Confidence:**
  - High: the lock semantics and that no resource exists.
  - Medium: "object memory zeroed", which is inferred and not observed.

### Crash 3: `AV read 0x18 at 0x14261EF4B` (job worker 00ec, same moment as crash 1)

- In `0x14261ee60` (reached from `0x140c70407`), the buffer is the global `[0x149188b10]`. The
  code reads `buf+8` (element count) and `buf+0x28`, then `[buf+0x28]+0x18`, to build a descriptor
  index.
- In the fault, `rax = 0` and `rcx = 0`: the count is 0 and the view pointer is NULL.
- Buffers created with flag 8 have `+0x28 = obj+0x40`, a self-pointer that is never NULL. This code
  relies on that.
- So this is a **second zeroed buffer object**, read in the same milliseconds as crash 1, on
  another thread. That points to one event that zeroed a block holding several long-lived title
  heap objects, not to a bad value returned by one call.
- `0x144E6CFA5` (fault address not in the logs) is `mov esi,[rcx+0x18]` at the start of
  `0x144e6cf90`. That function is the same copy-index helper as `0x145121550` and is also used on
  `0x148fc7140` (`0x1450ccf10`, `0x145378dc5`), so it is the same family: a bad or zeroed
  buffer-set pointer.

### Crash 2: `AV read 0x81fc73518 at 0x144DBD74D` (main thread 0150)

- **Where the address comes from.** The faulting instruction is `r12 = [r13 + rdi*8]` with
  `r13 = 0x1fc73520`, a valid per-resource tracking table. That table is selected by the
  resource's `+0x12` id from the table array `0x14a943ac0`. The resource is `r8 = 0x1fb71060`.
  `rdi = 0xffffffff`, and `0x1fc73520 + 0xffffffff*8 = 0x81fc73518`.
- **`rdi` is `ctx+0x12300`, the graphics context's slot index:**
  - Constructor `0x145836440` sets it from the 5-slot free mask `0x1475ddb7c` (initialized to
    `0x1f` at `0x142470ce4`; slots are returned at `0x142483ab0`).
  - It sets **-1 when constructed with the "no slot" flag** (or when no slot is free).
  - The device init creates its main context with that flag (`0x14247b244`: `dl = 1`) and
    publishes it as `DAT_1475defe8` (`0x14247b4bc`).
  - The pending-resource flush `0x142474f80` → `0x144e3b090` → … → `0x144dbf3c0` → `0x144dbd700`
    runs on exactly that context. The `0x144dbd700` call is gated by the per-pass context flag
    `ctx+0x1220c == 1`, which many render passes toggle (e.g. `0x1401028e0`, `0x1415cd8c9`).
- **It is not a shim value.** The wild pointer is the title's own "no slot" sentinel used as an
  index. The resource and its table are in the onion heap `0x00CF0000..0x496F0000`
  (XMemVirtualAlloc 0x48a00000, prot 0x22004). That heap is plain VirtualAlloc with write-watch,
  not xmem physical pages.
- **Likely cause:** a title-internal invariant broke. Either the flush ran while the main context
  had the per-pass flag set, or the flag or list node was corrupted by the same event as crashes
  1 and 3. Confidence is high for what the value is, and low for why the path was taken.

### Which VIspot code could zero title heap objects

These are ranked candidates. All of them reuse a physical page while a stale reference to it is
still live.

1. **xmem `phys_free_pages` / `alloc_page`.**
   - `XMemFreePhysicalPages` marks pages free without checking whether they are still mapped (or
     still targeted by a pending DirectStorage write or a GPU placement).
   - `alloc_page` zero-fills a reused ("dirty") page through the chunk view when it hands it out
     again. Every VA still mapping that page then reads zeros: exactly the crash 1/3 picture, with
     several objects zeroed at once.
   - GDKX `XMemFreePhysicalPages` allows freeing fewer pages than requested (FALSE plus the actual
     count), and its examples unmap before freeing. The console should therefore never hand out,
     or zero, a page that is still mapped.
   - Confidence: medium-low (no runtime proof yet).
2. **XCRDAPI `capture_destination_pages`** (still open, §7). It captures destination page frames
   at EnqueueRequest and writes through `phys_access_pages` by PFN when the request runs. If the
   title has remapped or freed those frames by then, the file bytes land in pages now owned by
   other objects. xcl-reference §3 reports this symptom; the console reads the page list at
   execution. Zero-heavy asset data would look like zeros. Confidence: medium-low.
3. **d3d12_xs chunk-heap placed buffers** (CreatePlacedResourceX buffer path, `chunk_heap_for`).
   These are placed at a physical-chunk offset fixed at creation. After a remap through
   `XMemMapPhysicalPagesScatter`, a GPU write through such a buffer hits whatever page now owns
   that chunk offset. Confidence: low.

**Ruled out:** `ID3D12Resource::Map` (`res_map`, vkd3d) for crash 1, title-memory reclaim (off),
and XMem allocation failures reported as success (xmem returns NULL or FALSE on a short
allocation; the title aborts buffer creation on a 0 allocation).

### Next checks (instrumentation, no title patching)

- **Fault logger, for crash 1:** dump `[0x148fc7140..+0x18]`, `[0x149188b10]` and the first 0x60
  bytes of each object. For every register or object VA, print xmem's view of it: region or
  VirtualAlloc class (`VispotXMemClassOf`) and, for physical regions, PFN and chunk. This shows
  whether the objects sit on physical pages.
  - Also: the logger prints `rax in game_scarlett_master.exe+0xfffffffec0000000` for 0; it
    should print nothing.
- **xmem:** with `VISPOT_XMEM_ALIAS_LOG=1`, log in `phys_free_pages` every page still mapped
  (`mapped_at`), with caller and VA. Log in `alloc_page` when a zeroed page is still mapped.
- **xcrdapi:** at execution, re-read the request's page list and log any frame that differs from
  the captured one, or that is no longer allocated (`page_valid`).

### 11.2 Candidate 3 (stale placements): fixed, but not the crash (2026-12-01, one game run)

**The bug was real.** d3d12_xs placed title buffers, and VA-only lookups ("implicit" ranges), at
physical-chunk offsets or VA imports fixed at creation. The range map kept translating the VA
there after the title mapped other pages at it (implicit ranges were never dropped, and ranges of
released placed buffers outlived them). On the console the GPU follows the page tables.
`tests/win/d3d12_stale_placement --detect-only` reproduces the consequence: a GPU copy into a
placed buffer after a remap wrote 8,160 bytes into the old pages, which the test had mapped
elsewhere as "other title data".

**Fix (memory.c "Stale placements", xmem `VispotXMemPagesOf` / `MapGeneration` / `GpuRef` /
`PageState`).**

- Placed and implicit ranges, and VA-import heaps over physical memory, record their pages.
- The xmem map-change log is drained before every lookup, placement and submission.
- A range whose pages changed is logged and dropped, so the next lookup places over the current
  pages.
- Resource-relative uses of a title placed buffer get a buffer re-placed over the current pages
  (`mem_buffer_backing`). These uses are copies, ExecuteIndirect arguments/counts, desktop buffer
  SRV/UAV, ClearUAV and SRV-X.
- `VISPOT_STALE_PLACEMENTS=0` detects without fixing.
- xmem logs any page freed or handed out again while live GPU placements address it.
- Also fixed on the way:
  - The placed-buffer start-shift table was capped at 4,096 entries and never pruned. Later
    shifted placements silently got delta 0, and a recycled resource pointer could inherit a
    stale delta. It is now a hash table pruned on release.
  - Desktop buffer views and ExecuteIndirect ignored the shift.
- Views created before a remap still keep the old placement. The log counts lookups through each
  stale range; there were 889 in total in this run.

**Run `stale1`** (`VISPOT_GPU_CRUMBS=1 scripts/quality-run.sh stale1 720 120`, commit e43fa1e):

- **128 stale ranges were detected, all implicit VA lookups.**
  - Size: 53 MiB in total.
  - VAs: `0x7f84..0x7f86'xxxx'xxxx`.
  - Every one was found because the title *unmapped* the VA (page → none).
  - In every case the old page was still allocated and mapped at exactly one other VA.
  - Before the fix, GPU writes through them would have landed in those live pages.
- None were placed buffers. Re-placements: 0. VA-import heaps remapped: 0.
- xmem never logged a page freed or reused while a GPU placement addressed it.
- **The title still crashed before 360 s** (AV in `d3d12core.dll+0xc613d`).
  - The caller is title code `game+0x50a62d8`: `call [vtbl+0x1a0]`. That is Xbox list slot 52,
    desktop slot 48, `ClearRenderTargetView`.
  - The RTV handle was garbage: `0x420c000142146c80`.
  - It was read from `[[ctx+0x12640+i*8]+0x20]`. That is the per-context state-tracking family of
    crash 2 (table `0x14a943ac0`, §11.1), so title CPU data is still corrupted.

**Conclusion.** Stale placements existed and are now handled to console semantics. They are not
the corruption source in this run: no stale range addressed a page that had been freed or
reused, and the crash recurred at the usual time. Remaining candidates are 1 (page free and
reuse, which xmem already defers while a page is mapped) and 2 (XCRDAPI destination pages
captured at enqueue), or a title-side invariant (§11.1).

## 12. Xid 109 at the first story cutscene: typed buffer accesses (2026-12-01)

**Question.** Runs all14/all15 hang (Xid 109) around frame 6,900, the first story cutscene, with
compute `4e7588021fe867a8` first in flight; with it and `890dc29bf48c94b9` skipped, run skip2 hung
later (frame 11,165) on a slot-57 draw. Which work runs past the ~4.3 s context-switch limit, and why?

### 12.1 What the crumbs really said

- **The victim changes every run.** Of 30 logged hangs (`.cache/logs/q-*.log`), the first work in
  flight was 4e7588 (13), 57a131 (4), 890dc / 71a0ed (in flight next to 4e7588), ac4edc, 55ab,
  4690a, fdbf, 8e2a7, 5b6901, a312e5, a slot-86 draw, three slot-57 draws.
- **`MARKER_IN` only means "the command processor got there".** It is written at top of pipe,
  ahead of earlier work still running, so "first in flight" did not prove the work itself ran.
  The crumbs now also write a bottom-of-pipe marker *before* the work: `RUNNING (all earlier work
  done)` vs `waiting on earlier work (not this one)`.
- **Slot-57 draws were mislabelled.** The crumb id of a slot-57 draw was the last *slot-86* PSO
  the list had bound (`3491840a5a9211f1` in skip2 is a slot-86 id). Slot-57 draws now carry
  `ngfx_stable_id` (FNV-1a of the VS and PS digests). `VISPOT_PSO_DUMP=<that id>` writes the
  native stages, and the creation log prints the id.

| Run | Settings | Result |
|---|---|---|
| hrA | skip 890dc only; `VISPOT_CS_PROBE=4e7588` | Xid at frame 6,838 on **a312e5524d7812cf** (84 groups). 4e7588 ran once, root-0 table slots empty (zero V#s), no hang. |
| hrB | no skips, `RUNNING` marker, `VISPOT_GPU_CRUMBS_SLOW_MS=250` | Xid at frame 6,864. Before it, **ac4edcf842cc35be (1 group of 1024 threads) took 0.9-1.3 s in every frame** from 6,858 on. `d6de50ff` took 0.43 s. **6b8188d57882c882 (8x8x6) took 4.4 s**, then the hang. 6b8188 and 4e7588 were both `RUNNING`, on different queues. |

| hrC, hrE, hrF | 12.3 (ABI 7); hrC with cold caches | CPU-side crashes (§11 family) before the cutscene |
| hrD | 12.3 | No work > 250 ms. Xid at frame 6,854 on **4e7588 alone**, `RUNNING` |
| hrH | 12.3 + loop diagnostics | Loop record: 4e7588 block 3, `s26` = 705.0f (12.4) |
| hrI | + 12.4 (SRV-X exact bases) | 4e7588 data sane. **Past the cutscene start, no Xid.** CPU crash in the audio DSP path (12.5) |
| hrJ | + `VISPOT_XDSP_SUBMIT_FAIL=1` | Xid at 6,908: ea2641 block 74, `s6` = root VA as a count (12.5) |
| hrL, hrM | + 12.5 (compute root constants) | Xid at 6,831 / 6,921 on **eb53b2276964d7db**, no loop record: a stall, not a loop (12.6) |

So the cutscene start makes several translated programs run their loops to the 2^22-trip bound.
That happens only when the loop counts are garbage. A workgroup whose iterations contain memory
or texture accesses still needs seconds to reach that bound. The bound is a safety net, not the
cause.

### 12.2 Root cause: `buffer_*_format_*` and sub-dword MUBUF were dword accesses

- **The ISA.** ac4edc is a graph walk over 16-bit data:
  - Typed loads: `buffer_load_format_x/xyzw ... idxen` from table V#s.
  - An outer loop to `s18` (a 16-bit count from `buffer_load_format_xyzw`).
  - An inner loop per lane to a 16-bit count (`v_cmpx_eq_i32_sdwa s11, v5 ... WORD_0`).
  - Both counts come from typed buffer elements.
- **What GFX10 does.**
  - `buffer_load_format_*` converts the element per the V#'s `FORMAT` (word 3, bits 12..18) and
    applies `DST_SEL`.
  - The element address is `base + index * stride + offset`, at any byte alignment.
- **What we did:**
  - **Translator (`spirv.rs` and `interp.rs`).** Every non-`tbuffer` MUBUF data op was a run of
    raw dword loads or stores: FORMAT and DST_SEL were ignored. `buffer_load_ubyte/ushort/
    sbyte/sshort/*_d16*` loaded a whole dword. `buffer_store_byte/short` stored a whole dword,
    clobbering 2-3 neighbouring bytes. 16-bit elements gave 2-byte-aligned 32-bit loads.
  - **Host (`vkexec.c` `encode_buffer`).** Every buffer view, typed ones included, got a raw V#:
    stride 0, `num_records` in bytes, FORMAT 32_FLOAT. With `idxen`, every lane read element 0's
    dword.
- **Effect.**
  - Any title program indexing a `Buffer<T>`/`RWBuffer<T>` read garbage, typically counts and
    indices made of two packed 16-bit values. Its loops then ran to the bound.
  - Typed stores wrote the wrong bytes: whole dwords at element 0, or 4-16 bytes for a 1-2 byte
    element.
- **Correlation with the victims.** The dumped Xid victims with typed or sub-dword ops are
  `4690a632` (8 ops; the "loop-free" hang of §15), `55ab169b` (18), `890dc29b` (2), `a312e552`
  (16), `ac4edcf8` (70) and `fdbf5428` (8). The two without them are `57a131ce` (the FSR zero CB,
  §10) and `4e758802` (12.4).

### 12.3 Fix (translator ABI 7, emitter revisions 6 and 7)

- **`abi.rs`.**
  - `buf_format` covers every gfx10 unified buffer format, including 8- and 16-bit, scaled, and
    10/11-bit float formats.
  - `buf_load_convert` / `buf_store_convert` are the reference conversions.
  - `MubufShape` describes typed and sub-dword ops: format source, components, d16/d16_hi, sign
    extension.
- **Emitter.**
  - Typed loads and stores are two SPIR-V helper functions, emitted once per module and called
    once per access. Inlined, they pushed two title programs past the SPIR-V id bound.
  - Loads: element format looked up at run time from a 128-entry table indexed by the V#'s
    FORMAT (tbuffer uses the instruction's format). The element is range-checked as a whole and
    read at any byte address from the aligned dwords it touches, each loaded only if needed.
    Components are converted, then `DST_SEL` is applied.
  - Stores: masked writes. A full dword is stored plainly; a partial dword uses atomic AND/OR,
    because neighbouring lanes own the other bytes.
  - d16 data is packed two per VGPR.
- **Interpreter.** Same semantics, from the `abi.rs` reference.
- **Host (`vkexec.c` `encode_typed`).** Typed buffer SRVs and UAVs (no structure stride, not
  RAW) are written as the console writes them:
  - stride = element size, `num_records` = elements;
  - the view's gfx10 format (B8G8R8A8 through DST_SEL);
  - OOB_SELECT 0.
  Raw and structured views keep the raw V#. `VR2_ABI` 7 makes the host refuse a stale
  `vispot_rdna2.dll`.
- **Tests.**
  - `abi::tests::buffer_formats`.
  - Three new `tests/gpu_ops.rs` cases, each checked against a reference, the interpreter and the
    GPU in wave32 and wave64:
    - 16_UINT / 16_16_FLOAT / 16_SINT / 8_8_8_8_UNORM loads with stride and idxen;
    - DST_SEL swizzle, ubyte/sshort/sbyte/short_d16_hi at odd addresses, and a misaligned
      32-bit element;
    - byte, short and d16_hi stores, 16_UINT and 8_8_8_8_UNORM format stores, a
      16_16_16_16_FLOAT d16 store, and a d16 load.
  - The full suite passes, the ignored GPU suites included: FidelityFX GPU vs interpreter,
    graphics, mesh, llvm-mc differential, and the title corpus under spirv-val.

### 12.4 Root cause 2: SRV-X views placed up to stride-1 bytes too low (4e7588)

After 12.3, run hrD had no work slower than 250 ms (hrB: ac4edc 1.2 s every frame, 6b8188 4.4 s).
It still hung at frame 6,854, with **one** item in flight: `4e7588021fe867a8`, `RUNNING (all
earlier work done)`. 4e7588 has no typed ops. It has one loop, block 3: `s27 = 0 .. s26`, an
`image_sample_l` per iteration. In front of it, block 0 tests bit 0 of root-1 CB dword 1
(`s_bitcmp0_b32 s17, 0`); when set, block 0 jumps past the loop.

- **GPU evidence (loop diagnostic, hrH).** In dispatch #98866 (frame 12,641), 7,680 invocations
  reached 2^16 trips, in ISA block 3. The first invocation's registers:
  - `s26 = 0x44308000`, the float **705.0** used as an integer bound, ~1.1e9 iterations.
  - `s27 = 0xfffd`.
  - `s[20:23]` is the root-0 slot-0 V# (`0x93a255a8`, 0x550 B).
  - `s[32:35] = 64, 64, 32` (grid sizes from the same buffer).
- **CPU evidence (`VISPOT_CS_PROBE`, bytes read through the view's resource).**
  - Root-0 slot 0 (view 10934) holds `44308000 38638e39 ...`: the title's own floats. The GPU
    reads exactly the title's data, so dword 0 is not a count. On the console the loop must be
    skipped by the flag.
  - Root-1 slot 0 is the 312-byte constant struct, created per frame. In the hung dispatch it holds
    `00000000 00000000 56445356 00002aa2 00000000 ffffd55d ...`. Bytes 8..23 are a VIspot
    descriptor record (magic `VSDV`, view id, type, ~id). So the view starts 8 bytes before one of
    the title's 32-byte descriptor slots, on the descriptor part of the title's transient ring,
    not on its constants. The flag reads 0, the loop is entered, and 705.0 becomes its bound.
- **Cause.** `dev_create_srv_x` (`CreateShaderResourceViewX`, device slot 70) receives a raw
  VA. It made a desktop view with `FirstElement += (va - base + delta) / stride`, which
  truncates. A structured view whose VA is not a whole number of elements into its buffer was
  placed up to stride-1 bytes too low: here a 312-byte struct at a 256-aligned ring offset.
  - Typed SRV-X views used stride 4 whatever the format.
  - The desktop SRV/UAV placed-buffer shift (`delta / stride`) truncated the same way.
- **Fix.**
  - The remainder (`extra`) travels with the view (`desc_create_srv/uav(..., extra)` →
    `vkx_view_created(..., extra)`), and the RDNA2 V# base is exact:
    `GetGPUVirtualAddress + FirstElement * stride + extra`.
  - Typed views take their element size from the format (`buffer_view_stride`).
  - The desktop (vkd3d) descriptor still starts at the whole element. Only vkd3d-compiled
    (DXIL) shaders read that one; title RDNA2 programs read the V#.

### 12.5 Root cause 3: compute root constants written as a root VA (ea26413226671308)

- **hrI** ran with fixes 12.3 and 12.4. 4e7588's data is now sane (count 2, real constants, aligned
  bases), and the run passed the cutscene start (frame 6,856) with **no Xid**. It then died on the
  CPU side, `AV read 0xc at game+0x4e5ad4d`:
  - `FUN_144e5acc0` is the title's audio-DSP job state machine. In state 5 it reads the DSP
    completion block through `[p+0x68]` = NULL.
  - Just before the fault, on the same thread: `chad: XDspSubmitCommand first call -> S_OK`.
  - The `chad.dll` stub accepted a command that nothing executes. That is a separate subsystem
    (XDsp FFT/convolution, `target/gdkx/docs/.../xdsp-overview*.md`). **Fixed in §12.8.** The
    diagnostic switch `VISPOT_XDSP_SUBMIT_FAIL=1` still refuses submissions.
- **hrJ** (XDsp refused) hung at frame 6,908 on `ea26413226671308` (16x16x8, the same froxel shape
  as 4e7588). The loop record: 22,560 invocations past 2^16 trips in ISA block 74. That block is
  the outer loop `s14 = 0 .. s6` (`s_cmp_lg_i32 s6, 0`, `s_cmp_eq_i32 s14, s6`), with
  `s6 = 0xba29b3e0`. The dispatch finished only after 16.5 s.
- **Cause.** s6 belongs to a binding record of kind `0x2`, register 501, 4 dwords, root param 2.
  The capi maps kind `0x2`/`0x100` with 4 dwords to `VR2_BIND_ROOT_VSHARP`, and vkexec writes
  `{va lo, va hi, size, 0x31016fac}` from the root VA last set for that parameter.
  - Compute root constants were never tracked: `SetComputeRoot32BitConstant(s)` were not
    hooked. So the "loop count" was the low half of a root VA, possibly stale from an earlier
    root signature.
  - **Corpus check** (`examples/root_binding_use.rs`, all title CS): 1,517 programs carry such
    bindings, kinds `0x2` b500..b509 and `0x100`. **Every one** reads the SGPRs as plain values.
    **None** uses them as a V# (MUBUF/MTBUF `srsrc` or `s_buffer_load` base). They are root
    32-bit constants, as rdna2-translator.md §14 suspected (s6/s7 used as a mask and a
    multiplier).
- **Fix.**
  - vkexec hooks `SetComputeRoot32BitConstant(s)` (list slots 33/35) and records which kind each
    root parameter last received.
  - For a 4-dword root binding whose parameter holds constants, it writes those constants into
    the user SGPRs. A root VA still gives the V# as before.
  - Graphics uploads root constants and passes a V# to them (`constants_va`, GFX_ROOT_VSHARP).
    Whether the graphics stages also read these SGPRs as values is unchecked. It is the first
    thing to check for the skip2 slot-57 draw hang (144 vertices x 13,460 instances).


**Also seen (open).**
- **CPU-side crashes in story loading (§11 family).** Runs hrC, hrE and hrF hit them
  (`game+0x1064c74` NULL resource in a tracking entry; garbage RTV handle into
  `ClearRenderTargetView`). Before these fixes, 3 of 10 runs on this branch had the same
  family (stale1, all13, skip1). These fixes do not make that corruption go away, and the
  numbers so far do not show whether they change its rate.
- **Structured views in compute** keep raw V#s (stride 0). That is right for byte addressing;
  an `idxen` access to a structured buffer would still read element 0. None of the dumped
  victims does that.
- The old typed and sub-dword stores wrote whole dwords: 4-16 bytes for 1-2 byte elements, and
  every lane into element 0. Those are plausible GPU writers for the §11 CPU corruption, which
  correlated with the sampler-heap programs (2,906 `buffer_store_format_xyzw`). Re-test with
  `VISPOT_CS_SAMPLER_HEAP=1` on ABI 7.

### 12.6 Validation and what is left

- **Validation.** The 20-minute validation runs did not get past frame 11,165.
  - **The Xid 109 sources found here are fixed and verified on hardware:**
    - typed buffers: no work > 250 ms since hrD (hrB: ac4edc 1.2 s per frame, 6b8188 4.4 s);
    - 4e7588: sane data and no loop record from hrI on;
    - ea2641: no loop record in hrL and hrM.
  - With the default XDsp stub the title dies at the cutscene's first DSP command (hrI).
  - With it refused, the next GPU stall is eb53b2 at frame ~6,830-6,920, before 11,165.
- **eb53b2276964d7db** (18 groups of 32, wave32) is the next lead.
  - It walks an instance list (root-0 SRV at `+0x1c0`, 176-byte records): s6/s7 are a start and
    a count from b500 root constants.
  - Per lane, a waterfall loop reads a V# from the bindless heap (`s10 + index * 32`), forces it
    raw, and `buffer_load_dwordx3`s three vertices.
  - There is no loop record (fewer than 2^16 trips), so a load never completes. The likely
    reason is a heap slot whose V# names a backend buffer that has been freed. On the console,
    title memory stays mapped; here a destroyed vkd3d buffer is an unmapped address (§9).
  - Next: log the heap slots the waterfall reads (the index is at instance record `+72`),
    together with the liveness of the resource behind each view.
- **Audio DSP (`chad.dll` XDsp).** Implemented on the CPU (§12.8, analysis/xdsp.md).
- **Graphics root constants.** The skip2 slot-57 hang (144 vertices x 13,460 instances) may share
  root cause 3: graphics passes root constants as a V# to an upload. Run
  `examples/root_binding_use.rs` on the graphics stages next.
- **d6de50fff6c66af5** (1x1x1, local 1x1x1): a single-thread serial loop over ~0x2aaa0 elements.
  It takes 0.4-0.8 s once at loading points: a stutter, not a hang.

### 12.7 Diagnostics added

- **`VISPOT_CS_PROBE=<id>[,...]`** (vkexec.c `cs_probe`). At record time it logs each buffer
  descriptor a compute program reads:
  - the V# in the mirror or ring;
  - the CBV's title VA (`STALE` if a fresh translation differs);
  - the first 8 dwords, read through the view's resource (its persistent Map pointer), never
    by using a device address as a CPU address (§10).
  The same slots are re-read 50 ms, 450 ms and 2.5 s later. The title fills some tables after
  recording the dispatch, as seen in hrE: empty at record time, filled by +450 ms.
- **Loop diagnostics** (`abi::PC_DIAG`, emitter revision 7, on with `VISPOT_GPU_CRUMBS=1`). The
  first invocation of a translated compute dispatch that reaches 2^16 dispatch-loop trips
  records its ISA block, trip count and s0..s103 in a per-dispatch readback slot. The record is
  logged once (`gpu loop diag (reached)`) and again in a hang report for work in flight.
  Results are unchanged (`tests/gpu_ops.rs` `loop_diagnostic_record_on_gpu`).
- **Crumbs.** A bottom-of-pipe marker before each item: `RUNNING (all earlier work done)` /
  `waiting on earlier work (not this one)`. Slot-57 draws carry `ngfx_stable_id`, and
  `VISPOT_PSO_DUMP=<that id>` dumps their stages.

### 12.8 Root cause 4: a heap pointer plus a run-time index read as a raw address (eb53b2276964d7db)

**The stall.** hrL and hrM hung at frames 6,831 and 6,921 with `eb53b2276964d7db` (18 groups of
32, wave32) `RUNNING (all earlier work done)` and no loop record. The probe (hrM) shows sane
inputs: the root-0 `+0x1c0` instance list (view 954, 0x108000 B of 176-byte records) and the
root-1 output (view 12,678). So the dispatch was not looping. One of its loads never completed.

**The access** (ISA from `VISPOT_PSO_DUMP`, `examples/cs_dump.rs`). Block 9 is a waterfall loop
over the per-lane vertex-buffer index `v6` (instance record `+72`, `<< 5`):

```text
180: v_readfirstlane_b32 s8, v6
184: v_cmpx_eq_i32_e32 s8, v6
188: s_add_u32 s16, s10, s8          ; heap base (s10) + index * 32
18c: s_add_u32 s17, 0, src_scc       ; carry into the high half
190: s_load_dwordx4 s[16:19], s[16:17], null   ; <- the V# fetch
...  buffer_load_dwordx3 x3 through s[16:19]
1e8: s_andn2_wrexec_b32 s11, s11 ; s_cbranch_scc1 180
```

`s10` is the title's bindless resource heap, a 32-bit pointer. The images in blocks 11-15 are
fetched from the same heap the usual way (`s_mov_b32 s16, s10; s_mov_b32 s17, 0;
s_load_dwordx8 ..., s[16:17], s8`), and those were recognised.

**Cause** (`resources.rs`). The descriptor analysis knew `User + Const` (a pointer) and
`s_addc_u32 hi, 0, 0` (a 32-bit pointer's high half). It did not know these two forms:

- `User + run-time value`: `s8` comes from `v_readfirstlane`, so `s16` became `Unknown`.
- `s_add_u32 hi, 0, src_scc`: `s17` became `Unknown` too.

So the `0x190` load was not a descriptor fetch. The emitter read it from the raw SGPR pair as a
64-bit device address, with no bound: `{s10 + index*32, carry}`. The host writes 0 into `s10`
(`VR2_BIND_RESOURCE_HEAP`: the heap is window offset 0, vkexec.c `vkx_dispatch`). The GPU
therefore loaded from device address `index * 32`, which is unmapped, and the load never
completed (rdna2-translator.md §14.3). That is Xid 109 as soon as the compositor needs the GPU.
The first story cutscene is the first time this program runs.

**Fix** (emitter revision 8).

- **Two new abstract values:**
  - `Sv::DynPtr { user }`: `User/Ptr/DynPtr + run-time value`.
  - `Sv::Carry`: `s_add_u32 hi, 0, src_scc`.
- **Joins:** two pointers into one table at different offsets join to `DynPtr`.
  `Const(0)` and `Carry` join to `Carry`.
- **The new fetch:** an `s_load` from `{DynPtr(u), 0 | Carry}` is a descriptor fetch from table
  `u` at a run-time offset. The emitter and the interpreter then read it as every other table
  fetch: `table window + s16`, bounded by `PC_TABLE_BYTES` (ABI 6).
- **Unchanged:** a 64-bit root VA advanced by a run-time value (high half not 0) stays a raw
  address, as before.
- **Results:**
  - eb53b2's three `buffer_load_dwordx3` now take their V# from `DynamicTable { s10 }`.
  - `examples/smem_pointer_report.rs` gives the same counts on `shaders.rpf` before and after,
    so no rpf program changes. eb53b2 is a native PSO from title memory, not in `shaders.rpf`.
  - The bump to `EMITTER_REVISION` 8 re-translates every cached module. Mesh pipeline-store keys
    hash the SPIR-V, so only changed programs miss there.
- **Test:** `tests/gpu_table_window.rs` `pointer_plus_index_with_carry_is_a_bounded_window_fetch`.
  The title's address form (index from `v_readfirstlane`, carry from `src_scc`) must be a
  run-time table fetch (asserted before anything is dispatched). On the GPU it must read the
  window's words in range and 0 past the window, including `0x3f800000` and a wrapping offset.

### 12.9 Root cause 5: graphics root constants passed as a V# to an upload

- **Corpus** (`examples/root_binding_use.rs`, now per stage). For every 4-dword root binding of
  kind `0x2` (b500..b505) or `0x100` in title VS, PS and MS programs (28,000+ bindings):
  - **none** uses the span only as a V# or an address;
  - almost all read the SGPRs as plain values (`s_mul_i32 s71, s12, 0x180`, `s_buffer_load`
    offsets, float operands).
  - The few "both" cases are register reuse (the scan has no dataflow). Their first reads are
    values.
  - Every binding's table offset is 0, so the binding loads constant words 0..3.
  - This is the same result as compute (§12.5).
- **Host before.** `vkx_graphics_begin` uploaded the constants and wrote
  `{upload VA lo, hi, bytes, 0x31016fac}` into the four SGPRs. Every draw with such a binding
  therefore got an address as its counts, offsets and parameters.
- **Fix.**
  - `gfx_sgpr` records the binding's first constant word (`pso_stream.c`).
  - When the parameter last received `SetGraphicsRoot32BitConstant(s)`, the four user SGPRs get
    those words.
  - A root CBV/SRV/UAV still gives the VA V#.
  - Two-dword root CBVs (`0x102`) keep the upload path.

### 12.10 Handoff (2026-12-01, branch t3/hang-eb53b2)

**Fixed and verified.**
- **eb53b2 (12.8), commit f2b99a3.**
  - Unit test and GPU test `pointer_plus_index_with_carry_is_a_bounded_window_fetch` pass.
  - The full `cargo test --release --workspace` passes, with `--ignored` (all GPU suites,
    title corpus) under the run lock.
  - clippy `-D warnings`, fmt and `shims/build.sh` (-Werror) pass.
  - Run q-e8b (`VISPOT_GPU_CRUMBS=1 VISPOT_XDSP_SUBMIT_FAIL=1 scripts/quality-run.sh e8b 1200 120`)
    passed the old eb53b2 window (frames 6,830-6,920) and reached frame 7,967. Xid 109 is
    **not** gone: it moved to 79dd6fcaf1200e1f.

**Fixed, not verified by a run.**
- **Graphics root constants (12.9), commit a63f022.**
  - It builds, and the corpus evidence is in `examples/root_binding_use.rs`.
  - q-e8b ran with it: 15,458 slot-57 draws, 0 skipped, picture not black. The skip2 frame-11,165
    slot-57 draw was never reached, so its `ngfx_stable_id` is still unknown.

**79dd6fcaf1200e1f (open; WIP commit a1a458e, unverified).**
- **The hang in q-e8b.**
  - Kernel log: Xid 109 at 15:00:16, frame 7,967.
  - The crumbs show `FIRST IN FLIGHT #43425 compute 79dd6fcaf1200e1f serial 196 (803,1,1)
    RUNNING`, with no loop record.
  - The PSO: native cs 17,984 B, 32x1x1 wave32, 11 bindings, 228,129 SPIR-V words.
  - It ran without hanging in more than 20 earlier runs (all*, bis*, hrI). It was not dispatched
    in a hanging state before frame ~7,900.
- **The dump.** Run dump79, with
  `VISPOT_PSO_DUMP=79dd6fcaf1200e1f VISPOT_XDSP_SUBMIT_FAIL=1 scripts/quality-run.sh dump79 240 240`.
  - It wrote `.cache/pso-dump/79dd6fcaf1200e1f-cs-{hw,id,code,bind}.bin`.
  - Disassemble with `cargo run --release -p vispot-rdna2 --example cs_dump -- .cache/pso-dump/79dd6fcaf1200e1f-cs`.
- **What f2b99a3 changed in it** (old/new resources.rs, cs_dump diff). 16 heap-V# `s_load`s
  (`s_add_u32 lo, s10, idx` + `src_scc` carry) went from raw addresses to `DynamicTable{s10}`.
  That is the intended change. After it, every `s_load` is a table fetch.
- **The suspect: the one remaining unbounded access.** Block 107:
  `v_lshlrev_b32 v2, 5, v2; v_mov_b32 v35, 0; v_add_nc_u32 v34, s10, v2;
  global_load_dword v4, v[34:35], off offset:8`.
  - It reads dword 2 (`num_records`) of the heap V# at index `buf[v1+136]`.
  - The host writes 0 into s10 (`VR2_BIND_RESOURCE_HEAP`), so the raw address is
    `index*32+8`. That address is unmapped, and the load never completes.
  - Same defect as eb53b2, on the VGPR path. The block runs only when the float at
    `+136` is non-zero, which explains why it first hit late.
- **WIP a1a458e** (cargo check at commit: error[E0308]: mismatched types
error[E0502]: cannot borrow `st.v` as mutable because it is also borrowed as immutable
error: could not compile `vispot-rdna2` (lib) due to 2 previous errors).
  - resources.rs tracks VGPR provenance (`Vv::Const`, `Vv::TablePlus`) and reports that load
    as a run-time table fetch.
  - spirv.rs `flat_table_load` reads it from the bounded table window.
  - Missing: the interpreter (interp.rs `flat()` still takes the raw address; pass `k` and use
    `table_window + lo + offset` when `window_fetch.contains(&k)`), tests, and
    EMITTER_REVISION 9.

**Next steps.**
1. Finish the WIP: the interp.rs `flat` window path, and `EMITTER_REVISION` 9.
   - Add a GPU test in `tests/gpu_table_window.rs` (`v_mov v35, 0; v_add_nc_u32 v34, s4, v1;
     global_load_dword ... v[34:35], off`): assert the load is a run-time table fetch, then that
     the window reads are bounded.
   - Re-run cs_dump on 79dd6f: the `1ad4` load must appear as `fetch ... user_sgpr: 10`.
   - Then run `cargo test --release --workspace` (and `-- --ignored` under the lock), clippy and
     `shims/build.sh`.
2. Corpus sweep for the same class: extend `examples/smem_pointer_report.rs` to FLAT/GLOBAL
   loads whose address pair is not classified, over `.cache/pso-dump` and `shaders.rpf`.
3. Validate with `VISPOT_GPU_CRUMBS=1 VISPOT_XDSP_SUBMIT_FAIL=1 scripts/quality-run.sh <name>
   1200 120` and report the furthest frame and Xid status. If a slot-57 draw hangs, dump it with
   `VISPOT_PSO_DUMP=<ngfx_stable_id>` and check its root-constant SGPRs (12.9).

### 12.12 XDsp executed on the CPU (2026-12-01, branch t3/xdsp-submit)

- **Cause of the hrI fault.** It was `XDspActivate`, not the first submission. The stub
  returned S_OK but never wrote the `XDspStatus*` and stream-handle out-parameters.
  - The title's audio job (`FUN_144e5acc0`) keeps the status pointer at `+0x68`. Its state 5
    reads `status->result` (offset 0xc), which faulted at NULL.
  - Every submission went to stream handle 0.
- **Fix.** `chad.dll` now implements XDsp: clients, streams, per-stream status, sequences,
  convolution in the GDK impulse-response layout, and forward/inverse FFT. Commands run
  synchronously inside Submit. The title checks on its next audio tick that lastProcessed equals
  the last sequence it submitted and that result is S_OK; both hold when Submit returns.
  - Contract, IR layout (measured with the GDKX tool) and title call sites: analysis/xdsp.md.
  - `tests/win/xdsp.c` passes.
- **Title runs** (`VISPOT_GPU_CRUMBS=1`, 900 s quality runs):
  - **xdsp1.** Connect -> S_OK. At the cutscene the title activated two mono convolution streams:
    block 1024, 71 and 81 IR blocks (about 1.5 and 1.7 s of reverb). Both got valid status
    blocks and handles.
    - Before its first DSP command the GPU hung: Xid 109 on `eb53b2276964d7db` at frame 6,787,
      the open §12.6 lead. Then the title's 30 s watchdog fired (`game+0x23cf683`).
    - No fault in the audio path.
  - **xdsp3** (+ `VISPOT_CS_SKIP=eb53b2276964d7db`). The same two activations, then another
    Xid 109 shortly after the skipped dispatches. The xmem stall monitor then faulted inside
    ntdll while unwinding thread stacks (`xmem.dll+0x72eb`, AV read 0x1a), which is a separate
    diagnostics bug. No crumb record was logged. (xdsp2 was cut short by a host restart.)
- **Not yet observed in the title:** a DSP command submission. Every run so far reaches the
  cutscene's GPU hang before the audio job submits. The submit/complete path is verified by
  `tests/win/xdsp.c`, which drives the title's exact call shape. Re-check with the first run
  that passes the cutscene: look for `chad: XDspSubmitCommand first command on stream` in the
  log, with no fault at `game+0x4e5ad4d`.


### 12.13 79dd6f fixed; next hang: mesh aa2a2ee0d26579bf builds its own unbounded V# (2026-12-01)

**Validated.**
- **Run int3** (x109-title-va @8637ed1, emitter rev 11, 1200 s, warm cache) got past the old
  79dd6fcaf1200e1f hang (frame 6,164) and reached frame 6,831. 97% non-black screenshots,
  median frame interval 33.3 ms.
- **Run int2** (black at 120/240 s) was a cold cache (rev 11 compiling), not a regression. The
  same build with a warm cache (rev11w) was 97% from 60 s. Compare builds only with warm caches.
- **The new tooling worked in-game:** the xmem stall monitor dumped twice without faulting, and
  run.sh stopped the title 30 s after the Xid.

**The hang.** Kernel Xid 109 at frame 6,833. The crumbs show `FIRST IN FLIGHT mesh id
aa2a2ee0d26579bf (52,1,1) RUNNING (all earlier work done)`, with no loop record. It is a slot-86
mesh PSO that ran fine with 23 groups just before. Dumps (Nov 29) are in
`.cache/pso-dump/aa2a2ee0d26579bf-{vs,ps}.bin`. `stage_dump` on `-vs.bin` reports stage Mesh,
wave32, 25 user SGPRs.

**Suspect.** The mesh stage assembles a buffer V# inline from user SGPRs:

    s_mov_b32 s1, s20 ; s_mov_b32 s0, s19        (base = {s19, s20})
    s_bitset1_b32 s1, 16                         (stride field)
    s_mov_b32 s2, -1                             (num_records = 0xffffffff: unbounded)
    s_mov_b32 s3, 0x11014fac                     (dst_sel / format)

About 20 `buffer_load*` / `tbuffer_load_format_*` / `s_buffer_load*` then read through
`s[0:3]`, with `offen` offsets computed from data (vertex/index streams). The analysis gives
them `origin: Unknown`, so `spirv.rs vsharp()` uses the raw base with num_records -1. Any
offset past the memory behind `{s19, s20}` reads an unmapped device address, which never
completes (the same class as §12.8 and §12.10). Bad offsets are plausible because about 1,500
compute dispatches are still skipped (untranslated), so some data buffers are never written.

**Fix direction** (verify first, e.g. log the host's user SGPR 19/20 values and
`mem_backing_bytes` for them in the slot-86 binding path):
1. Resource analysis: recognise an inline V# whose base words come from `User(u)` /
   `User(u+1)` (via s_mov / s_bitset / s_or on the high word).
2. Host: provide the backing bytes of each root-VA user SGPR pair, like the root VSHARP path
   that bounds `pc[user_sgpr+2]` (vkexec.c `mem_backing_bytes`). This is an ABI bump.
3. Emitter: clamp num_records to those bytes for such V#s. Out-of-range reads then return 0
   per the V# OOB rules instead of hanging.
4. Add a GPU test (inline V#, num_records -1, offset past the backing) asserting the read is
   bounded, and re-run the corpus sweep for this pattern across all stages.

**Follow-up (2026-12-01 19:15): where s19/s20 come from.**
- The mesh stage reads only these SGPRs before writing them: s3 (`s_bfe_u32 s3, s3, 0x40018`:
  merged_wave_info, so this stage uses the merged NGG layout), s17 (its only declared binding:
  kind 0x300 SRV table, root param 1) and s19/s20.
- Neither s19 nor s20 has an `HwBinding`. `spirv_vkd3d.rs vkd3d_user_word` returns the constant
  0 for a user SGPR without a binding, and the host (`vkexec.c vkx_graphics_begin`) fills only
  bound registers. The translated shader therefore always builds `s[0:3] = {base 0, stride 1,
  num_records 0xffffffff, 0x11014fac}`, and every load through it is a raw read near device
  address 0.
- What is read through it looks like vertex data: `tbuffer_load_format_xyzw
  BUF_FMT_8_8_8_8_UNORM` and `BUF_FMT_16_16_SNORM` at per-lane offsets, plus `s_buffer_load` at
  0x4 / 0x7c. On the console, s19/s20 are therefore driver-supplied for this mesh PSO, not set
  through the root signature. Candidates are a vertex-stream base from the slot-86 PSO stream or
  draw state.
- **Next steps:**
  1. Find in the slot-86 stream (pso_stream.c / native_gfx.c, and REA on the title's draw path
     if needed) which state the console driver loads into these mesh user SGPRs.
  2. Supply it through the hybrid push words with its real size.
  3. Bound the inline V# as above.
  Until then, any shader with an unbound user SGPR used as an address reads near 0: corpus-sweep
  for that pattern (unbound user SGPR -> V#/FLAT base) across all stages.

**Correction (2026-12-01 19:30): s19..s22 are root parameter 3.**
- The full binding list, which `examples/stage_dump` now prints as `record` lines, has a fifth
  record that the `use` lines did not show: `HwBinding { kind: 0x100, register: b0, dwords: 4,
  user_sgpr: 19, root_param: 3 }`.
- So s19/s20 are set by the title through the root signature; they are not driver state. The
  host fills them in `vkx_graphics_begin` (GFX_ROOT_VSHARP).
- If the title sets param 3 with `SetGraphicsRoot32BitConstants`, the §12.9 rule writes the
  constant words as values. The shader then uses words 0/1 as a buffer base (`s_mov s0, s19;
  s_mov s1, s20`), so those constants hold a title GPU VA.
- If the title sets param 3 with a root CBV/SRV VA, `user[19..20]` is that VA. Either way the
  base is a title VA, read with num_records -1.
- **To check first:** log `type`, the four words and `mem_backing_bytes(base)` for param 3 on
  the draw before the hang, using VISPOT_DRAW_TRACE or a one-shot log keyed by
  `ngfx_stable_id`. Then:
  - if the VA is valid, cap the inline V#'s num_records at the backing bytes (resources.rs:
    recognise `{User(u), User(u+1)|bitset}` as a root-VA V#; host: provide the backing bytes);
  - if the VA is a title VA without a device mapping, translate or import it.

**Run peekaa (2026-12-01 19:04; master + `VISPOT_MESH_TRACE=aa2a2ee0d26579bf`).**
- Hung at frame 6,979 on aa2a (92 groups), Xid 109.
- Root parameter 3 (the host's merged-layout register s11 = binding user_sgpr 19) is always
  type 3 = root **SRV**, with values such as 0x18d800000, 0x1acff0000 and 0x206100000. It changes
  per dispatch, and none of the earlier dispatches (23/52/92/130 groups) hung.
- These values come from `gfx_set_va`, which already ran `mem_translate_va`: they are backend
  GPU VAs. The diagnostic's "backing 0" ran `mem_backing_bytes` (a TITLE-VA lookup) on them, so
  it carries no information.
- Root SRV VA translation therefore works. The likely defect is the size: the shader overwrites
  the V#'s num_records with -1 and reads per-lane offsets computed from data, and an offset past
  the end of the SRV's buffer reaches an unmapped page.
- **Fix:**
  1. Record the size behind each root VA when it is set: the byte length of the translated
     range (buffer range end minus VA), keyed by the title VA, before translation.
  2. Pass that size in a push word for the binding.
  3. Clamp num_records of a V# whose base is `{User(u), User(u+1)}` of a root-VA binding to it.
  Robust buffer access cannot help here, because the reads are raw `PhysicalStorageBuffer`
  loads.

**Concrete fix design for aa2a (2026-12-01 19:25), smallest change that bounds it.**
1. **Host size.** In memory.c, add `uint64_t mem_translate_va_bytes(uint64_t va, uint64_t *bytes)`:
   `translate_buffer_range` plus the remaining length of the range it hit (range end minus va;
   0 if unknown). `gfx_set_va` (vkexec.c) stores it as `gfx_args[param].bytes`.
2. **Host V# word 2.** In `vkx_graphics_begin` the 4-dword root V# case writes
   `user[reg + 2] = type == GFX_ARG_CBV ? 65536 : UINT32_MAX` (vkexec.c ~2309). Write
   `min(that, bytes)` when bytes is known. That is also the correct num_records for shaders that
   read s(u+2) as the V#.
3. **Emitter.** In `spirv_vkd3d.rs` `vkd3d_user_word`, d == 2 for a 4-dword `RootData::Address`
   binding returns a constant (65536 / u32::MAX). Read push word `word + 2` instead, so the host
   value reaches the shader.
4. **Inline V# clamp** (the aa2a case: the shader writes `s_mov s2, -1` itself).
   - resources.rs: when a buffer access's V# base pair is `{User(u), User(u+1)}` (the high word
     possibly through `s_bitset1` / `s_or` of stride bits) and u starts a 4-dword root-VA
     binding, report it, e.g. a new `Origin::RootVsharp { user_sgpr: u }`.
   - spirv.rs `vsharp()`: for that origin, use num_records = umin(w2, user word u+2).
   - Bump EMITTER_REVISION. If the push layout meaning changes, bump the ABI.
5. **Tests.**
   - A GPU test with an inline V# `{s_root, s_root+1 | stride bit}`, `s2 = -1`, a root size of
     N bytes, and loads at offsets below and above N. The read above N returns 0 (no unbounded
     access), on both the CPU interpreter and the GPU.
   - Then run the 1200 s title run and check that frame 6,830-6,980 passes.

**Design caveat (19:35): two push layouts.**
- The **hybrid** path (`vkx_graphics_begin`) passes user SGPR words at
  `pc + 4 + stage*GFX_USER_WORDS + reg`. The merged-layout mesh register is host s11 for binding
  user_sgpr 19, so all 4 words exist and `user[reg+2]` can carry the size.
- The **vkd3d-lowering** path (`spirv_vkd3d.rs` `Lowering`) gives each raw root parameter only 2
  push words (`RootData::Address`), so there is no word for the size. `vkd3d_user_word`
  d == 2/3 returns constants.
- Before steps 2-4, confirm which path translates slot-86 aa2a (`hybrid` in pso_stream.c, the
  vr2 modules). Put the size where that path reads s(u+2). For the vkd3d path, the root size
  would need an extra push word or a buffer-length query on the root descriptor.

### 12.14 Root-descriptor bound for inline V#s (2026-12-01, branch t3/aa2a-bound; ABI 8, emitter rev 12)

**Layout check.** Slot-86 mesh PSOs use the **hybrid** path. pso_stream.c picks it unless
`VISPOT_GFX_BACKEND=1`, and `emit_hybrid` runs with `e.vkd3d = None`. User SGPRs therefore come
straight from the push constants (`pc + 4 + stage*GFX_USER_WORDS + reg`), and all four words of
the 4-SGPR root binding exist. No new push word was needed. The vkd3d path is unchanged: its
d == 2 word is still a constant, so V#s stay unbounded there.

**Fix.**
- **Host** (vkexec.c). `gfx_set_va` records `mem_backing_bytes(title VA)` right after the
  translation (the same range lookup). `vkx_graphics_begin` then writes it as word 2 of a
  4-SGPR root V#. If it is unknown, the old 65536 (CBV) / `UINT32_MAX` stays. Compute already
  did this (`pc[u+2]` from `cbv_title`).
- **Analysis** (resources.rs).
  - New `Sv::UserHi(u)`: user SGPR `u` with only bits 16..31 changed (`s_bitset1/0` with a bit
    of 16 or more, `s_or` with a constant whose low 16 bits are 0, `s_and` with a constant whose
    low 16 bits are 0xffff). It joins with `User(u)`.
  - A V# `{User(u) [+c], UserHi(u+1)}` is now `Origin::RootVa`. Before, it was `Unknown`.
  - When such a buffer access (`buffer_*`, `tbuffer_*`, `s_buffer_load*`) has a 4-SGPR root
    binding at `u` (kind 0x2/0x100, `HwBinding::is_root_vsharp`), it is listed in
    `Report::root_bounds` (`RootBound { user_sgpr, byte_offset }`).
- **Emitter and interpreter.** Such an access reads 0, or is dropped, unless
  `index*stride + offset + element bytes + byte_offset <= user word u+2`. The check is skipped
  when that word is `u32::MAX`, and it holds whatever num_records and OOB_SELECT the shader
  wrote. Typed accesses pass it as the helper's `act`, so out-of-bound lanes still get zeros
  written. The root V# word 3 of aa2a is 0x11014fac, which is OOB_SELECT 1. For `offen`
  accesses only `index < num_records` is checked, so clamping num_records alone would not have
  bounded these reads.
- `TRANSLATOR_ABI` 7 -> 8 (abi.rs "Root descriptor size", `VR2_ABI` in vkexec.c).
  `EMITTER_REVISION` 11 -> 12.

**Scope** (`examples/smem_pointer_report.rs`, corpus plus pso-dump). The aa2a pattern is the
common case:

| Stage | Bounded accesses | Programs (of total) |
|---|---|---|
| MS | 119,668 | 9,178 of 9,282 |
| VS | 12,877 | 1,026 of 2,041 |
| CS | 624 | 46 |
| PS | 0 | — |

All 20 accesses in aa2a are bounded (`stage_dump` prints `root_bound` lines). Only 3 buffer
accesses in the corpus still use an unknown V#. They are in one CS, and the V# is loaded through
an unclassified raw `s_load` pointer, which is a different class.

**Tests.**
- `tests/gpu_root_bound.rs`: an inline V# from a root VA at s4 (`s_bitset1 s9, 16`, `s2 = -1`,
  OOB_SELECT 1) with `buffer_load_dword`, `tbuffer_load_format_x` and `s_buffer_load_dword`.
  The root size is 64 bytes in a 128-byte buffer. Offsets 0 and 60 read the data; 64,
  0x3f800000 and 0xfffffffc read 0 on the interpreter and on the GPU. With an unknown size, or
  without the binding, offset 64 reads 0x210, which proves the test can tell the two cases
  apart. spirv-val passes.
- Unit test `inline_vsharp_from_root_va_words_is_root_bounded`: bitset, or, and, a one-branch
  bitset and `s_add` base offsets are bounded. An address-bit bitset, no binding, and a 2-dword
  root CBV are not.
- The translated aa2a module passes `spirv-val --target-env vulkan1.3`.

**Verification.**
- `cargo fmt`, `clippy -D warnings`, and `cargo test --release --workspace` all pass.
- `--include-ignored` under the run lock: 107 passed, 0 failed.
- `shims/build.sh`: OK. `tests/win/run.sh`: 28/28 OK.

**Run aa2a1** (cold cache for rev 12, 1200 s, `VISPOT_GPU_CRUMBS=1
VISPOT_MESH_TRACE=aa2a2ee0d26579bf`).
- The host now records a size for each aa2a root SRV (`bytes 0x60000 / 0xd0000 / 0xe0000`).
- The 92-group aa2a dispatch that hung in peekaa completed.
- The run passed the old hang window (frames 6,830-6,980) and reached **frame 9,534**.
- It then stopped on a new hang: `FIRST IN FLIGHT #183544 compute id 07e8dcfdd420edb4 serial
  443 (4586, 1, 1) RUNNING (all earlier work done)`. That is compute PSO #443 (wave64,
  13 bindings, 315k SPIR-V words).
- After 3.5 s vkd3d reported `VK_ERROR_DEVICE_LOST`, but the kernel logged **no Xid**, so
  run.sh did not stop the title. The title's 30 s watchdog then fired (AV write 0 at
  game+0x23cf683).
- No `gpu loop diag` record was logged, so no dispatch loop of 07e8 reached 2^16 trips.
- Pictures were not judged (cold cache).

**Handoff (2026-12-01 ~20:15, branch t3/aa2a-bound).**
- **Verified (aa2a fix, 0347f03).**
  - `cargo fmt --check`, `clippy -D warnings`, and `cargo test --release --workspace` pass.
  - `--include-ignored` under the run lock: 107/107, including the new
    `tests/gpu_root_bound.rs`, which checks the interpreter, the GPU and spirv-val.
  - `shims/build.sh`: OK. `tests/win/run.sh`: 28/28.
  - Run aa2a1 (cold cache) passed the aa2a hang window and reached frame 9,534.
  - Run aa2a2 (warm cache) also passed it: aa2a no longer hangs, and the pictures up to the
    hang were normal (the report's Picture verdict is PASS).
- **Unverified.**
  - The vkd3d backend path (`VISPOT_GFX_BACKEND=1`) is not bounded. Its d == 2 word is still a
    constant.
  - Graphics root CBVs with an unknown backing keep a 64 KiB bound. Inline V#s through them
    now inherit it; I found no case that reads past it.
  - No warm-cache in-world picture comparison yet: both runs stopped at the next hang.
- **Next hang: the 07e8dcfdd420edb4 / e24ef9a85ad032b4 compute family.**
  - The two are sibling programs: same 19,904 B code size but different code, wave64, 64
    threads, about 315k SPIR-V words.
  - aa2a1 stalled on 07e8 (4586 groups, frame 9,534): `VK_ERROR_DEVICE_LOST` and **no Xid**.
  - aa2a2 stalled on e24ef (458 groups, frame 6,857): **Xid 109** at 20:03:08. In that run 07e8
    itself had completed earlier with 1143 groups.
  - Neither run logged a `gpu loop diag` record, so no dispatch loop reached 2^16 trips. A long
    loop is therefore unlikely, and an unmapped access through a descriptor is the lead.
  - Dumps: `.cache/pso-dump/{07e8dcfdd420edb4,e24ef9a85ad032b4}-cs-{hw,id,code,bind}.bin`.
    `examples/cs_dump` translates both.
  - Analysis (07e8 / e24ef):
    - 137 / 169 accesses use the s4 heap table, 12 / 10 the s5 raw table (title memory) and
      42 / 41 the bindless heap s7 (`DynamicTable`).
    - There are no raw SMEM/FLAT pointers and no unknown V#s (`smem_pointer_report`), so every
      access is bounded by its descriptor's num_records.
    - The loops are frustum/plane loops (`s_cmp_eq_i32 counter, <count read from s4-table
      data>`) plus waterfall loops.
  - `VISPOT_CS_PROBE=07e8dcfdd420edb4` (aa2a2, 1143-group dispatch):
    - **Every s4 (root 0) heap-table slot is empty** (slots 327680..327865: `id 0`, V# all
      zero), so 137 accesses read 0.
    - The s5 raw table +0 and +0x80 are valid views (ids 142283, 9539).
    - The s5 raw table +0xa0 holds the raw V# `0c7cfd00 00100000 0000001e 0002403c` (stride
      16, 30 records, no view id; it went through `raw_vsharp`), read by s_buffer_load only.
  - Run aa2a3 (dump e24ef, probe both) was stopped for the handoff before either program was
    dispatched.
  - **Suspects:**
    1. A bindless (s7) heap V# whose buffer was freed or remapped (§12.8).
    2. A raw-table V# that `raw_vsharp` translated but could not size (`avail == 0` leaves
       num_records as is).
    3. The empty s4 table itself: the title (or a skipped producer dispatch) never wrote those
       slots, so the culling inputs are zeros. 1,514 "untranslated" events per run are
       still skipped.
- **Next 3 steps:**
  1. Run with `VISPOT_CS_PROBE=07e8dcfdd420edb4,e24ef9a85ad032b4` and
     `VISPOT_RAW_TABLE_TRACE=1` up to the hang. Log, for the bindless s7 slots and the raw-table
     V#s of the hanging dispatch: base, size, `mem_backing_bytes`, and whether the view's
     resource is still alive.
  2. Find who writes heap slots 327680.. (CreateShaderResourceView / CopyDescriptors to that
     range, or a GPU copy). If it is a skipped or untranslated producer, translate it.
  3. Reproduce the faulting descriptor in a gpu_*.rs test and fix it in the host
     (view/raw_vsharp sizing or translation) or in the translator, whichever is at fault.

### 12.15 Run csprobe2: heap descriptors are written AFTER the dispatch is recorded (2026-12-01 23:32)

Run csprobe2 was on master c4c6272 with `VISPOT_CS_PROBE=07e8dcfdd420edb4,e24ef9a85ad032b4,15610435fedb6f03`,
`VISPOT_RAW_TABLE_TRACE=1` and `VISPOT_GPU_CRUMBS=1`. Log: `.cache/logs/q-csprobe2.log`.

- **e24ef9a85ad032b4 #1 (458 groups) at record time.** Root 0 heap slots 327896, 327903,
  327909, 327940, 327959, 327966 and 327969 all show `id 0: V# 00000000 ...` (empty).
- **The same slots 50 ms later** (`after +50 ms`) hold valid views: 141684, 141681, 141653,
  141662, 5836, 11 and 141670, with real V#s and data.
- **15610435fedb6f03 and 07e8dcfdd420edb4**, recorded later, already see those views at record
  time.
- **So the title writes shader-visible heap descriptors after recording the dispatch and before
  ExecuteCommandLists.** D3D12 (and D3D12.X) allows this: a descriptor table is read when the
  GPU executes, not at record. Any path that snapshots heap descriptors at record time (the
  hybrid/vkexec descriptor-set fill, raw-table copies) gives the shader zeros, the same root
  cause as the empty s4 table in §12.14.
- **Fix direction:**
  1. Resolve heap-table descriptors at submit time, or have the shader read the live heap.
  2. Re-sync dirty heap ranges between record and submit (memory.c / vkexec.c descriptor sync,
     GetWriteWatch-based rescans exist).
  3. Add a tests/win test that writes a descriptor after recording a dispatch and checks that
     the dispatch sees it.
  4. Check the GDKX docs for the D3D12.X descriptor-heap lifetime rules first.
- **This run's hang** was elsewhere: Xid 109 at frame 6,722, on `FIRST IN FLIGHT indirect id
  5e17e686f0db9f84 (1,1,0)` (ExecuteIndirect).

### 12.16 Descriptors at execute time: heap tables were already live, raw tables were not (2026-12-02, branch t3/submit-descriptors)

**GDKX first.**
- `D3D12_DESCRIPTOR_RANGE_FLAGS` (GDKX `d3d12_descriptor_range_flags`): descriptors are volatile
  (may change until the GPU executes the work) with `DESCRIPTORS_VOLATILE`, which is also the
  Root Signature 1.0 behaviour. With the 1.1 default (`NONE`) they are static. The GDKX adds no
  descriptor-lifetime rule for D3D12.X. A runtime must therefore read a table's descriptors when
  the list is executed, not when it is recorded.
- D3D12.X adds "direct manipulation of descriptors" (`d3d12x-differences-from-pc`): the title
  writes descriptor bytes into heap memory with plain stores. Our heaps are `MEM_WRITE_WATCH`
  memory, and `desc_sync` picks those stores up (descriptors.c).
- D3D12.X allows `ExecuteCommandLists` before `Close` ("Asynchronous execution",
  `id3d12commandqueue_executecommandlists`): the queue then holds back all work until `Close`.
  d3d12_xs does not implement this. The title does not use it: vkd3d-proton marks the device
  removed ("Command list ... is in recording state") on an open list, and no run logged that.

**Where descriptors were snapshotted at record time** (shims/d3d12_xs):

| Path | Record time | GPU reads | Verdict |
|---|---|---|---|
| Compute heap tables (`vkx_dispatch`) | push constant = table offset into the heap mirror | the mirror (`h->map`, upload heap) and the bindless image set, live | live |
| Graphics heap tables (`vkx_graphics_begin`) | push constant = offset into `gfx_map` | `gfx_map`, live | live |
| Heap mirror updates | `create_view`/`copy_range` immediately; title stores by `desc_sync` (GetWriteWatch) before every `ExecuteCommandLists` | — | live by submit |
| Image slots | `vkUpdateDescriptorSets` at update time | set layout is `UPDATE_AFTER_BIND` + `UPDATE_UNUSED_WHILE_PENDING` | valid after bind |
| Compute raw tables (`cs_raw_table`) | **title bytes translated into the ring** | the ring copy | **snapshot** |
| Graphics raw tables (`raw_table`) | **title bytes translated into the ring** | the ring copy | **snapshot** |
| Root constants, root VAs | recorded values (D3D12 semantics) | — | correct |
| `ExecuteIndirect` arguments/count | `mem_buffer_backing` picks the backing buffer | argument bytes read by the GPU at execute | contents live; placement fixed at record (same class as every recorded VA) |

So §12.15 was half right. The csprobe2 "at record" probe read the heap mirror before the title
had created the views, and the "+50 ms" re-read showed the slots after `create_view` /
`desc_sync`. Neither showed what the GPU read. The probe now also logs each probed slot **at
submit** (`vkx_list_submit`, after `desc_sync`), which is what the GPU reads.

**Run sub1 (1200 s requested, `VISPOT_GPU_CRUMBS=1 VISPOT_CS_PROBE=07e8dcfdd420edb4,e24ef9a85ad032b4,15610435fedb6f03`).**
- Every heap slot that was empty at record held a valid view at submit. Examples: e24ef #1
  `+0x200` view 143571, `+0x2e0` 143570, `+0x3a0` 143542, `+0x780` 143551; 15610435 #1 the
  same views. **The GPU never read those zeros.** The heap-table snapshot theory of §12.15 is
  wrong.
- Raw tables are real record-time snapshots. But in-title none changed between record and
  submit: 0 of ~5,000-15,000 tables per 10 s window, over all 33 windows (menus, loading,
  cutscene start).
- The run still hung: Xid 109 at frame 6,915 on `FIRST IN FLIGHT #132561 compute
  15610435fedb6f03 serial 443 (1331, 1, 1) RUNNING`, its first dispatch. All its descriptors
  were valid at submit. No `gpu loop diag` record.
- Screenshot means (grey, 0-255, title bar cropped): 120 s 76.0, 240 s 32.9, 360 s 0.27 (the
  story card: black with the skip hint).

**Fix (raw tables).** A raw table is still translated at record, into ring slots whose offset is a
push constant. Its CPU address, its ring offset and a 64-bit hash of its title bytes are kept per
list (`raw_pend`). At `ExecuteCommandLists` (`queue_execute` → `vkx_list_submit`, after
`mem_sync_placements` and `desc_sync`) every table is hashed again. A table whose bytes changed is
translated again into the same slots. A list executed again is checked again. `Reset` clears
the list's tables. A first version translated every table again at submit. That cost 0.7-3.3 ms
per submission in-world and up to 3.46 s in loading: imports and the VirtualQuery-bound V#
translation moved from the recording threads to the submitting thread. The hash costs ~1 µs per
table. Telemetry line every 10 s: `raw tables at submit`.

**Test.** `tests/win/d3d12_late_descriptors.c` (in tests/win/run.sh). It uses a synthetic
Xbox-native compute PSO (+0x218; `s_load_dwordx4` from the table at s4, `buffer_store_dword`
MAGIC; encodings from llvm-mc gfx1030) and needs no game files. Each case records the dispatch,
writes the descriptor, then executes, and checks which of two buffers the GPU wrote:

| Case | master (3ecfb57) | this branch |
|---|---|---|
| heap-before (written before record) | ok | ok |
| heap-create (CreateUAV after record) | ok | ok |
| heap-copy (title store of B's record over A after record) | ok | ok |
| raw-before | ok | ok |
| raw-late (A at record, B stored after) | **FAIL (GPU wrote A)** | ok |
| raw-again (same closed list executed again after B → A) | ok | ok |

No graphics variant exists. A hybrid graphics PSO needs a title-format VS/PS DXBC, and I found no
synthetic builder for one. The graphics raw-table path goes through the same `vkx_list_submit`
code (the `gfx` flag picks `raw_table_fill`). In-title telemetry counts graphics tables
separately.

### 12.17 Run slow1: the hang does not need the culling family; ExecuteIndirect is the common factor (2026-12-02)

Run slow1: master 9c345c7, `VISPOT_GPU_CRUMBS=1 VISPOT_GPU_CRUMBS_SLOW_MS=40`, log `.cache/logs/q-slow1.log`.
- **Xid 109 at frame 6,868.** The first item in flight was `indirect id 5e17e686f0db9f84 (1, 1, 0)`, running with
  all earlier work done. It is followed by ~14 more 5e17 ExecuteIndirect items in the same list, all waiting.
  The same id hung csprobe2 (12.15) at frame 6,722.
- **The culling family 07e8 / e24ef / 15610435 did not run at all** before the hang (no crumb, no slow
  line). The hang therefore does not depend on them. The window is the same in every run (frames
  6,700-9,600, the first story cutscene), but the hanging item differs.
- **The only long item** before the hang was `slow indirect id 12527e9642d4d991 (1, 2, 0) in flight 510.4 ms`,
  just before it in the same list. No direct dispatch or draw exceeded ~100 ms.
- **No loop-diag record**, again. No invocation ran 2^16 blocks, so the work is wide, not long.
- **Static (15610435 disasm, `examples/cs_dump`).**
  - Its loop bounds come from records in a 182 MB arena: placed buffer va 0x103a50000, flags 0x20004,
    imported title memory (sysmem). The arena is GPU VA 0x0c650000, heap views 11 and 12.
  - Per-workgroup record offsets come from the root1+0 buffer.
  - The `buffer_atomic_add` in the loops target the same arena, over PCIe.
- **Lead for the next step.** The commonest factor is GPU-generated indirect work. The argument and count
  buffers are written by earlier GPU passes, some of which are skipped or untranslated (~1,500 skipped
  compute dispatches per run). If they are wrong, an indirect dispatch launches an enormous grid, and the
  510 ms indirect fits that.
  - To check: log, at hang time, the ExecuteIndirect argument buffer contents (thread-group counts, count
    buffer) for the in-flight items. Their backing is CPU-readable when it is imported title memory.
  - Then find which producer wrote them, and whether that producer was skipped or mistranslated.

### 12.18 ExecuteIndirect GPU readback and placed-buffer offsets (2026-12-02)

The two indirect items in slow1 used different signatures. The breadcrumb tuple is
`(MaxCommandCount, signature class, 0)`. Class 1 covers draws and class 2 covers mesh
dispatches. The 510 ms item (`12527e9642d4d991`) was a mesh dispatch. The first in-flight
item at the hang (`5e17e686f0db9f84`) was a draw. A draw can overrun the GPU watchdog independently of compute-loop records.

The GDKX ExecuteIndirect reference defines both offsets relative to their own resource,
with the optional count read as a single 32-bit value. The shim adds the alignment shift
returned by `mem_buffer_backing` once to each offset before forwarding. The backend adds
its Vulkan placement offset independently. An earlier CPU sample at offset `0x6d6f590`
was inside a `0xae00000`-byte resource and read mesh arguments `(0, 1, 1)` at record time.
The old CPU-only probe saw no backing changes in the first 8,192 checked commands in
indpeek3. That run stalled at frame 6,864 on a direct draw (`7b3c6d17fa0e01c0`) and then hit
the title watchdog. The GPU can see later changes, including producer writes after
submission.

`VISPOT_INDIRECT_PEEK=1` now copies the first record of each simple command signature and
the optional count directly from the backend resources into readback memory. The GPU
writes a completion marker after the copy. Logs include the PSO, frame, signature type,
stride, resource-relative offsets, placement shifts, and device addresses. Set
`VISPOT_INDIRECT_PEEK_ID=<hex PSO id>` to limit the copies. The probe adds barriers and can
change scheduling. Confirm a fix with an uninstrumented run.

The synthetic Windows backend-VA test also executes a GPU-written dispatch and count
at separate nonzero offsets in two title placements with different alignment shifts.
It checks both producer writes through the CPU mappings and checks the shader output.

The archived `q-ih1.log` in the original checkout predates this readback. It
reached 12,960 presents, but its last work summary at 535 s reported zero
ExecuteIndirect submissions and zero skips. Its earlier signature-creation
logs only establish which signatures were available. That run does not
exercise the indirect calls seen in slow1.

### 12.19 Root cause candidate: GPU-driven compute never ran (ExecuteIndirect skipped for RDNA2 PSOs) (2026-12-02, branch t3/fix-xid109-indirect-hang-4)

- **Finding.** `list_execute_indirect` only forwarded to the backend. When the bound PSO was a
  translated Xbox-native compute PSO (slot 67, list flags `0x3` = `UNTRANSLATED | RDNA2_PSO`),
  `skip_work` skipped the call as "untranslated PSO". Every story-loading log has these skips:
  slow1 and ac2 both pass `indirect skips #8192`, and slow1 passes `#32768`. In indpeek3 they are
  `DISPATCH` (type 2, stride 12, max 1) and `DISPATCH_L2` (type 105, a backend-rejected placeholder
  signature). So every GPU-sized compute pass (culling, compaction, argument and count builders)
  was dropped. Consumers then read stale or partial records, such as counters that are never
  reset or compacted, and argument records left from earlier frames. The hanging draw
  `5e17e686f0db9f84` is a slot-86 `ExecuteIndirect` draw (a slot-57 one would have been skipped).
  Its records are in a 174 MB arena, at offsets above 114 MB. That arena is a GPU-written
  argument pool. This also fits the 12.13-12.17 observations: the culling-family stalls on empty heap-table slots,
  and a near-zero cutscene scene.
- **Fix.** `vkexec.c dispatch_common` now records ExecuteIndirect as `vkCmdDispatchIndirect` on the
  backend argument buffer (`GetVulkanResourceInfo1`). Command `i` reads offset + `i` × stride.
  When there is a count buffer and one command, the dispatch is wrapped in
  `VK_EXT_conditional_rendering`, so it runs only when the count is non-zero. The barrier
  before the dispatch adds `DRAW_INDIRECT` / `INDIRECT_COMMAND_READ`. The Xbox
  `DISPATCH_L2` signature (`D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_L2` = 105) has the same
  12-byte layout and a direct flags word. The placeholder signature keeps `{type, stride, flags}`,
  and the call runs unless the flags request `USE_THREAD_DIMENSIONS` (logged UNIMPL).
  Two cases are still skipped and logged: a count buffer with MaxCommandCount > 1 (no Vulkan
  dispatch-indirect-count), and thread-dimension L2 dispatches.
- **Test.** `tests/win/d3d12_indirect_dispatch` uses a synthetic slot-67 PSO in which each lane
  atomically adds 1. It covers a single command, count 0, count 5 with max 1, two commands at
  stride 16, and DISPATCH_L2. The old build fails 4 of 5 cases with counter 0, and the new build
  passes all 5.
- **Still skipped (known gap).** ExecuteIndirect with a slot-57 native graphics PSO bound
  (flags `0x11`) never resolves its backend pipeline. Only direct draws call
  `native57_prepare_draw`, so indirect draws and mesh dispatches of those PSOs are skipped.
  Run ih3 resolved them. That queued about 12,700 cold mesh-PSO compiles at story loading,
  against 98 in ih2. Presents stalled after 240 s and the picture stayed black for the
  rest of the run. The change was reverted. These PSOs first need the pipeline corpus and
  `vispot precompile` (pipeline-warming.md).
- **Run evidence.**
  - ih2 (fix on, crumbs and peek): the run went through the old hang window, which was frames
    6,233-9,600. Neither the `5e17e686f0db9f84` indirect-draw hang nor the hm4
    `7b3c6d17fa0e01c0` direct-draw hang appeared. The run reached frame 12,560, then hit device
    lost (vkd3d error -4), and the title watchdog AV'd at `game+0x23cf683`.
  - hm4 (master, Xid 109 at frame 6,233 on `draw86 7b3c6d17fa0e01c0`) had at least 16,384
    "untranslated PSO" indirect skips before the hang. It is very likely the same root cause as
    the `5e17` hang: a consumer of GPU-produced data whose producers never ran.
- **New hang after the fix.**
  - The new hang is RDNA2 indirect `694fe11e60e62233` (wave64, 3840 B) reading an argument
    record that was never written, in the `0xae00000` arena:
    - ih2: offset `0x2a46000`, `[0xFFFF0089 0xFFFF008A 0xFFFF008B]`, frame 12,560.
    - ih4: offset `0x2a44580`, `[0xFFFF00A9 ..AA ..AB]`, frame 6,361.
  - The values follow a free-list pattern (`0xFFFF0000 | (i+1)`): a block was handed out but its
    arguments were never written. The other sampled `694fe11e` records read `[0 0 0]`, so they
    are empty dispatches.
  - The chain on that list, in order, is: `07e8dcfdd420edb4` (1143 groups),
    `1d5ef96dc60f41ea` (87), `9da3e6a30ead564b` (23; wave64 prefix-sum allocator, one
    `atomic_add`, stores `(off>>4)|0x80000000` or -1), then the indirect `694fe11e`.
  - The new `indirect peek: ABSURD record` scan flags dispatch records with a dimension above
    65535.
- **Buffer view clamp ruled out.** ih4 ran with `VISPOT_VIEW_CLAMP=0`, which keeps the full SRV
  range past the resource width, and the same free-list garbage appeared. The 65 clamped views
  are all SRVs (no UAVs), so the clamp cannot drop producer writes.
- **Dropped XboxBvhBuilder work (fixed).**
  - ih4 logged more than 1,024 `UNIMPL {ID3D12GraphicsCommandListX(compute)}[80]` (DispatchX)
    and `[148]` (AllocateFromCommandAllocatorX) calls from XboxBvhBuilder.dll on compute lists.
    They start at frame 6,360, and the last batch, `DispatchX(0x31a..0x6a6, 1, 1)`, was
    recorded just before the frame-6,361 hang.
  - The unimplemented trace returned `0x80004001` as the allocation pointer, so the builder
    wrote its per-dispatch constants to a garbage address. All of its BVH dispatches were dropped.
  - Slot 148 now bump-allocates committed title memory per command allocator. The first GPU use
    imports it through `mem_translate_va`, and allocator `Reset` rewinds it. Slot 80 runs as
    Dispatch: its flags are launch and L1 hints, except `USE_THREAD_DIMENSIONS`, which is
    logged and skipped.
  - `tests/win/d3d12_indirect_dispatch` adds `dispatch-x` and `allocate-x` cases.
- **ih5 (slots 80/148 implemented).**
  - Device lost and the watchdog AV hit at frame 6,454, on the same `694fe11e` free-list record.
    `56d744a4394aeb41` (2,1,1) was in flight on a second list.
  - Every XboxBvhBuilder `DispatchX` passes `USE_THREAD_DIMENSIONS` (`0x20`, or `0x8020` with
    W32), and its 53 DXIL compute PSOs stay placeholders on purpose. `dev_create_compute_pso_x`
    does not compile them, because dxil-spirv rejects some of their instructions (roadmap #9).
    The BVH passes therefore still do not run. Slot 148 no longer hands out a garbage pointer.
- **Open lead for the `694fe11e` producer.** The compute work still skipped is:
  - 1,173 `native: unsupported` translator gaps, mostly non-immediate samplers, some partial
    waves, and image-store dmask;
  - 275 sampler-heap compute programs, off by default since bisect bis2/bis3, and enabled by
    `VISPOT_CS_SAMPLER_HEAP=1`;
  - the BVH builder.

  The record writer is most likely among these. A static scan of the producer chain found no
  writer of the args: `9da3e6a3` stores only allocator entries. The next steps are the
  translator coverage work (coverage-3 branch) and a run with `VISPOT_CS_SAMPLER_HEAP=1`.

### 12.20 Integration of coverage-3 and deferred compute; what the `694fe11e` garbage is (2026-12-03, branch t3/fix-xid109-indirect-hang-5)

**Branch.** `t3/fix-xid109-indirect-hang-4` (15ee246) + `origin/t3/int-coverage-3` (12d0b15, emitter
rev 14, sampler-heap compute on by default) + `origin/t3/defer-compute-pipeline-3` (16d1b41,
deferred and niced compute compiles, sharded stores). One conflict of substance:
`list_execute_indirect` now waits for a pending RDNA2 PSO (defer branch), then takes the
hang-4 dispatch-indirect path. `cargo test --workspace`: 0 failures. `tests/win/run.sh`: 29 of 30;
`placeholder_probe` exited rc=2 from the launcher on the worktree's freshly created wineprefix
(its own exits are 0/1); see the run table for the rerun.

**ih2's device loss at frame 12,560 is the same hang.** Its crumb report has one item in flight:
`694fe11e` indirect, `RUNNING (all earlier work done)`, right after `9da3e6a3`, `1d5ef96d` and
`e24ef9a8` completed on the same list, on the `[0xFFFF0089 0xFFFF008A 0xFFFF008B]` record (§12.19).
The vkd3d error -4 lines follow the watchdog's device reset. No second cause.

**The "free-list" values are `694fe11e`'s own append output.** Its epilogue (llvm-mc, gfx1030):
`v4 = (s15 & 0xffff0000) | v0` with v0 the packed local thread id (x in bits 0-9, y from bit 10),
replicated to `v[4:7]` and stored with `buffer_store_format_xyzw` at index
`(alloc << 4 & 0x7fff0) + atomic_add(counter) + lane` (alloc = the `9da3e6a3` allocator entry read
from table +0x00; counter V# from table +0xa0 rewritten to raw/OOB_SELECT 3 in the shader).
`0xFFFF00A9, ..AA, ..AB` (ih4) and `0xFFFF0541..43` (ih5, x = 0x141, y = 1) are consecutive
lanes of such an append. So the argument record was not left unwritten: an append of a
`694fe11e`-family dispatch landed on top of a later dispatch's argument record in the same
transient region of the `0xae00000` arena. Candidates: the per-block append counters at
table +0xa0 are not reset between uses (a dropped reset, so appends overrun their block), or the
two uses of the region overlap in time (missing cross-queue or cross-frame ordering). The record
is otherwise `[0 0 0]` (an empty dispatch) in every peek.

**Not producers.** The unimplemented list slots the title calls near the hang are 75
`SetPixelShaderDepthForceZOrderX`, 101 `DriverHintX` and 142 `OMSetSampleMaskX` (slot names from
the GDKX `D3D12GraphicsCommandList8_Function_Table`, offset by the two IUnknown-adjacent slots the
slot map counts). Forwarded slots map correctly. No queue slot is unimplemented.

**Raw tables in descriptor-heap memory.** `VISPOT_CB_PEEK=694fe11e60e62233` shows its root-0 raw
table at `0x20a8cfb20` holding VIspot view records (`VSDV`), not hardware V#s. `cs_raw_fill`
already resolves them through `desc_rec_id`/`view_get`; the diagnostic now prints the view's slot
words (46d95ca).

**Skipped-work crumbs (abe41de).** With `VISPOT_GPU_CRUMBS=1`, every dropped dispatch, DispatchX,
ExecuteIndirect and draw adds a CPU-only crumb (reason, PSO id or placeholder serial). The hang
report prints the skipped records between the last three executed ones of the stuck list.

**Crumbs make giant compute compiles cold.** Crumbs change the emitted SPIR-V (loop
diagnostics), so no precompiled compute-store entry matches. In h5a the title waited 2,542 s in
104 dispatch waits for cold giant compiles, and every screenshot after 120 s was black (10 KB).
It passed the ih4/ih5 hang frames (6,361 / 6,454) without a hang or ABSURD record, but too slowly
to count. Instrumented runs only reach the hang window once the crumb variants are stored.

### 12.21 Uninstrumented runs after the master merge: no GPU hang; compile walls and host memory (2026-12-03)

Branch `t3/fix-xid109-indirect-hang-5` merged origin/master twice (4776763: host-memory-5 and
audio; 2de3798: run-queue priorities). The textual merge of `vkexec.c` silently dropped
`.module = sm` in the compute pipeline create info and the RDNA2 PSO vtable slots; both were
restored (the PSO now uses master's shared vtable). Synchronous pipeline-store writes use master's
file-mapped `vkx_pipeline_cache_store`; title threads keep the async writer.

| Run | Store | Reached | End | Xid / device lost |
|---|---|---|---|---|
| h5c | cold (926 compute pipelines) | ~4,300 frames in 16 min | stopped by me: 45-58 s inline compiles | none |
| h5e | warm (2,050, copied from the defer worktree) | ~6,600 frames, 352 s | **AV in the xmem stall dump** | none |
| h5g | warm + xmem fix | ~6,480 frames | 600 s without presents (stall-stop): serial 44-84 s cold giant compiles | none |
| h5h | h5g's new entries | ~6,840 frames, 330 s | killed (rc 137): host memory exhausted, NVRM `system_mem.c` OOM, exception inside `vkAllocateMemory` | none |
| h5i | + 1 h precompile (91 giants) | ~6,840 frames | 600 s without presents: 110+ cold giants queued, 60-68 s each | none |
| h5k | + 2 h first-use-order precompile, shared stores (27df901) | ~6,840 frames | 600 s without presents: 176 giants queued, cold ones 54-92 s | none |

**xmem stall-dump crash (6c1353b).** A present gap over 8 s makes `stall_monitor` unwind every
thread from a stack copy. A `vispot_rdna2` frame unwinds from a frame register that held ~0x30,
and `RtlVirtualUnwind` read address 0x68, so the diagnostic killed the title. The walk now
rebases the unwind info's frame register into the copy and stops when it is not a stack address.
h5g hit the same dumps (two at 8 s and 20 s) without a fault.

**What stops runs now.** Not the `694fe11e` hang: none of these runs reported a GPU hang. Around
frame 6,400-6,900 the story streams in many giant RDNA2 compute shaders (500k+ SPIR-V words) that
the store does not have. Each compiles cold for 44-84 s and the bound dispatch waits for it
(ExecuteIndirect must not skip a pending PSO, 12.20). Host memory on this 15.6 GiB machine is the
second limit: the title's RSS reaches 9-13 GiB and available memory falls to 240-700 MiB while giant
compiles run, and h5h died from a driver system-memory allocation failure. Next: precompile the
recorded corpus (`scripts/precompile.sh`) before title runs so the wall disappears, and reduce
compile-time host memory.

**After 27df901** (defer branch up to 98985f2: giants precompiled last in title first-use order;
`store`, `compute-store` and `corpus` shared from the main checkout so every worktree's warming
counts). Every run reaches the same point, about 6,840 frames, where the story asks for ~120-176
giant compute pipelines at once. Each run stores the giants it reached, and the next run meets
giants it never reached before, so the wall moves only slowly. A 2 h precompile finished the small
modules and 105+ giants (77 s mean, three at a time) and still did not cover the burst. Emitter
revision 16 on `t3/defer-compute-pipeline-3` (3c6e8f1: structured loops, ~1,300 dispatch cases ->
~50; giant compiles 96 s -> 28 s) addresses the cost itself, but it changes every compute key, so
adopting it means re-warming the shared store. Until the burst is warm, runs cannot reach frame
10,000 and the `694fe11e` hang window beyond ~6,900 cannot be tested.

`tests/win` `d3d12_residency_gate` failed once with rc 137 in the 07:52 suite. Rerun alone it
printed `PASS` both times; one try still exited 137 after 5 s, so this is an exit-time kill, not
a test failure.

### 12.22 `694fe11e` append counters: no reset is dropped; cross-queue WaitOnMemory released early (2026-12-03, static)

**Who resets the counters.** `694fe11e` appends with `buffer_atomic_add` on table +0xa0, at byte
offset `item * stride`. The item comes from the low 24 bits of its allocation record, and the
stride from `s6 & 0x3ffffff`. It then does `buffer_store_format_xyzw` into table +0x80 at
`(alloc << 4 & 0x7fff0) + old + lane`. When the allocation is -1, it only does the counter add.
Each counter must therefore start every pass at 0, or the appends run past their 16-entry
block. The other shaders that touch the arena do not reset it either:

- `9da3e6a3` allocates the blocks. It does an `atomic_add` on table +0 and stores the allocation
  list at +32, which `694fe11e` reads.
- `1d5ef96d`, `07e8dcfd` and `e24ef9a8` only append (an atomic, then a store) into their raw table.

So the reset comes from the title's command stream, not a shader. All the candidate paths
reach the backend unchanged:

- `ClearUnorderedAccessViewUint` resolves the CPU handle from the title record at call time.
- `CopyBufferRegion` passes through with backing offsets.
- `Write32/64BitValueBottomOfPipeX` writes to GPU memory in queue order.
- Translated dispatches record into the same command buffer behind an ALL_COMMANDS barrier.

The compute list has no unimplemented slots. The direct list's unimplemented slots (75, 101
and 142) cannot write memory. No reset is dropped or reordered within a queue.

**The ordering hole is across queues.** Xbox `WaitOnMemory32/64X` (list slots 73 and 74) was
checked on the CPU at submit and released after `VISPOT_MEMWAIT_MS` (100 ms). In ih5 the
first timeout is at ref `0x1939` (frame 6,457), just after the hang at 6,454, and the waited
word reads 0. Its producer is `Write64BitValueBottomOfPipeX` #1 (flags 0, va `0x4e6fae8`,
value `0x1939`). Thread `01cc` recorded it before the wait timed out, but the producer list
was submitted on another queue after the waiting list. h5a times out the same way at
`0x1afa` (frame 6,906). Each release let a consumer pass run before its producer. In this
family, the producer is the pass that resets or fills the arena region, so the consumer's
appends meet stale counters. That matches the append output found on top of argument records
in 12.20. On the console the wait holds the GPU queue, and nothing is released.

**Fix (fence.c).**

- Every address a list writes with `Write32/64BitValueBottomOfPipeX` (flags 0) gets a backend
  `ID3D12Fence`. After each submission, the queue signals that fence with the highest value
  its lists wrote. The signal sits in queue order after those lists.
- An unmet `>=` or `>` wait becomes `ID3D12CommandQueue::Wait(fence, need)` on the waiting
  queue. This is D3D12 wait-before-signal, so only that queue stalls. It applies only when
  `need` is already signalled or an unsubmitted list (one not Reset) will write it, so no
  queue waits on a value that nothing will signal.
- Waits that a list in the same batch satisfies keep the CPU check, as does any other
  comparison, because queue order already covers them and a GPU wait would deadlock.
- Waits on values no producer is known for also keep the old bounded CPU check.
- New test `tests/win/d3d12_memory_wait`: a consumer submitted on queue 2 before its producer
  on queue 1 must not run for 300 ms, then must run once the producer does. It also covers the
  same-batch and already-met cases. On the previous DLL it fails (`memory wait timed out`, then
  B = 1 before the producer ran); with the fix it passes, and the full `tests/win` suite passes
  33/33. A same-batch wait still costs one 100 ms CPU timeout before the batch is submitted
  (queue order makes it correct), as before. Title validation waits for emitter revision 16
  (12.21).

**`d3d12_residency_gate` rc 137 at exit (tests/win/run.sh).** Nothing inside the test kills it.
An `LD_PRELOAD` `kill()` logger showed the sequence:

1. After `main` returns and the last Windows thread ends, the Unix process runs its `atexit`
   handlers.
2. The NVIDIA Vulkan ICD loads `libEGL_nvidia`, and its exit handler tears down GPU state.
   Under Wine that takes about 100 ms, sometimes more than 0.5 s.
3. If the process is still alive by then, wineserver SIGKILLs it, and the test exits 137
   after printing PASS.

The test fence waits, the launcher's 90 s timeout and the test code are not involved. A mingw
program that returns 3 under the same preload delay reports 137 when started directly and 3
through `start /wait`. Disabling NVIDIA EGL (`__EGL_VENDOR_LIBRARY_FILENAMES`) also breaks the
Vulkan ICD. The suite therefore runs every test as `start /d . /wait /b /unix`, which returns
the code the program passed to `ExitProcess`, crash codes included. `/d .` keeps
`.cache/run` as the working directory, which `xgameruntime` uses to find the repo (7b22838).

### 12.23 integration-1: GPU memory waits deadlocked five queues; crumb readback crash (2026-12-03)

Branch `t3/integration-1` merges master 20a0bcc, `t3/host-memory-6` 3367b78 (heap-budget
admission with sysmem fallback, fenced compute pipeline release) and this branch (f709214). The
defer branch 0f090d9 adds no new content. vkd3d-proton was rebuilt with the 3367b78 patch. Both
runs were 1,800 s warm quality runs with `VISPOT_GPU_CRUMBS=1`, as systemd user units, with
DWARF in `d3d12_xs.dll` and `vispot_rdna2.dll`.

| Run | Reached | End | Xid | NVRM OOM | Peak VRAM / RSS / swap (MiB) |
|---|---|---|---|---|---|
| int1 | ~6,240 presents, 370 s | AV in `d3d12core` `CopyBufferRegion` from `vkx_crumb_indirect` | none | 0 | 5,857 / 11,795 / 5,208 |
| int1b | 6,480 presents, ~400 s | presents stop; title watchdog writes to NULL at `game+0x23cf683` after ~40 s | none | 0 (one `NV_ERR_NO_MEMORY` check at the end) | 5,857 / 11,395 / 8,136 |

**int1: crumbs without the indirect readback.** `vkx_crumb_indirect` copies ExecuteIndirect
arguments into the readback buffer that only `VISPOT_INDIRECT_PEEK=1` creates. The direct
ExecuteIndirect path checked for it; the RDNA2 dispatch path (12.19) did not. Fixed in c0a816b.
`d3d12_indirect_dispatch` now also runs with crumbs on: rc 5 before the fix, PASS after.

**int1b: the WaitOnMemory GPU waits (12.22) deadlocked.** Every wait before frame 0x1965 was
already met at submit. The first two unmet waits, `[0x4e6fae8]` and `[0x4e6faf8]` >= 0x1965,
became backend queue waits, and no present followed. In the stall dumps, five vkd3d-proton
submission workers sit in `d3d12_command_queue_submission_worker_main` +0xa9d: the
wait-before-signal loop on a fence's pending value. The title's watchdog thread (0130, sleeping
in `hook_sleep`) then crashed the title on purpose at `game+0x23cf683`. The same address is
recorded after the device loss in section 13.

The cause is where the wait sits. On the console, a `WaitOnMemory` blocks only the commands after
it in its list. d3d12_xs puts it before the whole `ExecuteCommandLists` batch. If the list, or an
earlier list in the batch, writes a progress value with `Write32/64BitValueBottomOfPipeX` before
the wait, and the producer's queue waits for that value, both queues block forever. The title's
pass handshake has this shape, and a CPU check with a timeout only ever hid it.

**Fix.**

- A wait becomes a GPU wait only when nothing earlier in its batch writes a value: no earlier
  list in the batch, and no write recorded earlier in the same list. Any other wait keeps the
  bounded CPU check. Those waits are still released early, as before 12.22, but they never
  deadlock.
- A guard thread signals the fence from the CPU and logs it when a GPU wait is still unmet after
  `VISPOT_MEMWAIT_GPU_MS` (2,000 ms). This bounds any dependency the translation cannot see, such
  as a producer recorded but never submitted.
- The wait and timeout logs now give the list index in the batch and the number of writes
  recorded before the wait.
- `d3d12_memory_wait` adds two cases:
  - `handshake`: the previous DLL never drained the queues; the fix drains them in 113 ms.
  - `guard`: an unsubmitted producer's wait is released after about 2 s.

**Memory.** The VRAM budget fell from 5,707 MiB to 3,198 MiB during the run, and usage sat at the
budget. The sysmem fallback then put 3.5-4.2 GiB in the system heap. Host available memory was
0.6-1.1 GiB with 7-8 GiB of swap in use. Two host-memory imports failed with `E_OUTOFMEMORY` and
fell back to tight ranges. No NVRM OOM was logged, so VRAM is no longer the limit; host memory is.

**int1c and int1d (cd46edb).**

| Run | Setting | Reached | End | Peak VRAM / RSS / swap (MiB) |
|---|---|---|---|---|
| int1c | defaults | 6,480 presents, ~435 s | presents stop, title watchdog | 5,857 / 11,906 / 7,275 |
| int1d | `VISPOT_CS_BACKGROUND_BUDGET=0` | 6,360 presents, ~439 s | presents stop, title watchdog (`game+0x2215c35`) | 5,857 / 10,416 / 11,497 |

Neither run had an Xid or an NVRM OOM.

- In int1c, background compute creation (c9e4a4b) paused at log line 3,010 and never resumed. The
  queue held 1,557 jobs at 382 s, against an empty queue by 205 s in e17warm. Producer lists
  were recorded behind about 240 dispatch waits of 100-200 ms each. The 0x198a GPU waits were met
  after more than 20 s, and the guard released the 0x198b waits after 2 s.
- In int1d, with the pause disabled, the queue was empty by 389 s, and no vkd3d queue sat in a
  fence wait. The stall was host thrashing: the title's submit thread was inside the NVIDIA
  driver (`CreateCommandList`, called from `tex_execute` uploads), with 0.2-0.8 GiB available and
  10-11.5 GiB of swap in use.
- The local heap budget starts at 5.7 GiB and falls to the process's own usage, about 3.16 GiB,
  while nvidia-smi reports 5,857 MiB. About 2.6 GiB of VRAM therefore sits outside the Vulkan
  heaps. Pipelines and other driver objects are a plausible owner, but this is not measured. The
  sysmem fallback then moves 4-7 GiB into pinned host memory.
- **Green intro frame.** The 60 s shot (the intro video, between the account picker and the
  brightness screen) is solid green, which is a YUV frame with zero planes. It appears in
  m20warm2, int1, int1c and int1d, but not in e17warm (black). So it came with the master
  20a0bcc merge. It remains with `VISPOT_XMEM_PUNCH=0` and with `VISPOT_CS_BACKGROUND_BUDGET=0`.
  The remaining candidates are the 23 commits in `856f29b..0f090d9` (allocator trim, mapping
  tags, PSO detection).

### 12.24 The 2.6 GiB outside Vulkan's accounting: per-thread code tables (2026-12-03, dd21262)

**Measurement.** `vispot_precompile.exe probe N KEEP` (`VispotPipelineProbe`) creates every
warm corpus compute pipeline headlessly from the pipeline store. With `KEEP=1` it holds them;
with `KEEP=0` it destroys each one after creation. It logs local heap usage and budget at
milestones, and `target/tmp/probe-vram.sh` samples nvidia-smi alongside. With
`VISPOT_PROBE_IDS=<hex,...>` it creates only the listed pipelines, 2.5 s apart.

| Probe | Pipelines | nvidia-smi peak (MiB) | Local heapUsage (MiB) | Budget after (MiB) |
|---|---:|---:|---:|---:|
| Rev 17, held | 2,611 | 4,259 | 1,553 | 3,151 |
| Rev 17, 11 candidates, destroyed | 11 | 151 -> 2,643 at `3ab0f7e7cac705a8` | 33 | 3,247 |
| dd21262, held | 2,641 | 1,909 | 1,553 | 5,501 |
| dd21262, destroyed | 2,641 | 384 | 33 | 5,506 |

- Held pipelines are inside the accounting: about 0.6 MiB each, 1.55 GiB for the whole corpus.
- The step outside it was one pipeline, `3ab0f7e7cac705a8`. Its +2.47 GiB stayed after the
  pipeline was destroyed, for the life of the device. The rev 17 full-corpus destroyed run showed
  the same single step; its sample file was overwritten, so it is not in the table.

**Cause.** A program with `s_getpc_b64` reads constant tables placed after its code, so the
emitter embedded the whole code image as a `Private` u32 array with an initializer.
- For `3ab0f7e7cac705a8` the image is 20,768 words (83,072 B). Its tables are only the last
  328 B, at `pc + literal` of both `s_getpc_b64` sites.
- NVIDIA places such an array in per-thread local memory. It sizes that memory for every
  resident thread (83 KB x ~30k threads ≈ 2.47 GiB), allocates it at pipeline creation and
  never returns it.
- In the title this is the 2.6 GiB that collapsed the budget (12.23). The collapse drove the
  sysmem fallback into pinned host memory, and from there into swap.

**Fix (vispot-rdna2).**
- `spirv::code_table_floor` returns `min(pc + literal) & !3` when every `s_getpc_b64 s[n:n+1]`
  is followed within 16 instructions by `s_add_u32 sn, sn, literal`, with no branch and nothing
  else reading or writing the pair before it. Otherwise it returns 0, the whole image.
- Only the image from that floor onward is embedded. Code-window reads below the floor return 0,
  as reads past the end already did.
- In the corpus, 126 of 2,713 records have `s_getpc_b64`. Before the fix they embedded
  4.10 MB in total; after it, 1.14 MB, of which only the five fallback programs take more than
  2.8 KB (139-239 KB each).
- Those five are the long-branch programs (`s_getpc_b64` feeding `s_setpc_b64`). All are BVH
  ray-tracing shaders, still untranslatable (`image_bvh_intersect_ray`), so none is ever
  created. When BVH support lands, branch-target `s_getpc_b64` sites must be excluded from the
  floor too, or these will allocate up to 7 GiB of local memory.
- No other emitter array is large: `fmt_table` is 512 B, and registers are scalar `Function`
  variables.
- `EMITTER_REVISION` stays at 17. The SPIR-V cache key gains `-ct1` for `s_getpc_b64` programs
  only, and the compute pipeline store hashes the SPIR-V. So only those programs went cold:
  `vispot precompile` rewarmed 108 of them in 129 s, and none failed.
- Tests: the gpu_ops case `s_getpc_b64 code table tail` passes on the reference, the interpreter
  and the GPU (wave32 and wave64). `code_table_embeds_tail_only_when_every_getpc_adds_a_literal`
  passes.

**Re-create cost from a warm `VkPipelineCache`.**
- Mean 0.5 ms per pipeline.
- Giants (742): mean 47 ms, max 65 ms.
- Before the fix, giants were up to 113 ms in held mode.

A bounded LRU of `VkPipeline`s over the warm store is therefore viable. It is not added: after
the fix, all held pipelines cost 1.55 GiB inside the budget. Keep it in reserve in case the
title's working set still presses the local heap.

**Background compute pause (c9e4a4b, owned by host-memory).** The pause started at
`heapUsage >= budget - budget/16`, which is exactly the vkd3d allocator's own device-local
admission line. With the sysmem fallback the allocator keeps the heap there, so a pause that
ended only below that line never ended (int1c). The minimal change:
- the pause ends below `budget - budget/8` (hysteresis);
- while it lasts, one queued job still runs every 500 ms (about 0.6 MiB of pipeline memory
  each), so warming completes instead of turning into urgent compiles on first use;
- the resume log gives the pause length and the number of trickled jobs;
- `VISPOT_CS_BACKGROUND_BUDGET=0` still disables the pause.

**Sysmem fallback cap (vkd3d-proton patch, new `memory.c` section).**
- An allocation from a non-device-local heap must leave host `MemAvailable`
  (`GlobalMemoryStatusEx`) above a reserve: `VISPOT_SYSMEM_RESERVE_MIB`, default physical/8.
- When the host has no room, a device-local allocation may use the driver reserve (budget/16)
  rather than spill. Only after that is an allocation declined.
- The first decline is logged.
- Our own caches are not yet evicted under host pressure. The compile admission in
  `pso_stream.c` already keeps compiles above its own floor, and the remaining large owner (the
  CPU-sourced texture copies, about 1.9-2.4 GiB, 13) is device-local.

**Title runs (1,800 s warm, `VISPOT_GPU_CRUMBS=1`, systemd units).**

| Run | Build | Reached | End | Peak VRAM / RSS / swap, min MemAvailable (MiB) | NVRM OOM |
|---|---|---|---|---|---|
| int1e | dd21262 | 6,360 presents, ~290 s | 375 `CreatePlacedResourceX` `E_OUTOFMEMORY`, then AV at `game+0xf7d27b` (null resource) | 5,857 / 10,066 / 4,281, 1,706 | 0 |
| int1f | 7a562e4 | 6,600 presents; presents trickle until the watchdog at `game+0x23cf683` (~750 s) | host thrash | 5,857 / 9,983 / 10,997, 290 | 16 (`pool_alloc.c`) |

Neither run had an Xid. Neither beat e17warm (11,400 presents), so the pass bar is not met.

- **The fix works in the title.** The local heap now holds the title: usage and budget are
  5,567 MiB, against 3,198 MiB before. The gap to nvidia-smi (5,857 MiB) is about 290 MiB,
  down from 2.6 GiB.
- **The freed VRAM fills at once.** The local heap again sits at its budget, and the sysmem
  fallback still grows: 2.1 GiB at 290 s in int1e; 5.8-6.0 GiB in int1f, of which about 2 GiB
  are host imports.
- **int1e: the first cap was wrong.** MemAvailable sat at 1.7-1.9 GiB, under the physical/8
  reserve (1.96 GiB). The cap declined the fallback, and the title read through the null
  resource. A failed allocation crashes the title. The reserve is now only a preference
  (7a562e4), in this order:
  1. device-local within `budget - budget/16`;
  2. system memory with host room;
  3. device-local within the full budget;
  4. system memory anyway.
  The default reserve is now physical/16. Declines are logged as `err:vkd3d-proton ... Host
  memory`; int1f logged 8.
- **int1f: the title's total demand does not fit.** Local heap (5.6 GiB), spill (3.8 GiB),
  imports (2 GiB) and title RSS (8-10 GiB) exceed 6 GiB of VRAM plus 15.6 GiB of RAM. Swap
  reached 11 GiB, and presents slowed until the watchdog fired. e17warm also reached 10.7 GiB
  of swap, but got further.
- The background pause started once (line 382,632), late in the run, so the pause change was
  not the limit here.
- **What is left of ours in VRAM.**
  - 2,689 live compute pipelines, about 1.2 GiB by the cache-blob proxy and 1.55 GiB by the
    probe.
  - CPU-sourced texture device copies, 1.1-2.4 GiB.
  A bounded pipeline LRU over the warm store is the next lever: re-creating costs 0.5 ms on
  average and at most 65 ms for giants. It needs the native code kept or re-read from the corpus,
  and destruction fenced against in-flight submissions (`pso_submission`).

### 12.25 Pipeline LRU, texture provenance and the 6,400-present wall (2026-12-03, 5746ced, bce5398)

**Pipeline LRU (5746ced).**
- How it works:
  - Owners count recorded-list and in-flight-submission uses. Followers bind through their owner.
  - Once a second, while the local heap is within budget/8 of its budget, a sweeper destroys
    unused pipelines that have been idle for at least 5 s, oldest first. It stops when the
    resident estimate fits budget/16.
  - The next dispatch re-creates the pipeline under a per-owner lock, from its corpus record
    and the warm store, against the owner's existing layout and sampler set.
- tests/win `d3d12_compute_lru` covers three cases: a recorded pipeline is not evicted; an
  in-flight one is not evicted; a completed one is evicted, then re-created and dispatched.
  36/36 pass.
- In int1g it evicted 2,152 pipelines (1,021 MiB by the blob proxy) and kept about 345 MiB
  resident. It re-created 545, with no failures, at a mean of 53 ms and a max of 344 ms. That
  is slower than headless (0.5 / 65 ms) because of host contention.
- Peak VRAM fell from 5,857 to 5,632 MiB, and the run had no NVRM OOM.

**CPU-sourced texture provenance** (bce5398, last int1g sample: textures, MiB):

| Class | Textures | Title VA | Distinct physical | Backend |
|---|---:|---:|---:|---:|
| never uploaded | 6,793 | 6,672 | 830 | 6,789 (reserved, mostly unbound) |
| unchanged since upload | 22,409 | 1,117 | 620 | 2,245 |
| changed by storage only | 1,350 | 169 | 51 | 201 |
| changed by CPU | 6,862 | 104 | 51 | 500 |
| GPU-written | 1 | 1 | 1 | 1 |

- Host source pages the CPU never rewrote after upload total about 670 MiB (620 unchanged plus
  51 changed by storage only).
- That is the ceiling for any source dedup. Title-memory reclaim (texture-residency.md,
  `VISPOT_TEX_RECLAIM=1`) already implements it exactly: write-protect every alias, discard,
  restore on touch. It freed 45-79 MiB at about 3.9 ms per present (alignment, overlap and
  import rejects). It is not worth a new implementation.
- The duplicated owner is device-side: 22,060 images under 16 KiB take 1,387 MiB of backend
  memory, about 64 KiB each, which is allocation padding.
- Packing small textures at 4 KiB granularity, an idea from Darner (GPL-3.0, read as a
  reference only; it reports "about 800 MB less"), would return about 1 GiB of device memory.
  That is the largest remaining lever on our side.

**The wall.** Every integration-1 run ends at 6,240-6,600 presents (about 400 s):

| Run | Presents |
|---|---:|
| int1 | 6,240 |
| int1b | 6,480 |
| int1c | 6,480 |
| int1d | 6,360 |
| int1e | 6,360 |
| int1f | 6,600 |
| int1g | 6,360 |

- int1g did not thrash: swap held at about 5 GiB, with 0.6-1.9 GiB available.
- At the end, the render thread 0154 spent more than 20 s inside the NVIDIA driver:
  `queue_execute` -> `tex_execute` -> `stage_texture` (texture_upload.c:1529) ->
  `CreateCommittedResource` (UPLOAD staging buffer) -> vkd3d -> winevulkan. The title watchdog
  then fired (`game+0x23cf683`).
- int1d ended the same way. A staging-buffer allocation that blocks in the driver for that long
  at the story-loading upload burst is the next thing to bisect against e17warm (11,400
  presents). Candidates: the vkd3d heap-admission patch (sysmem fallback for UPLOAD heaps), and
  per-batch staging allocation instead of a reused ring.

## 13. Host memory and the story-cutscene object fault

### Fault provenance

REA/Ghidra confirms that the call at `game+0x4efc9f4` invokes the
title-side lookup at `game+0x4efca30`. The caller at `game+0x4f8850b` passes
the global table manager and an ID loaded from its input at +4. The lookup
selects between arrays at manager offsets +0x10 and +0x20, then indexes the
selected array with the upper 16 bits of the ID, minus 1000 for the second
array. For ac2 ID `0x062002d6`, this selects entry 568 of the second array.
The two writes to the global manager pointer found by REA initialize it
from a title allocator at startup and clear it at teardown.

The lookup returned the nonzero pointer `0x21b10760` in RAX. The next
instruction loaded RCX from the first qword of that object, then faulted on
the virtual method fetch at `[RCX+0x78]`. RCX was zero. The object address is
inside the 1,162 MiB private Onion allocation recorded in §11. This
allocation uses ordinary committed memory, so an xmem physical page
remap cannot directly replace its backing. The lookup calls no shim or
allocator. The operation that left the object's first qword zero remains
unknown. NVIDIA import failures in this run
included addresses inside PE images, which are evidence of bad candidate
addresses as well as memory pressure.

### Host memory baseline

MiB. RSS components are sampled at each run's peak RSS. Import and device
figures come from the last ledger sample and may overlap resident pages.
They cannot be added to process RSS. The historical hm0 capture is from an
earlier session and stopped before the comparable ac2 cutscene workload.

| Metric | ac2, cutscene entry | hm0, earlier diagnostic |
|---|---:|---:|
| Peak process RSS | 10,395 | 8,051 |
| Lowest system MemAvailable with title present | 638 | 1,711 |
| Anonymous RSS at peak | 3,554 | 6,058 |
| File RSS at peak | 443 | 443 |
| Shared RSS at peak, including xmem views | 6,368 | 1,551 |
| NVIDIA host import span | 3,332 | 1,121 |
| CPU-source texture device copies | 2,415 | 1,096 |
| Tile pools | 512 | 192 |
| Staging at last ledger sample | 1 | 0 |
| Outcome | ~6,800 frames, object fault | Story loading, no comparable fault sample |

The xmem mappings can count multiple times in shared RSS. The new sampler
records proportional shared and anonymous RSS, swap, and
locked memory from `smaps_rollup`. Vulkan host-import bytes are tracked
separately because DMA pins need not appear in the kernel's Locked field.
The aggregate anonymous RSS includes title heap, Wine, Vulkan driver and
compile allocations. These totals do not resolve owners within anonymous
RSS. The allocation trace attributes PE virtual allocations to call sites,
and stall stacks separate compilation from submission and streaming stalls.

ac2 reached the cutscene by audio and submission telemetry. The
360-second capture was a flat green main image with a black border. It
does not verify correct cutscene rendering.

### Lossless memory changes under test

- Compute pipelines use short-lived Vulkan caches seeded from individual disk
  entries. They avoid loading the old 1.6 GiB monolithic cache into the driver.
  Entries are keyed by the shader and pipeline settings and checked against
  the Vulkan cache header. Cache load, compilation and save share the giant
  compile admission window.
- Xbox PSO wrappers share immutable vtables and per-class call counters.
  Official XG computers with identical resource descriptions share one live
  layout object. Zero remaining users removes an XG entry.
- Physical chunk imports stop at the current contiguous physical run's
  boundaries. The default 2 MiB import window and ordinary committed memory
  support are preserved. PE image spans are refused.
- The opt-in allocation tracer reports process commit failures. The fault
  logger reports the containing allocation for non-null registers without
  dereferencing the suspected object a second time.

The historical hm0 allocation trace near 450 s reported title allocations of
1,277 MiB and 1,162 MiB through xmem, and at least 310 MiB in two large
official-XG call stacks. Those are virtual allocation sizes. A nearby
`smaps` snapshot at 414 s attributed 538 MiB of RSS to the sampled Onion
region, 371 MiB to the sampled Garlic region, and 1,093 MiB to the process
brk heap. Anonymous arena mappings and driver compilation allocations
remain mixed at that layer.

`cargo test --workspace` passed 98 tests (15 ignored).
`tests/win/run.sh` passed all 29 tests, including import placement, stale
placement, texture residency and presentation.

The continued branch counts resident shmem backing once per xmem chunk with
`mincore`, even when pages are resident only through an alias. This measures
populated backing, including any resident pages in the chunk's free pool.
Allocated pages and deferred frees remain separate counters. The Windows
physical-page test checks that adding an alias leaves the resident-byte
count unchanged.

Compute cache reads now map their input file, and Vulkan writes the save
blob directly to a temporary file mapping before atomic replacement. This
removes the heap buffer for each cached pipeline. Both giant compute and mesh
compiles acquire their compile slot before checking available RAM, so jobs
queued for a slot cannot enter the compiler on an earlier RAM measurement.
These changes preserve the pipeline and shader inputs.

### Run hm3 and the host import ledger limit

`VISPOT_GPU_CRUMBS=1 scripts/quality-run.sh hm3 1200 60` ran at
`6319a87`. It reused the local shader and driver caches and populated the new
per-compute cache on demand. It passed Legal Notices and reached cutscene
entry by the same two DSP activations as ac2. The captures during story
loading and cutscene entry remained dark. Its last periodic present count
was 20,880, including the extra cold-cache loading presents. The process
exited at about 1,094 s with an AV at `game+0xfe544e`, reading 0x10, in the
title's BVH batch preparation. The original `game+0x4efca01` fault did not
appear in this run.

The faulting thread logged five rejected `CreatePlacedResourceX` attempts
for the same 8-byte buffer immediately before the fault. The ledger had
reached its fixed 4,096-entry capacity at 2,180 MiB of imports, and placement
returned `E_OUTOFMEMORY` without asking the driver. This is a shim failure
independent of the host-memory budget. Smaller physical import spans made
the old entry limit reachable with fewer pinned bytes. The ledger now
grows on demand while holding its existing lock, and budget checks use an
atomic imported-byte total. The Windows regression places 4,097 buffers
on distinct physical pages and checks GPU readback from both ends.

| Owner or metric (MiB) | ac2 | hm3 |
|---|---:|---:|
| Title process peak sampled RSS | 10,395 | 10,923 |
| System minimum MemAvailable while title present | 638 | 1,039 |
| Title ordinary xmem arena PSS near peak, sampled mappings | unavailable | 502 |
| Title xmem physical backing resident, final ledger | unavailable | 3,181 |
| Title xmem physical allocated, final ledger | unavailable | 4,712 |
| NVIDIA host import spans, final ledger | 3,332 | 2,180 |
| CPU-source texture device copies, final ledger | 2,415 | 2,420 |
| Tile pools, final ledger | 512 | 960 |
| Device-local spill estimate, final ledger | 383 | 256 |
| Staging allocations, final ledger | 1 | 20 |
| Shader compilation | mixed anonymous RSS | mixed anonymous RSS |
| Wine image mappings PSS near peak, as seen in the title | unavailable | 2.2 |

The title arena PSS covers VMAs contained in logged ordinary xmem allocations.
Wine image PSS counts mapped Wine modules. Other title allocations, Wine heap
and stack pages, and anonymous compiler/driver allocations are mixed and
cannot be attributed separately from these samples. Imports, device
allocations, PSS and RSS overlap or describe different kinds of memory. At
the hm3 RSS peak near 1,062 s, `smaps_rollup` reported 10,545 MiB RSS,
8,439 MiB PSS, and 8,392 MiB of per-process swap accounting. The cold run
also reached 8,216 MiB anonymous RSS at 290 s during compilation while
system-wide GPU memory was 656 MiB. It saved 112 MiB of compute cache blobs.

The old sampler emitted a 15,228 MiB RSS outlier during Wine's crash
handoff while reporting only 9,837 MiB across its three RSS components.
The table uses the highest consistent sample. Future samples take RSS
and its components from one status read for the oldest title PID.
The kernel logged zero NVIDIA out-of-memory events in hm3.

Workspace tests at `6319a87` passed 98 tests with 15 ignored. The Windows
suite at that revision passed 29/29, including xmem residency across
aliases. The run itself wrote its metrics and exited on the fault. The
shell's Python lacked NumPy, so the quality report was regenerated with
the system Python.

### Run hm5-ledger

`VISPOT_GPU_CRUMBS=1 scripts/quality-run.sh hm5-ledger 1500 60` used
the same backend DLLs as hm4 and a local snapshot of its warm caches.
It reached both cutscene DSP activations and produced a dark capture at
360 s. At about 392 s the title faulted at `game+0x75970e`. The log
contains zero `CreatePlacedResourceX` failures and no NVIDIA Xid. The
last periodic ledger recorded 4,050 imports (2,221 MiB), so this run
did not independently verify crossing 4,096 in game. Hm4 recorded 4,124
imports and no placement failures before its Xid.

At cutscene entry, xmem reported 4,712 MiB of allocated physical pages
and 3,603 MiB resident. The D3D12 ledger reported 2,412 MiB of CPU-source
texture images and zero live staging. The images are device allocations.
A nearby `smaps` snapshot reported about 5,070 MiB RSS / 2,924 MiB PSS for
shared section mappings, 2,877 MiB of unnamed mappings, and 596 MiB in
the Linux brk heap. Shared section mappings include xmem aliases.
The unnamed mappings mix title, Wine and driver allocations.
Peak sampled `smaps_rollup` RSS was 9,066 MiB with 5,097 MiB of swap at the
same sample. The fault at `game+0x4efca01` did not recur.

### Import-growth regression teardown

The 4,097 physical-import regression read back both endpoints correctly,
then exited with status 137. The failure reproduced in 2.9 s with a 90 s
launcher timeout. Releasing the command list, allocator, queue, fence,
readback buffer and device reference still reproduced status 137, under
both executable names tested. The shim's cache still owned all the
imported heaps when Wine exited.

The regression now drains the queue, releases its objects, and releases
the cached heaps before reporting success. The same-name diagnostic
exited with status zero in 2.3 s with explicit heap release. The exact
source of the exit signal inside process teardown remains unconfirmed.

### Run hm5-memory

This follow-up used the same backend as hm5-ledger, mapped pipeline
cache blobs, released translated SPIR-V immediately after creating the
Vulkan shader module, and ran with `VISPOT_IMPORT_GRANULE=262144` in
place of the 2 MiB default. These changes preserve pipeline keys,
shader inputs and rendering settings. The two runs share warm cache
lineage. They do not isolate the shader changes from import sizing or
from the additional cache entries written by the first run.

| Near cutscene entry, MiB | hm5-ledger | hm5-memory |
|---|---:|---:|
| RSS at 392 s, smaps rollup | 9,066 | 7,787 |
| PSS at 392 s, smaps rollup | 6,885 | 5,698 |
| Swap at 392 s, smaps rollup | 5,097 | 4,216 |
| Host-import span, nearby ledger | 2,221 | 1,676 |
| Number of host imports | 4,050 | 6,252 |

The smaller granule reduced the reported span by 545 MiB while
increasing the heap count by 2,202. The comparison uses one sample near
the same workload milestone in each run. The spans count imported
bytes, which can overlap title RSS and xmem resident backing.

The final ledger at cutscene entry showed 6,383 imports (1,696 MiB)
and zero placement failures. Xmem reported 4,712 MiB allocated and
4,238 MiB resident. The device ledger showed 2,482 MiB of CPU-source
texture images and a live staging allocation below 1 MiB. These data
do not show a staging leak or identify which CPU texture pages can
safely be discarded. The 256 KiB granule remains a run-time override.

The 420 s capture was dark. Xid 109 stopped the run around 449 s, and
the log recorded a different CPU fault (`game+0x23cf683`) after the
device-loss report. The `game+0x4efca01` fault did not recur in either
follow-up. Post-cutscene rendering remains unverified. The default
backend in these measurements lacked the graphics cache-store marker.

`cargo test --offline` passed 98 tests (15 ignored). The full Windows
suite passed 30/30, including the explicit import-growth teardown.

### Host-memory-6 fault provenance

REA confirmed that the instruction at `game+0x75970e` reads slot 1
of a vtable. Its caller uses the worker's TLS flags to select an index
in a title-managed object table. The slot returned the object at
`0x211d18f0`. Its first qword was `0x1ff00ff01ff0004`. The resulting
noncanonical read address explains Wine's `0xffffffffffffffff` exception
address. The title populates this manager at `game+0x35ddb10` with two
objects constructed by `game+0x557b5f0`. That constructor writes the
title-image vtable as the first field before allocating and initializing
the objects' working buffers. The expected vtable comes from title code.

The older `game+0x4efca01` fault reached the same kind of virtual call
through a different table and had a zero vtable pointer. Both objects
occupied the private Onion allocation. Each historical log shows a
GPU-writable implicit D3D12 buffer whose range covered the faulting object.

| Run | Object VA | Implicit buffer base and size | VA that triggered lookup |
|---|---:|---:|---:|
| hm5-ledger | `0x211d18f0` | `0x20e00000` + 4 MiB | `0x211e4000` |
| ac2 | `0x21b10760` | `0x21a00000` + 2 MiB | `0x21b1de80` |

GDKX documents the recorded `0x22004` allocation protection as CPU
read/write and coherent GPU read/write. The implicit resource therefore
gives the GPU a path to both object addresses. The historical logs do
not attribute a write to either object or establish that the table entries
pointed to the intended objects at the time of the faults. A shared fault
cause remains unconfirmed.

### Host-memory-6 validation

Deferred mesh jobs now use read-only corpus mappings when their shader bytes
match the request. The job keeps the current pipeline descriptor and falls
back to a private copy if it cannot validate a mapping. The queue also
captures the values it logs before publishing a job to workers. At 193 s
in hm6-retry, the queue held 11,704 jobs with 117.9 MiB of file-backed shader
inputs and 0.0 MiB of private shader inputs at the logged precision.

Both host-memory-6 title runs used the 256 KiB import override and warm cache
snapshots. The first run reached the cutscene and later stopped on Xid 109,
but its memory sampler stopped after 53 s. The retry bounded the external
sampling probes and captured samples through cutscene entry.

| MiB, near cutscene entry | hm5-ledger (392 s) | hm5-memory (392 s) | hm6-retry (393 s) |
|---|---:|---:|---:|
| Title RSS, smaps rollup | 9,066 | 7,787 | 9,525 |
| Title PSS, smaps rollup | 6,885 | 5,698 | 7,470 |
| Title swap, smaps rollup | 5,097 | 4,216 | 5,030 |

Hm6-retry reported 0 MiB process swap at 196 s and 5,030 MiB at 393 s.
System swap used rose from 1,210 to 5,882 MiB over the same interval. The
runs differ in compiler progress and cache contents, so the process totals
do not isolate the queue change. The queue telemetry confirms the private
copy reduction, while process RSS and swap exceed the hm5-memory sample.
The no-swap-growth target remains open.

Near cutscene entry the device ledger recorded about 2.4 GiB of CPU-source
texture images on the device and about 4 GiB of resident xmem backing.
Staging rose and fell over the run. Those figures do not establish that
the title's CPU pages can be dropped or that staging leaked. A later
mapping sample attributed most proportional swap to unnamed pages, with
another 661 MiB attributed to the brk heap. The unnamed pages include
title, Wine and driver allocations.

The retry passed both cutscene DSP activations and then stopped on NVIDIA
Xid 109 near GPU breadcrumb frame 6,923. Neither hm6 run logged either of
the two historical access violations before the GPU hang. The retry's peak
rollup RSS was 9,827 MiB and its peak rollup swap was 7,712 MiB. The quality
report flagged black captures, and the title log recorded work skipped while
graphics pipelines compiled. The report's stability row does not count this
Xid-triggered termination. Post-cutscene rendering and visual parity remain
unverified.

The Rust suite passed 98 tests with 15 ignored. The Windows suite passed
all 31 tests after initializing the private Wine prefix's console profile.

### Host-memory-6 cutscene A/B after the GPU queue merge

Both runs used `56834aa`, the same 256 KiB import granule, and the same
initial worktree pipeline and save snapshots. The first run disabled the
corpus with `VISPOT_CORPUS=0`; the second enabled it. The driver and
shader caches were shared and could warm between runs. At 3,072 completed
mesh jobs, mean backend creation time was 106.0 ms in the first run
and 1.8 ms in the second, so elapsed time and end-to-end memory differ
for reasons beyond the queue backing.

| Metric | Private-copy baseline | File-backed |
|---|---:|---:|
| Queued shader bytes at 2,048 completed jobs | 117.9 MiB private | 117.9 MiB file-backed |
| Peak title RSS, smaps rollup | 9,594 MiB at 544 s | 9,659 MiB at 719 s |
| Peak title swap, smaps rollup | 5,962 MiB at 338 s | 5,761 MiB at 436 s |
| Peak title RSS in the first 549 s | 9,594 MiB | 9,138 MiB |
| GPU breadcrumb frame near Xid 109 | 6,987 | 7,113 |

Both runs reached the cutscene DSP activations. Neither log contains
`game+0x75970e`, `game+0x4efca01`, or another logged access violation.
Both terminated with status 143 after Xid 109 and had black captures.
The memory samples verify that the queue moved its input bytes out of
private memory. They do not establish an end-to-end peak RSS improvement,
and the no-swap-growth target still fails.

The complete Windows suite ran on the merged branch and returned status
0 with 31 passes.

### Host-memory-7 mapping attribution

The instrumented pilot reached the cutscene and sampled the title's Linux
mappings every 20 seconds. xmem logged the base of each physical backing
view. The sampler matched those bases to memfd device/inode pairs and counted
all mappings of each identified backing file. It classified private title
arenas from successful xmem virtual allocation ranges in the same run.
Unlabelled anonymous mappings and the native brk heap remain shared between
contributors at this level of attribution.

The 492 s sample had the highest RSS among the full mapping samples and was
within 2 s of the rollup RSS peak. Values are MiB.

| Mapping or owner | RSS | PSS | Swap |
|---|---:|---:|---:|
| xmem physical memfd sections | 5,376.8 | 3,445.4 | 1,167.3 |
| Unlabelled anonymous mappings | 2,005.0 | 2,005.0 | 2,899.0 |
| Native brk heap | 672.5 | 672.5 | 705.1 |
| NVIDIA device mappings | 405.0 | 405.0 | 0.0 |
| Title private xmem arenas | 300.9 | 300.9 | 245.5 |
| vkd3d and NVIDIA library images | 26.3 | 26.2 | 6.5 |
| Other mappings | 14.6 | 7.7 | 7.4 |
| Wine images | 5.3 | 4.3 | 1.5 |
| Other Wine shared sections | 1.1 | 0.5 | 0.8 |
| File-backed pipeline and shader stores | 0.9 | 0.9 | 0.0 |
| **Total** | **8,808.5** | **6,868.5** | **5,033.2** |

RSS counts resident aliases separately. The xmem backing ledger measures
resident physical backing independently with mincore and must not be added
to RSS or PSS. The device ledger showed up to 22 MiB of live texture staging
at its periodic reports, with several samples at zero. That staging is a
subset of device allocations and is not an additional row in the smaps
table. Wine and NVIDIA library-image rows measure the mappings of those
images only. Their heap allocations can appear in the two unattributed rows.
Similarly, a mapped cache file and a driver allocation created from the
file are different objects.

The pilot measured up to 852.7 MiB of free blocks retained by glibc arenas.
This is allocator capacity, which overlaps the mappings above and is not
all necessarily resident or releasable. It was the largest observed class
of provably dead allocations that the runtime could act on. The candidate
calls `malloc_trim(0)` after heavy compiles under host memory pressure and
only when the native arenas have a material free share. glibc releases
whole free pages without changing live pipeline state or rendering settings.

#### Back-to-back trim comparison

Both arms used the same instrumented binaries, 256 KiB import granule,
input script, and initial save, driver, shader and pipeline cache snapshots.
The original caches were restored after both runs. The sole treatment
setting was `VISPOT_NATIVE_HEAP_TRIM=0` versus `1`. Both entered the
cutscene with the same two DSP impulse-response sizes. The first run
ended on a title access violation at `game+0x4f4276`. The second continued
past that point and was stopped by the run watchdog during the GPU hang.

| Metric through 546 s, last live baseline sample | Trim off | Trim on | Delta |
|---|---:|---:|---:|
| Peak title RSS, smaps rollup (MiB) | 10,068 | 8,848 | −1,220 |
| Peak title swap, smaps rollup (MiB) | 8,277 | 7,445 | −833 |
| System swap-out counter increase (4 KiB pages) | 1,827,908 | 1,655,696 | −172,212 |

The longer trim-on run reached a full-run peak of 8,856 MiB RSS and
7,445 MiB swap and wrote 1,670,730 swap pages through its last sample at
747 s. The common-window reduction in system swap writes was 673 MiB.
The kernel counter is system-wide and the runs began with different
swap occupancy. These measurements describe one matched pair.

The shim now enables trimming by default. `VISPOT_NATIVE_HEAP_TRIM=0`
disables it. Checks are throttled to one every five seconds, using host
available memory and the existing compile admission reserve. The Unix
side calls glibc only when at least one sixteenth of its ordinary arena
space is free. The test run recorded at least 16 successful releases.
A native smoke test verified that the trim operation releases free pages
while preserving a live allocation. The change leaves shader inputs,
rendering settings, and live allocation contents intact. Both captures
still had black frames, so full rendering quality and frame pacing remain
unverified. The title still grows swap during story loading.

### Host-memory-8 anonymous mappings and physical-page lifetime

The `hm8-owners` pilot tagged anonymous Linux `mmap` and `mmap64` calls of
at least 64 KiB inside Wine. The tag identifies the library that called
`mmap`, so a Wine tag can include requests from Windows code. Direct system
calls and allocations made inside glibc can bypass this instrumentation.
At the 410 s sample, the highest RSS of the full mapping samples, the
breakdown was as follows. Values are MiB.

| Mapping or immediate owner | RSS | PSS | Swap |
|---|---:|---:|---:|
| xmem physical memfd sections | 4,507.7 | 2,767.3 | 2,620.9 |
| Native brk heap | 2,564.4 | 2,564.4 | 671.8 |
| Anonymous mmap from Wine | 937.8 | 937.8 | 1,612.8 |
| NVIDIA device mappings | 362.1 | 362.1 | 0.0 |
| Title private xmem arenas | 266.8 | 266.8 | 245.3 |
| Untagged anonymous mappings | 188.1 | 188.1 | 1,974.7 |
| Anonymous mmap from NVIDIA | 0.0 | 0.0 | 0.7 |
| Other mappings | 111.7 | 97.7 | 24.6 |

The rollup peaked at 9,194 MiB RSS at 417 s and 8,678 MiB swap at 355 s.
The run reached both cutscene DSP activations. It logged no
`XMemFreePhysicalPages` call or deferred physical free. We ended the
instrumented pilot after the cutscene samples and stopped its session
before the standard freeze watchdog deadline. The table describes this
run and cannot identify the ultimate owners of the tagged Wine mappings.

#### xmem alias and free audit

The RSS and PSS difference is alias accounting. Linux charges the full
resident page to each mapping for RSS and divides it among mappings for
PSS. The xmem test populated eight 64 KiB pages, added a second virtual
alias, removed both mappings, then freed all eight physical pages. The
independent `mincore` resident-byte counter was 0 before touching the pages
and 524,288 at every subsequent measurement. The extra alias created no
additional backing, while the physical release left the backing resident.
The title pilot reported up to 3,299.9 MiB of resident physical backing
for 4,712 MiB of live physical-page allocations. `mincore` and the smaps
sample differ in time and account for different views of the backing.

`phys_free_pages` returns an unmapped page to the free pool. `note_unmapped`
returns it when the last alias disappears if a free was pending. Both paths
keep the memfd offsets resident or swapped. Page reuse clears previously
used contents. Removing a virtual mapping alone must preserve the data
while the guest owns the physical page. `XMemFreeDefault` releases ordinary
private allocations through the CRT or `VirtualFree(MEM_RELEASE)`. It does
not release physical-page backing. The separate texture-reclaim path
can discard selected offsets through `MADV_REMOVE` after its own ownership
checks. Host-pointer GPU imports can outlive a guest CPU mapping, so any
physical-free reclamation needs to account for those import lifetimes. A
free-path change would release no pages in the measured cutscene workload.

#### Guest stack attribution and APU heap

`hm8-guest-owners` combined the Linux tags with the Wine guest allocation
tracer. For each sampled live reservation of at least 1 MiB, the tracer
recorded the first title, shim or vkd3d/DXVK frame. The sampler attributed
resident and swapped bytes when an anonymous mapping fit inside a tracked
reservation. Explicit xmem arenas took precedence. The bounded snapshots
reported zero omitted ranges. Small reservations, anonymous mappings that
Wine coalesced across reservation boundaries, and native allocator internals
can still appear in the unattributed rows.

The guest-traced run reached both cutscene DSP activations. At 431 s, the
highest RSS of its full mapping samples, the breakdown was as follows.
Values are MiB.

| Owner or mapping | RSS | PSS | Swap |
|---|---:|---:|---:|
| xmem physical memfd sections | 4,442.4 | 2,650.0 | 2,801.7 |
| Untagged anonymous mappings | 3,492.5 | 3,492.5 | 2,043.2 |
| Anonymous mmap from Wine, guest owner unresolved | 1,232.1 | 1,232.1 | 1,036.7 |
| NVIDIA device mappings | 362.1 | 362.1 | 0.0 |
| Title private xmem arenas | 286.8 | 286.8 | 246.6 |
| Native brk heap | 148.9 | 148.9 | 584.9 |
| Reservations traced to VIspot shims | 66.1 | 66.1 | 173.5 |
| Reservations traced to vkd3d/DXVK | 33.8 | 33.8 | 50.3 |
| Anonymous mmap from NVIDIA | 0.0 | 0.0 | 0.7 |
| Other mappings | 119.7 | 104.7 | 32.9 |

The tracer recorded two direct title reservations of 1.125 and 1.5625 MiB.
Neither backed a separately attributable mapping at 431 s. Title requests
via xmem accounted for an additional 286.8 MiB RSS and 246.6 MiB swap.
The rollup peaked at 10,184 MiB RSS and 7,138 MiB swap. The system wrote
1,567,481 swap pages from the first sample through 443 s. The run logged no
physical-page frees and was stopped after the cutscene samples.

The guest stack identified AcpHal's 255 MiB cached heap and XApu's 93 MiB
stream reservation. The XApu mapping had only 8 KiB resident when checked.
AcpHal allocated a 251.6 MiB contiguous block at startup and zeroed its
entire contents, even though Wine's fresh committed pages already supplied
zero bytes. By the 428 s sample, the APU heap had only 8.7 MiB present and
243.0 MiB swapped. Those values came from pagemap for its exact address
range. The largest source of demonstrably avoidable backing identified by
this run was the eager initialization of that heap. The fix explicitly
clears only previously allocated bytes and preserves the returned contents
on mixed fresh and reused ranges.

The APU initialization experiment did not reduce the title's backing. The
same pipeline, shader, driver and save snapshots were restored for each arm.
Both arms faulted 251.6 MiB of the cached heap into RAM by the first
stable heap sample, even when the shim skipped its own eager zeroing. The
caller touches the block independently. The two arms had no title swap in
the common 86 s window, and peak RSS was 5,380 MiB with eager zeroing and
5,371 MiB with demand zero. The difference is small relative to run variation.
The candidate passed a focused test covering fresh memory, dirty reuse,
and neighboring live allocations. It was reverted because it did not solve
the observed RAM problem.

The eager run's watchdog falsely reported a freeze despite logged presents.
Under `pipefail`, the previous `grep -q` pipeline produced status 141 when
the log reader received SIGPIPE after a successful match. The corrected
watchdog reads the complete byte range and returned status zero on the
same log. We stopped the other arm once its exact APU backing matched the
first arm. These runs establish the startup heap result. Neither is a
cutscene comparison of the APU change.

#### Native allocator retention and fixed-threshold comparison

The second probe intercepted glibc's public `malloc`, `calloc`, `realloc`
and `free` calls and counted live blocks of at least 64 KiB by immediate
caller. Build it with `gcc -shared -fPIC -O2 -DVISPOT_TRACE_NATIVE_ALLOCATIONS`
using `shims/vispot_unix/unix/mmap_owners.c`, link `-ldl -pthread`, and pass
its absolute path as `VISPOT_MMAP_OWNERS`. The flag adds live-allocation
accounting to the anonymous mmap tags. These counters measure usable
allocation bytes. They overlap with the smaps categories and leave private
allocator entry points and small blocks outside the probe's coverage.

| Peak measured allocator capacity (MiB) | glibc adaptive | Fixed 128 KiB |
|---|---:|---:|
| Live large allocations called directly by NVIDIA libraries | 4,477.4 | 4,481.8 |
| Live large allocations called directly by Wine libraries | 8.2 | 8.2 |
| Live large allocations from other callers | 0.1 | 0.1 |
| Free bytes inside glibc arenas | 2,541.9 | 171.9 |
| Live glibc direct mmap allocations | 124.3 | 4,310.3 |

The large live native allocation owner was NVIDIA. The two runs had nearly
the same maximum tracked live NVIDIA bytes, while the fixed threshold
moved large blocks out of arena storage. Freeing an individually mapped
block returns its pages to the kernel immediately, even when neighboring
blocks remain live. In a synthetic process with 128 freed 1 MiB blocks
separated by live allocations, post-free RSS was 137,052 KiB with the
adaptive policy and 6,000 KiB with the fixed threshold. The free-arena
figures describe capacity, including nonresident bytes.

The runs used matching binaries and initial copies of the pipeline,
shader, driver and save caches. Both used the 256 KiB import granule,
native and guest allocation probes, and the same scripted input. The
allocator policy was the only treatment. Both reached the same two
cutscene DSP activations, for 145,408 and 165,888 floats. Neither run
logged a physical-page free through `XMemFreePhysicalPages`.

| Metric through the common 509 s window | glibc adaptive | Fixed 128 KiB | Delta |
|---|---:|---:|---:|
| Peak title RSS, smaps rollup (MiB) | 10,273.7 | 9,634.5 | −639.2 |
| Peak title swap, smaps rollup (MiB) | 7,577.8 | 6,508.3 | −1,069.5 |
| System swap-out increase (4 KiB pages) | 1,396,971 | 1,509,956 | +112,985 |

The adaptive run continued to 539 s with the same peaks and swap-out
count. The fixed threshold removed 2,370 MiB of peak free-arena capacity,
while the kernel recorded about 441 MiB more swap writes across the system.
The runs started at 1,106 and 1,148 MiB of system swap occupancy,
respectively. The allocator change reduced peak title footprint and did
not meet the no-swap-growth target.

Run the title with `VISPOT_MALLOC_MMAP_THRESHOLD=131072` to select the
measured policy. The launcher sets glibc's threshold inside the Wine
sandbox only. The adaptive policy remains the default because the fixed
threshold increased system swap writes in this pair.

The freeze watchdog ended both runs after 210 seconds without present
progress. The last periodic present counters were 6,480 and 6,840. Neither
run logged `game+0x75970e` or `game+0x4efca01`, and the kernel logged no Xid
during the pair. The reported present interval medians were 33.36 and
33.34 ms, and the worst intervals were 461.58 and 260.05 ms. The baseline
had two black captures after the first picture, and the fixed-threshold
run had zero. A single pair with both runs ending at a stall leaves
post-cutscene rendering and frame pacing unverified.

`cargo test` returned 0 with 98 passes and 15 ignored tests. The complete
Windows suite returned 0 with 31 passes under both the adaptive policy
and the launcher override. The test process environment confirmed that
Wine received `MALLOC_MMAP_THRESHOLD_=131072` under the override.

#### Transient NVIDIA allocations and the post-compile floor

The existing `hm8-allocator-adaptive` and `hm8-allocator-fixed` logs contain
51 and 47 NVIDIA allocation snapshots. Each snapshot counts live usable
bytes in intercepted allocations of at least 64 KiB. The probe emits on
allocator activity at intervals of at least ten seconds. To compare it with
pipeline work, use the surrounding queue counters and slow-create completion
lines in log order. These quantities are allocator bytes, so they cannot be
interpreted as resident pages or added to smaps.

| Phase | Adaptive (GiB) | Fixed threshold (GiB) |
|---|---:|---:|
| After the initial mesh queue emptied, around 54–58 s | 0.454 | 0.455 |
| Around the 8,192-job report, at 221–230 s | 1.72 | 1.77 |
| Peak during the first giant mesh pipeline wave | 4.373 | 4.377 |
| First low sample around that wave's completion | 1.974 | 2.014 |
| Later troughs with the queue still active | about 2.0–2.1 | about 2.2–2.3 |

The first two slow mesh creations completed at 299–300 s in the adaptive
run and 302–303 s in the fixed run. The reported backend create durations
were 74.6–75.3 s and 68.6–69.6 s, respectively. The immediately surrounding
allocation samples dropped by 2.40 and 2.36 GiB. A later wave repeated the
pattern, dropping from 4.26 to 2.51 GiB near 417 s and from 4.23 to 2.26 GiB
near 422 s, respectively. The repeated drops place a large portion of the
4.37 GiB high-water mark in transient compiler work. These logs predate
rev 17 and cannot quantify its effect.

The early idle floor includes all allocations observed at that stage. The
roughly 2 GiB later trough bounds what might persist at that stage because
other compiles were still running. Neither title log contains a late sample
with the mesh queue drained. The probe also lacks Vulkan or D3D object IDs,
so the later trough cannot be apportioned among individual driver objects.
Texture staging reported 26 and 234 MiB peaks, respectively, and fell to
1 MiB by the last staging reports. These are separate staging counters.
Descriptor heap destruction releases its Vulkan pool in the backend, but
these runs contain no per-pool sizes for the native allocation probe.

The cache lifetime audit does not show a disk-cache PSO reference leak.
The backend stream archive stores serialized blobs with `state = NULL`.
The public `ID3D12PipelineLibrary::StorePipeline` path deliberately keeps
an internal reference to return the same state on subsequent library loads.
VIspot's serialized-blob path releases its temporary `ID3DBlob`, and its
per-pipeline store destroys the temporary `VkPipelineCache` at the end of
creation. Its synchronous graphics reuse cache owns up to 1,024 entries
and releases replaced entries. Live native graphics variants also retain
pipeline objects for reuse. Their memory, the public library references,
and driver-side compilation state are plausible contributors to the late
trough. The logs do not identify their byte counts or show a leaked duplicate.

The native Vulkan compute path has a narrower lifetime gap in
`vkexec.c`. Its wrapper `pso_release` decrements the COM counter but never
destroys the associated `VkPipeline` or frees the wrapper at zero. The
adaptive log reached 1,230 translated compute PSOs. The log does not record
how many wrappers reached zero, so it cannot assign a byte total to this
retention. These objects sit outside vkd3d's pipeline library. Destroying
them safely requires accounting for recorded and submitted work that can
still use their pipelines.

### Host-memory-9 physical backing release

The physical-page free path now punches unaliased Wine memfd backing through
its permanent shared view. Linux implements `MADV_REMOVE` as a hole punch
with `FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE`. A free with surviving
aliases remains pending. It completes after the mapping operation that
removes the last alias, so transient unmaps while splitting a view leave
backing intact. A successful punch clears the dirty flag, so reuse leaves
those pages demand-zero. A kernel error leaves the ordinary zero-on-reuse
fallback in place.

Successful GPU host-pointer imports can remain cached after a guest unmap.
The import runs with physical mappings held stable, and xmem records the
imported offsets. Those offsets keep their backing while the cached imports
can still access it. The Windows regression checks direct release, reuse,
view fragmentation with a pending free, release after the final alias,
and preservation of GPU-imported offsets. No new title run was needed.

The first priority-zero Windows run passed `xmem_phys` and failed
`d3d12_backend_va`. Symbolization located the fault in `vkx_is_pso`, which
read a private header before a backend COM object on the first page of a
heap region. PSO detection now compares the vtable pointer with the native
compute wrapper's shared vtable. The complete rerun returned 0 with all 31
Windows tests passing, including both regressions. No title runs were
queued or launched.

### Host-memory-10 native compute pipeline release

The old zero-refcount path retained an unbounded set of `VkPipeline`
objects. Each Create call made a fresh pipeline, and the executor had no
lookup for old objects. The hash selected an on-disk Vulkan pipeline cache
entry, which did not own or return the live pipeline.

The executor now destroys the wrapper at final COM release. A bound
pipeline and each command list recording hold independent references to the
Vulkan objects. Every submitted recording takes another reference until its
queue fence signals, including when the caller resets or releases the list
before the GPU finishes. Retirement uses the existing fence watcher and
requires no queue wait. A failed allocation or fence signal conservatively
retains the affected objects and logs the tracking failure. Private sampler
descriptor pools and layouts follow the same pipeline lifetime.

Re-creation uses the same shader translation cache and per-pipeline
`VkPipelineCache` key as before. The ledger counts live pipelines with COM
owners and retained pipelines needed by recordings or submissions. Its
estimated driver bytes use the size of the accepted or written per-pipeline
cache blob as a proxy. It reports coverage separately for pipelines without
a blob, and reports any untracked submissions. The ledger adds no compiler
or cache-serialization work to the recording path.

The synthetic Windows test releases an unused PSO, re-creates it from the
just-written driver cache, and releases it while it is still bound. It
blocks GPU execution while resetting the submitted list and checks that
the pipeline stays retained until completion. It also checks destruction
of an unsubmitted recording. The first suite run exposed another unsafe
backend PSO probe in the placeholder classifier. Both placeholder and
backend graphics wrappers now use their shared vtables for type checks.
The final priority-zero Windows suite returned 0 with 32 passes, including
`d3d12_compute_lifetime` and `d3d12_backend_va`. No title run was launched.

### Host-memory-11 device heap admission

The rev 17 warm baseline reached 11,400 presents. At the last ledger sample,
DXGI reported 3,158 MiB local usage against a 3,166 MiB budget, while
NVIDIA's device-wide sampler reported about 5,850 MiB. System segment
usage was 3,933 MiB. The trace ended in the NVIDIA allocation call during
texture placement, with six NVRM out-of-memory events and 628 MiB host
MemAvailable at 669 s.

| Owner in the last baseline ledger | MiB |
|---|---:|
| Title render targets | 1,267 |
| Title depth/stencil | 472 |
| Title UAVs | 343 |
| Committed CPU-sourced texture copies | 1,908 |
| Other title committed | 152 |
| Sparse texture tile pool | 64 |
| Upload/readback and live staging | 1 + 2 |
| Imported host ranges, tracked separately | 1,651 |

The first six rows are device-local resource demand, including spill.
The 1,230 MiB remainder estimated by the ledger covers unclassified
backend and driver demand and can include pipeline objects, metadata and
allocation padding. It is not a measured PSO total. Imported host bytes
are accounted for separately in the system segment estimate. The baseline
did not sample raw Vulkan heaps or identify the heap of each resource.

The pinned backend now checks Vulkan heapUsage and heapBudget before explicit
allocation on discrete GPUs. The allocator serializes queries with allocations
on the device and reserves one sixteenth of the local heap budget for driver
work. Its system-memory fallback keeps the resource's compatible type mask,
format, and usage. Resource placement returns OOM directly when compatible
allocation paths fail instead of retrying with reduced resource flags.
Periodic telemetry reports raw Vulkan heaps alongside the existing owner
ledger. Rev 17's deferred compute and backend store are integrated with the
pipeline lifetime fix, including shared ownership of the single Vulkan
pipeline when several wrappers join one deferred job.

The first warm rerun (`hm11-budget`) passed 670 s without an access
violation, an NVRM OOM, or an Xid. It stopped making visible progress at
8,040 presents and produced black captures from 480 s onward. We stopped
it by session after the 691 s sample. The quality report's stability
check passed, but the run did not pass the story-progress criterion.
The local heap plateau was 3,161 MiB usage against a 3,161 MiB budget.
The last system heap reading was 6,877 of 11,747 MiB. The process continued
to page heavily, with sampled host MemAvailable reaching zero.

| Metric through 670 s | Rev 17 warm | Heap admission |
|---|---:|---:|
| Peak device-wide VRAM (MiB) | 5,855 | 5,857 |
| Peak title RSS from proc status (MiB) | 11,012 | 9,799 |
| Peak system swap in use (MiB) | 10,917 | 12,985 |
| Increase in system swap-out pages | 2,552,705 | 11,180,735 |
| NVRM OOM events | 6 | 0 |

The physical VRAM samples include GPU allocations outside Vulkan's tracked
heap allocations. The baseline and rerun also stopped at different frames.
The drop in sampled RSS coincided with substantially more swap activity.
Warm compute creation completed 2,607 store hits and still held active
objects with a combined 1,187,436,174-byte serialized footprint. The run
found no retained compute pipelines awaiting final retirement.

The second change pauses speculative native compute jobs while the local heap
is in the allocator's reserve. Warm store hits still create driver objects.
Those jobs keep their input and store key while queued. Binding promotes them
through the existing urgent queue, and first dispatch can still take and run
its job directly. The heap query runs outside the queue lock.

`hm11-gated` paused speculative creation around 28 s with about 1,900 jobs
queued. The serialized footprint of created compute pipelines held near
190 MiB until the story phase began using more of them. It reached 385 MiB
at the last sample, compared with 1,132 MiB in `hm11-budget`. This is a
cache-size proxy. At the last ledger sample the driver reported local heap
usage and budget both at 3,198 MiB and system heap usage of 3,629 MiB.
The kernel recorded an Xid 109 for the title at approximately 427 s,
after the last periodic counter of 6,360 presents. We stopped the run by
session. There were zero NVRM OOM events and no allocation exception.

| Metric through 430 s | Rev 17 warm | Heap admission | Admission and deferral |
|---|---:|---:|---:|
| Peak title RSS from proc status (MiB) | 11,012 | 9,799 | 11,067 |
| Peak system swap in use (MiB) | 5,967 | 12,985 | 7,089 |
| Lowest host MemAvailable (MiB) | 381 | 148 | 755 |
| Increase in system swap-out pages | 1,160,283 | 3,979,385 | 1,613,440 |

The deferral reduced swap writes by about 59% in this window relative to
heap admission alone. The revision 17 baseline still had the fewest swap
writes. The runs started with different system swap occupancy (1,335,
1,306 and 2,178 MiB) and reached different stages by 430 s. The owner saw
missing text glyphs on the first-run setup and legal notices, a symptom
previously documented in the boot trace. These images do not establish the
cause of the glyphs or verify rendering parity.

The priority-zero Windows suite returned 0 with all 32 tests passing,
including the compute release/re-create and residency-gate regressions.
`cargo test --locked` returned 0 with 118 passing and 15 ignored tests.

The repeat (`hm11-repeat`) hit Xid 109 at 372 s after the last periodic
counter of 5,160 presents. We stopped the session after the 404 s sample.
The two deferral runs both ended before the original 670 s allocation
failure. The repeat had no NVRM OOM, `vkAllocateMemory` exception, or fault
at `game+0x75970e` or `game+0x4efca01`. The local heap ended at 3,198 MiB
usage and budget. The system heap ended at 3,655 of 11,747 MiB. Peak title
RSS from proc status was 11,442 MiB and peak system swap was 8,739 MiB.
The system wrote another 2,065,515 swap pages. The longest logged native
compute first-use wait was 297 ms, and some pipeline creation moved into
the story phase. The final ledger had an approximately 415 MiB serialized
compute footprint, zero retained compute pipelines, and 5 MiB of staging.

### 12.26 The wall is a GPU hang at the first ExecuteIndirect scene, not staging (2026-12-04, 696e39b, 76313cb)

**Staging ring (696e39b).** Texture staging now comes from one persistently mapped UPLOAD ring.
- An allocation is reused only after the fence of the batch that copied from it completes.
- A full ring submits what the pass staged, waits for the oldest batch and retries. A texture that still does not fit stays dirty for the next submission.
- Upload batches reuse their fence, allocator and list.
- Size: local budget / 64 (at least 32 MiB). It grows only when empty after full waits, up to budget / 16. `VISPOT_TEX_RING_MIB` fixes the size.
- The new test `d3d12_staging_ring` wraps a fixed 1 MiB ring under fences with 3 MiB per pass. It checks every texel and the ring stats.

The ring removes driver allocations from the submit thread. It does not move the wall, because the staging stall was a symptom.

**What the wall is.** Every wall run (int1c, int1d, int1f, int1g, int1h-upl0, int1j) has the same sequence:
1. The title's first RDNA2 `ExecuteIndirect` executes right after the last present.
2. The first flags-0 `Write64BitValueBottomOfPipeX` handshake starts.
3. WaitOnMemory waits on that frame value go unmet. The 2 s guard releases them.
4. GPU crumbs report 3–4 dispatches `RUNNING (all earlier work done)` for more than 3 s. Single-workgroup dispatches among them can only be spinning. The set is always drawn from `694fe11e` (indirect), `9da3e6a3`, `c44a01d3`, `2ba58489`, `56d744a4` and `15610435`.
5. Every CPU-side stall is a wait on that GPU work:
   - the staging `CreateCommittedResource` (int1g);
   - the upload queue's `ExecuteCommandLists` in `vkd3d_memory_transfer_queue_wait_semaphore` (int1h);
   - `CreateCommandList` (int1d).
6. The title's watchdog writes NULL at `game+0x23cf683`. This is also the signature of the small-tex-pack device loss.

| Run | Setting | Presents | Hang frame |
|---|---|---|---|
| int1h-upl0 | `VISPOT_UPLOAD_ADMISSION=0` (sysmem admission off for UPLOAD/READBACK) | 6,360 | 6,377 |
| int1j | 696e39b ring + green-video-1 + 76313cb queues | 4,440 | 4,512 |

The UPLOAD admission A/B changes nothing.

**Shared VkQueues ruled out (76313cb kept).** Upstream vkd3d-proton caps each queue family at 4 VkQueues. The memory-transfer (clear) queue therefore shared a compute VkQueue with the title's 4th compute queue, and every queue waits on those clears. 76313cb allows up to 16 queues per family and keeps internal queues off title VkQueues. It also logs `VIspot: queue map`.

In int1j the clears are on compute queue 0 of 7, the title's four compute queues on 1–4, sparse binding on transfer queue 0 and the title copy queue on transfer queue 1. Nothing is shared, yet the same dispatches hang at frame 4,512. Independent queues match the console, so the patch stays, but it is not the fix.

**The open lead.** In int1j the unmet waits are on `0x4e6f980`–`0x4e6f9d8`, `0x4e6fa68` and `0x4e6fa78`, all `>= 0x11a3`. No list ever writes those addresses: fence 0, signalled 0, memory 0. The tracked writes of `0x11a3` go to `0x4e6fae8`, `af8` and `b18`. The producer of the waited values is not a BottomOfPipe write. It is most likely a shader store, possibly by one of the dispatches that then spin. That would be a cycle the guard cannot break.

In int1h, `0x4e6f988` and `0x4e6f998` were already at `0x18ec`, one short of the `0x18ed` they waited for. That points to the same unseen producer.

Next:
- Find which pass writes `0x4e6f9xx`, using the crumb UAV ranges or REA on the caller of `Write64BitValueBottomOfPipeX`.
- Implement `ID3D12DeviceX[71]`, which is UNIMPL and first called at this scene.
- Account for the compute `ID3D12GraphicsCommandListX[29]` forwarded at the same time.

**Screens (int1j).** The 60 s intro shows the video, not green. The 120 s shot is already the dark loading panel, so this run did not capture the legal page. int1h, before the merge, had the full photosensitivity text at 120 s.

### 12.27 Raw UAVs and Xbox queries fixed: the compute hang is gone; skipped producers remain (2026-12-04, 454387b)

**Identified from the GDKX `d3d12_xs.h` function tables.** The same order already gives device slots 48, 61, 62, 70, 73, 74 and 81, and list slot = table index + 9.
- Device slot 71 is `CreatePlacedRawUnorderedAccessViewX`. It was E_NOTIMPL, so every raw UAV the title creates at the wall scene kept a stale descriptor. Now implemented the same way as slot 70.
- List slots 28–30 are `BeginQuery`/`EndQuery`/`ResolveQueryData`. They had been forwarded as desktop 28–30, so the title's `EndQuery` (occlusion, type 0, at the scene) set its query heap as the compute root signature. They now dispatch on a query-heap first argument.
- List slot 75 is `SetPixelShaderDepthForceZOrderX` and slot 101 is `DriverHintX`. Both are hints.

`d3d12_raw_uav` fails on the previous DLL (the stores never land) and passes now. `tests/win` 39/39.

**int1k (454387b, 600 s, crumbs).**
- The raw UAVs are typed and structured buffers in the transient ring (`0xf42b…`). None cover `0x4e6f9xx`.
- The compute hang family (`694fe11e`, `9da3e6a3`, `c44a01d3`) is gone.
- The waited counters now advance (`0x199b` → `0x199e`) but lag behind their waits.
- At frame 6,555, `draw86 7b3c6d17fa0e01c0 (4, 4029, 0)` stays RUNNING with all earlier work done, then the watchdog fires at `game+0x23cf683` (6,480 presents).

This draw hang is the known one from hm4, ac1 and indpeek3: a consumer of GPU-produced data whose producers never ran. At the same scene, int1k skipped:
- 7× `DispatchX` with `USE_THREAD_DIMENSIONS` (whole dispatch skipped);
- mesh ExecuteIndirect on PSOs still compiling (`argument type 10`);
- draws on deferred graphics PSOs (`untranslated deferred graphics PSO bound: work skipped`).

**int1l (same build, `VISPOT_PSO_DUMP`).** Hung at frame 1,554 on `draw86 c55a15fddb341335 (30, 1, 1)`, before any raw UAV or query call, so neither fix is involved. Six compute PSOs fail translation in every run and their work is skipped.

**Next: stop skipping producers.**
- `USE_THREAD_DIMENSIONS`: GDKX defines the counts as total threads. The hardware launches `ceil(n / group)` groups with the tail lanes of the last group off. This needs a per-dispatch thread limit in the shader's initial EXEC. The compute push-constant block is full at 128 bytes, so it is a translator ABI change that changes every compute key.
- Deferred graphics and mesh PSOs: wait for the compile, as compute dispatches and ExecuteIndirect already do (12.20), instead of skipping.

### 12.28 No skipped producers left on the hot path; the wall persists, and 266 mesh pipelines fail to create on NVIDIA (2026-12-04, 446c39f, 8081f8c, 6e0ed8b)

**Wait instead of skip (446c39f).** Binding a slot-86 graphics or mesh PSO whose deferred compile is still running now waits for it:
- the title watchdog is held during the wait;
- a still-queued job is compiled on the waiting thread, and a running one gets urgent memory admission;
- the wait is bounded by `VISPOT_GFX_PSO_WAIT_MS` (default 300 s) and logged every 10 s.

Only a failed compile, or one past the bound, skips its work. Each failure is logged once with its shader id and reason (`FAILED deferred graphics PSO <id> (#n): <reason>`). Test: `tests/win/d3d12_pending_pso` (wait and draw, failure skip, timeout then a later draw).

**USE_THREAD_DIMENSIONS (8081f8c, translator ABI 10).**
- GDKX: the counts are total threads per dimension. The console launches `ceil(n / group)` groups, and the last group per dimension is partial.
- No existing per-dispatch source can carry `n`. Push-constant bytes 0–128 are all assigned, and the dispatch arguments only carry the group count. So `thread_limit[3]` was added at byte 128 (`PC_SIZE` 144; 0 = unbounded).
- Every compute program clears from EXEC at entry the lanes whose global thread id reaches the limit. A wave with no live lane starts exited.
- `vr2_info.group_size` gives the host the console group size.
- Tests: `gpu_ops thread_count_dispatch_masks_tail_lanes` runs 16 GPU checks (1D 128/100/1, 2D 10x3/16x8/1x1, a 256-thread barrier with n = 3; wave32 and wave64). `d3d12_indirect_dispatch threads-*` runs exactly 64, 100, 1, 210 and 0 lanes.
- Re-warm (`vispot-precompile-abi10`, priority 2): 3,455/3,455 records, 2,567 compiled, 0 failed, in 7,046 s. The unit's exit status 137 comes after `PASS`: it is the NVIDIA atexit teardown SIGKILL described in `tests/win/run.sh`, so harmless.
- The mesh store keys do not include the translator ABI, so the mesh store stayed warm.

**defer's sample_lz fix (c8215d7 → 6e0ed8b).** It applied cleanly with BVH still gated off. Corpus untranslated compute records went from 72 to 64; the 8 fixed records compiled in an incremental precompile.

**The "six" failing compute PSOs of int1l were 53.** Rejections were logged only at power-of-two counts and without a hash. 0355422 now logs every rejection with its code id. In int1m, 116 distinct compute PSOs fail translation, all ray tracing:
- 52 XboxBvhBuilder SM 6.5 DXIL shaders (`not ACCC`; deliberately not compiled by the backend, 12.x): `00d3d10e805b2aa0` `01c017fea60ce4c1` `02eaed46a92d4c93` `0a0e9b56c528015a` `1329417e3ffb67ce` `1556f2d381834b9c` `1e3c95fd4232f377` `20c629c82e9687b4` `244fbfb4d63958bf` `24de2aef6c31d55e` `290043819c198954` `3060859160085ade` `3bda8b7a22dff406` `40891c36f2e1e8aa` `44d832b4bdbd5ef8` `49491fe19cf20422` `4e7a3ffdba738043` `6d0877bf70275285` `70d85c69144c5c32` `72ab71eec7405f08` `73ffa0b705ae2cc0` `7e11ebce8a5bb02c` `7ea2c3e9d61f8e42` `7f9c365126fd037c` `80f65d1925a2df48` `83225f64b531e807` `850d9c5aa8d3f0ad` `864189f459afc838` `8e5e632ac6ce4fd9` `999c5fa5f4f5d83c` `9c5779bf28531062` `9e3107c7a215e9e9` `a4a2142d0bc8a5e2` `ab39445dd0120e52` `acc137a4b417750e` `b0cc510013efcee9` `b6043104de672057` `be262edda389c646` `c4d9c4a0c4839d0a` `c6e71d52e4eaaea7` `ca71137d2e45e851` `ca84495ab7f03835` `d08f2df50d8e93bb` `d189625719ff0ddd` `d22f746890686a68` `dd51cdeedc76d3a7` `df7efd69ef9e6a32` `e7dfe3c0cd5384dd` `eafc13efb37e13ec` `ef0d378acaeb428e` `f7b2f1886df21ee6` `fa8828838850c8e0`
- 64 native shaders using `image_bvh_intersect_ray` (40) or `image_bvh64_intersect_ray` (24): `0346a0cf1cbdbef1` `036ffb52e94a977c` `03e44dc12cc701d2` `0601c744560497a8` `07f3a0675fce1acf` `0bd83b49e6815e78` `1002d8bf1bb486cf` `116fd3757db0d910` `1bbe8a0bbb7d963b` `1ea21521e1ae83cd` `1ed263dbcfbe31e0` `3031904c6d23b36c` `3098984b771c86a4` `341dcfba08b8a74e` `37d7657609de2197` `3c3315fa2636d223` `3e8b069125371bff` `4406e9ede84641f9` `46c0209c7da1ae06` `48ff08ee9ed13778` `4b6bf6db06efc497` `601c3a8ff530bf6c` `643e06ec9426f6a5` `6a94c830510065cb` `6c1996493d6cb08e` `7d5f72971c898c6e` `85b46a61fb1128f3` `8be820a52219c0ee` `8c26f0e64e219152` `8e84400316af0d81` `93f7fd52d01d8821` `9957abae06fb2dd4` `9e48105df4d63d3a` `a1eb82d6ff3916c7` `a2de6f151494acd5` `a384712f6dd4c5cb` `a776e92b4ef54fb5` `abb28afb8b25df0b` `abe9cedffb12e3ba` `ad1af6d01a8bfbcc` `b1d86ee713438863` `b7a45e485a5ec0bb` `bc593601d6560788` `bd58d003919ef15b` `c34df874c0689ad6` `c672733d43b824f4` `c94a2d1937670257` `ce7892c0c49f98c0` `d02dc6758ed54b24` `d0bb8cb2880ced15` `dbee5ba445bc6137` `dda52782576f7d6b` `dfb25cc7fdbdc232` `e05a48ffc0105edb` `e44d924bb3680c90` `e9ee2562adc8691c` `eb7bde3d60fa0bc1` `efd137c8056c2482` `f151e30c38952abb` `f54b0bce31dfbd4c` `f65edd46480a4c83` `f95abcc73d027284` `f98ee4534ec1c14f` `fdf69d58bbff812d`

defer owns these (t3/coverage-rt-1). None of them is dispatched before either hang below. "placeholder other" dispatches are 0 in int1l and int1m. The only work recorded on them is thread-count `DispatchX` of the BVH builder on its placeholder PSOs (≥ 512 in int1m), which is skipped as failed-PSO work.

**c55a15fd (int1l) is not explained by skipped producers.** int1l skipped nothing before frame 1,554:
- skip counters all 0;
- no thread-count dispatch;
- no compiling-PSO skip;
- no memory wait released by the guard.

`draw86 c55a15fddb341335 (30, 1, 1)` is a plain VS/PS draw that times out by itself (Xid 109, CTX SWITCH TIMEOUT).

**int1m (600 s, all of the above, `VISPOT_PSO_DUMP=c55a15fd,7b3c6d17`).**
- Stability PASS: no access violations, VRAM peak 5,619 MiB, RSS 11.7 GiB.
- Every counted draw and dispatch ran: slot57 104,490/0 skip, slot86 26,882/0, rdna2 7,218/0, compiling-PSO skips 0.
- Hung at frame 6,448 on `draw86 7b3c6d17fa0e01c0 (4, 357, 0)`, a VS/PS draw (mesh 0) dumped on its first creation shortly before. Then Xid 109.
- This is the int1k signature, now with no skipped thread-count or compiling-PSO work.
- The native stages of both hanging PSOs are in `.cache/pso-dump/` (not in git): c55a15fd VS 1,380 B / PS 1,744 B; 7b3c6d17 VS 7,480 B / PS 3,940 B.

**New: 266 mesh pipelines fail to create on NVIDIA in every run.**
- `d3d12_pipeline_state_create_pipeline_variant: Failed to create Vulkan graphics pipeline, vr -13` (VK_ERROR_UNKNOWN), returned to us as E_OUTOFMEMORY.
- 323 deferred mesh jobs failed in int1m (266 distinct ids). int1h/j/k had 357–477 failures, hidden by power-of-two logging until 446c39f.
- Their MS sizes are 124 KB–1.1 MB of translated SPIR-V, and they fail fast, not after a long compile.
- These are the remaining skipped producers on the hot path. Their draws (and anything that consumes their output) are skipped. They are the next suspect for 7b3c6d17's input.

**Next.**
1. Reproduce one failing mesh pipeline offline, e.g. `VISPOT_PSO_DUMP=7e77f4423b7b9a82`, creating it in the `gpu_mesh` harness. Find which NVIDIA limit or construct makes the driver return VK_ERROR_UNKNOWN (mesh output/shared memory, register pressure, module size), and fix it in the emitter.
2. Analyse the dumped 7b3c6d17 / c55a15fd stages offline for unbounded loops and the buffers they read. Tie those buffers to the failed mesh producers.
3. The 1,800 s bar run is held until 600 s passes the wall.

### 12.29 The hang persists after evicting idle compute pipelines

The `int1n` quality run used `9f6c294`, which evicts idle compute pipelines
and retries graphics pipeline creation when the NVIDIA pipeline code region
runs out of space. The run recorded zero NVIDIA out-of-memory events and still
hit an Xid. The first unfinished work was `draw86 7b3c6d17fa0e01c0` at frame
3292. The next compute dispatch was waiting on earlier work. The run ended
before the 600-second acceptance check and recorded two access violations and
136 untranslated shader events.

Both dumped stages of the first unfinished draw pass
`spirv-val --target-env vulkan1.3`. The vertex module contains three structured
loops and 19 subgroup ballots. The fragment module contains one structured
loop and one subgroup ballot. These counts identify where to inspect EXEC
reconvergence and loop termination. The breadcrumb establishes draw order
but does not identify the failing instruction.

The follow-up `int1n-reconverge` quality run enables
`VISPOT_MAX_RECONVERGE=1` for vertex and fragment translation with a distinct
graphics cache key. Compare the first unfinished draw and Xid against
`int1n` before drawing conclusions about reconvergence.

### 12.30 Reconvergence passes the previous hang window; host memory pressure remains

The 600-second `int1n-reconverge` run reached 7,200 submitted presents
without a logged Xid or access violation. It ran through the previous
hang window, but the automated route varies across runs. This is one
successful traversal of that window with the diagnostic enabled.

The run failed the performance and fidelity checks. Median frame interval
was 34.18 ms across the run. The final logged 120-present blocks averaged
366 and 704 ms. There were 123 untranslated events, two skipped slot57 draws,
and no reference screenshot matches because golden screenshots were absent.

VRAM peaked at 5,574 MiB with zero NVIDIA out-of-memory events. Game RSS
peaked at 12,346 MiB, PSS at 9,333 MiB, and proportional swap at 1,882 MiB.
System available memory fell to 1,205 MiB. RSS counts aliased mappings,
so use PSS, swap, and mapping-owner samples to guide reclamation.
Late shim telemetry reported 3,191 MiB of system GPU memory, including
2,018 MiB of host imports. These accounting views overlap and should
not be added together.

`reconverge-uma` repeats the diagnostic for 900 seconds with
`VISPOT_SMAPS_OWNERS=1` to attribute host pressure. Keep texture and
shader coverage in the acceptance checks. Consult the local GDKX
heap and CPU/GPU coherency references before changing resource placement.

**Picture correction.** Manual inspection of all nine captures shows startup
art at 180 s, black at 60 and 120 s, and only the dark loading panel and
spinner from 240 through 540 s. The increased present count does not
establish gameplay. The previous picture check accepted the dark panel because
its background exceeded the black-pixel threshold. The report now treats
nearly uniform dark frames as blank, disregards the outer screenshot border,
and marks parity unverified when no reference matches. Replaying the saved
captures gives one detailed sample and six consecutive blank samples after it.

### 12.31 Longer reconvergence run reaches the cutscene card and hits the title watchdog

The `reconverge-uma` run was budgeted for 900 s and exited early. The 420 s
capture shows the cutscene title card after the spinner. No capture shows
the world. The run logged no NVIDIA Xid or out-of-memory event, but the title
watchdog wrote to NULL at `game+0x23cf683`. Before that failure, two GPU
memory waits timed out after about 2 s. The requested value was one ahead of
both the completed value and the latest observed signal. These records do
not distinguish an unsubmitted signal from a producer delayed by host
pressure. The earlier Xid signature did not recur.

At 456 s, xmem physical sections accounted for 2,470 MiB PSS, anonymous
unattributed mappings for 1,997 MiB PSS and 2,662 MiB proportional swap, and
NVIDIA device mappings for 695 MiB PSS. The native brk heap accounted for
345 MiB PSS and 499 MiB proportional swap. The run peaked at 13,030 MiB RSS.
The physical-section raw swap field is per mapping and is excluded from
these proportional swap totals. The largest unattributed host pressure is
anonymous memory. The stalled GPU signal still needs producer attribution
before changing the wait path.

### 12.32 A larger host reserve does not prevent the cutscene failure

The `uma-host-reserve` run used a 1,957 MiB system-memory reserve, derived
from one eighth of host physical memory. The backend declined a 16 MiB
system-memory candidate at 1,933 MiB available. VRAM later reached 5,857 MiB
and peak game RSS reached 12,754 MiB. The system recorded 5,321 MiB of swap
in use at 422 s. The title still showed only the dark loading panel in the
420 s shot and ended early after an NVIDIA Xid and the title watchdog.
The run recorded no NVIDIA no-memory events.

The first GPU wait timed out with a matching signal already queued and
the fence and memory value still zero. Three later waits reported the
device-removal sentinel `UINT64_MAX`. Those later records were downstream
of device loss and do not identify the stalled producer. The guard now
drops such waits without attempting to signal the removed device.

### 12.33 Breadcrumbs reproduce the draw hang after a delayed producer

The `cutscene-producer` run used graphics reconvergence and GPU breadcrumbs.
Its first nine released waits all still had matching recorded writes pending
when their guards expired. The submit-thread stack at a later stall resolves
to `committed_bytes → rz_unit_mapped → rz_unit_wanted → rz_bind_units`
inside queue submission. The waits and the residency stack are evidence of
pre-submit delay, but do not establish which thread prevented submission of
each recorded write.

The subsequent Xid again had draw `7b3c6d17fa0e01c0` first in flight, at
frame 6505 with arguments `(4, 4029, 0)`. All earlier breadcrumb markers had
completed. Maximal reconvergence did not prevent this recurrence. The run
ended before 500 s, with an NVIDIA no-memory event, 13,034 MiB peak RSS, and
the title watchdog fault. The frame timing includes the loading screen and
does not establish gameplay performance.

The residency bind path now uses one VirtualQuery walk to detect both
committed bytes and all-zero backing. The separate mapping-only check is
retained for non-zero-test mode and uncertain mapping results.

### 12.34 The recurring vertex shader has two descriptor waterfall loops

Small local stage dumps for draw `7b3c6d17fa0e01c0` show wave64 metadata
on both stages. The fragment shader has one machine block. The vertex
shader has 17 blocks and two self-looping descriptor waterfalls. Each
selects the first active lane, narrows EXEC to lanes with the same key,
reads an eight-DWORD descriptor, then removes that lane set before taking
the back edge. Each successful iteration must consume at least one lane.
A loop reaching thousands of iterations would therefore indicate a
translation or execution error for these two loops.

The current vertex emitter uses `InstanceIndex - BaseInstance` for its
instance VGPR. The draw fingerprints now report the original first
instance as well as the starting vertex or index. The saved SPIR-V
validates, which cannot show whether an input address or EXEC mask is
correct when the title runs. The vertex loop-limit run is a diagnostic
and does not establish visual parity.

The `cutscene-vs-loop` diagnostic reproduced the Xid on the same draw at
frame 5499 with 376 instances. The shorter vertex bound did not prevent
the failure. The follow-up uses the default bound and
`VISPOT_VS_FLAT_LOOPS=1` to emit the same vertex control flow without
nesting the native loops inside the dispatch loop. Offline translation
of the victim vertex stage emits three SPIR-V loops by default and one
with the diagnostic. Both variants pass Vulkan 1.3 SPIR-V validation.

The flat-loop run still hit the same Xid, at frame 6630 with 4,029
instances. The same pipeline and draw dimensions completed earlier on
the same list. Two fence timeouts preceded the hang with matching
recorded writes still unsubmitted. This points the next experiment
toward changing resources and submission state across draws. The
`cutscene-addresses` run enables the existing physical-address checker
and keeps the default vertex loop lowering. That checker records
addresses outside tracked live ranges before the access. An in-range
address can still refer to the wrong resource.

The targeted address-check run reproduced the Xid on the same draw at
frame 6720. The captured shader hashes matched the two configured
containers, and no address hits or saturation warnings were logged.
The translator packs native stages before the graphics pipeline-cache
lookup. Its successful hybrid translation path now also prints the
instrumented stage and container hash when address checking is selected.
A physical range check cannot validate the identity of an in-range
resource or detect an invalid Vulkan image-descriptor index.

The quality report now fails stability on launcher-detected Xids and
watchdog freezes. Previously this run passed stability because Wine
logged no access violation before the launcher stopped it.

### 12.35 Smaller host imports reproduce the same draw hang

The `uma-small-imports` run used 256 KiB host-import granularity and GPU
breadcrumbs. Swap usage exceeded 8 GiB, and the 360-second frame was black.
The same draw `7b3c6d17fa0e01c0` was first in flight at frame 5951
with arguments `(4, 4029, 0)`, followed by an NVIDIA Xid. Three preceding
draws with the same pipeline and dimensions completed on that list.
The smaller granularity therefore did not resolve either the hang or the
system memory pressure. The next rendering investigation needs to
distinguish the failing draw's resource and descriptor state from those
of its completed predecessors.

### 12.36 The warmed replay stalls on an indirect mesh command

The warmed revision-17 compute cache hit in both the SPIR-V and pipeline
stores. The replay still had five dark or uniform captures after the
120-second picture. NVIDIA reported Xid after frame 6711, with indirect
pipeline `05a478c4eb87796d` first in flight. An earlier indirect command
using the same pipeline completed on that list.

The follow-up with the integrated BVH backend and builder execution off
passed the Wine root-layout and batch-admission smoke test. At frame 6734,
the indirect readback for that pipeline decoded ordinary mesh group counts
such as `(2, 1, 1)`, `(36, 1, 1)`, and `(0, 1, 1)`. These successful
readbacks do not establish the arguments of the previous failing command.

The same follow-up observed two 64-thread BVH builder PSOs dispatched
without W32 (50 and 51, flags `0x20`) and a 32-thread PSO with W32 (48,
flags `0x8020`). Confirm shader-level wave operations for PSOs 50 and 51
before enabling the builder on NVIDIA.

### 12.37 The dark frame is already present in the title's input planes

In the `abi12-picture` replay, the composed output at presents 3600 and
4800 was 0.090% and 99.989% uniform, respectively. Plane 0 remained fully
transparent at both samples. Plane 1 changed from 0.074% uniform to
99.994% uniform while remaining fully opaque. Its corner RGB at 4800
was (32, 32, 44), matching the composed output's sampled RGB.

This locates the observed dark loading picture upstream of presentation
composition. It does not establish why the title stays in loading or
whether the absent scene is expected at that specific point.
