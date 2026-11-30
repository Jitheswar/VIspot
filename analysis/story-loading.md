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

### 11.1 Crash 2 again with page reuse ruled out: what really gates the no-slot index (2026-11-30, static analysis)

New run `.cache/logs/q-all8.log`: xmem never reuses a mapped page (no such frees were logged).
The crash was `AV read 0x81b561348 at 0x144DBD74D`, about 4 min after boot, with
`rax=0x4e0d360 rbx=0 rcx=0xf6b rsi=0 rdi=0xffffffff r9=0x11c`. It ran on thread 0168, which created
the D3D12 device and runs the render loop.

Sources: REA/Ghidra decompilation and small `scripts/dis.sh` windows. Writers were found by
streaming `llvm-objdump` of `.text` through `grep` for `0x1220c(`, `0x12300(`, `0x12190(` and
`0x12194(`; nothing was stored. The game was not run.

**Correction to §11 crash 2: the per-pass flag is not the anomaly.**

- `ctx+0x1220c == 1` is the default state of every context, including the main one:
  - The base constructor `0x141b4d880` → `0x141b4d8f0` stores `1` at `0x141b4d910`.
  - The main context is built by the same chain: `0x145cabc90` → `0x145861bc0` → `0x141b4d880`.
- **Writers of `ctx+0x1220c`:**
  1. The base constructor (`1`).
  2. Two virtual setters, `this->ctx->flag = dl`, at slot 9 of the per-context
     state-tracking interfaces:
     - `0x142492270`, vtable `0x1461ecfc0`, context type 0.
     - `0x1455acf30`, vtable `0x1461ed2c0`, context types 1 and 2.
     - `0x144e6b090` creates these interfaces lazily per tracking index and stores them in
       `0x1475e7ec0[idx]`. Their callers are indirect and were not resolved.
  3. About 14 render-pass functions that clear the flag on the thread's current context (TLS `+0x12a8`)
     around one call and then store `1` again (not a save/restore). Examples: `0x1401028ab`/`0x1401028e0`,
     `0x1401239cd`/`0x1401239f3`, `0x1404d58f6`/`0x1404d5926`, `0x1415b594a`/`0x1415b59e3`, the
     `0x14356b702`…`0x143597c88` family, and `0x1415cceb4`/`0x1415cd674`(`bpl`)/`0x1415cd8c9`.
- **Readers:** about 60 `cmpb $1, 0x1220c(ctx)` sites. Each one gates a call to the "first touch in
  this epoch" recorder `0x144dbd700` (66 call sites).
- So the flag means "record state-tracking first touches on this context". It is 1 on the main
  context almost all the time, on the console too. **Confidence: high.**

**Writers of `ctx+0x12300` (pending-list slot):**

- The only writer is `0x14583648d` in `0x145836440`. It takes a slot from the 5-bit mask
  `0x1475ddb7c`, or stores `-1` when the no-slot flag is passed.
- The main context is built with the no-slot flag (`0x14247b249`: `0x141b4d9f0(ctx, 1)`) and is
  published as `DAT_1475defe8` (`0x145eb2550`, called at `0x14247b4bc`).
- The five slots belong to the five "Subrender:%02u" worker contexts that `0x1443c38a0` creates.
- `0x142483ab0` releases a slot. `0x144dbd700` and `0x144dbe4d8` read it.
- There is no other store (the other `0x12300` hits are this-adjust thunks of a sub-object).
  **Confidence: high.**

**What actually decides whether the main context reaches `0x144dbd700`:**

- Every context has a tracking index `ctx+0x12190` and an epoch `ctx+0x12194`.
  - The index is allocated from the 16-bit mask `0x1475e7eb8` at `0x145eb21b0`, with at most 12
    live columns (`0x1475e7ec0[12]`). It is released at `0x1424751c0`, which sets `0x80808080`.
  - Each per-resource tracking entry (`[0x14a943ac0][id-1]`) has:
    - `+0x00`: 5 per-slot pending-node pointers.
    - `+0x50`: 12 per-index epochs.
    - `+0x80`: the subresource count.
    - `+0x84`: one `[state, stamp]` column per tracking index.
- **Epoch writers:**
  - `0x14247b4b2` sets the main context's epoch to 0.
  - The subrender job `0x1443c4370` increments its own graphics context's epoch at `0x1443c4466`.
  - `0x144e89c50` increments the epoch of that job's compute context.
  - Nothing increments the main context's epoch, so **the main epoch is always 0**.
- **The crash path** (backtrace `0x1443c3d6e` → `0x1402a438e` → `0x142474fb9` → `0x144e3b11f` →
  `0x144dbd6f6` → `0x144dbde22` → `0x144dbe2e9` → `0x144dbfe22`):
  1. The render loop finished a subrender job. It waited on that job's event with
     `WaitForSingleObject` (`0x1401784d0`).
  2. It merges the job's pending list on the main context with `0x1402a42d0` → `0x142474f80`.
  3. One pending resource's current state in the main column is `0x1c` (aliased out). Activating
     it makes `0x144dbf3c0` walk the resource's alias list (`res+0x30`, type-2 nodes) and deactivate
     each alias.
  4. For an alias whose stamp in the context's column differs from the context's epoch, the title
     records a first touch through `0x144dbd700`.
  5. The crash is at the call `0x144dbfe1d`. That is the multi-subresource branch where some
     subresources match and some do not.
- **The invariant the title relies on:** the main context never records first touches, because
  every stamp in the main column equals 0. Main-context code writes only epoch 0 (`0x144dbf3c0`
  stamps, and `0x144da9960` → `0x144da9b00`, which uses the main context's index and epoch).
- **So the anomaly is a non-zero stamp in the main context's column of an alias entry, not the flag.**
  The fault registers agree: `esi` = main epoch = 0, and `ebx` = `entry+0x50[idx_main]` = 0.
- **Consequence: crash 2 is not the zeroing event behind crashes 1 and 3.**
  - Zeroed tracking memory gives stamp 0, which matches, and state 0, which is not `0x1c`. Neither
    takes this path.
  - Crash 2 needs non-zero data in a column the main context owns. **Confidence: high** for the
    mechanism.

The candidates, which the code cannot tell apart, are:

- **(a) Tracking-index collision.** Another live context holds the main context's index. That needs
  a free of the main index or a double allocation.
- **(b) Column spill.** The context at `idx_main - 1` writes `[state, stamp]` for a subresource
  index `>= count` (`+0x80`), which lands in the main column. This is possible only if main's index
  is not 0.
- **(c) Stale or foreign entry.** The alias's entry was reused for a resource with a different
  subresource count, or overwritten.

**Questions 2 and 3: do our shims or threading feed this predicate?**

- **No D3D12.X return value is an input.**
  - The slot, index, epoch, flag, alias list and stamps are all title CPU bookkeeping.
  - The D3D12 calls on the path are void-style:
    - `0x140036bc0` opens the main list.
    - Barriers are recorded through the list vtable.
    - `0x140060780` closes the list.
  - Calls logged as unimplemented next to the crash cannot steer it, because each discards its
    result:
    - List slots 75 (`SetPixelShaderDepthForceZOrderX`, from `0x140032820`) and 142
      (`OMSetSampleMaskX`, from `0x1400329e9`), on subrender thread 01f0.
    - `ID3D12DeviceX[71]` from `0x14511f261`. It is a descriptor-writing device call whose result
      is ignored. A skipped descriptor is a GPU-side issue, not this one.
  - Not inputs either: fence values and `GetCompletedValue`, `WaitFrameEventX` / `PresentX` /
    `SetFrameIntervalX`, and XMem calls.
  - The only indirect influence is the alias list. Aliasing comes from the title's own placement
    in its heaps, using resource sizes and alignments. Those come from XG / GetResourceAllocationInfo,
    and xg_xs uses the official GDKX layouts. **Confidence: medium-high.**
- **No cross-thread use of the main context.**
  - The merge runs on the render thread that owns the main context, the same thread as usual.
  - It switches TLS `+0x12a8` to `DAT_1475defe8` only inside `0x142474f80`.
  - It runs only after `WaitForSingleObject` on the job's event, which is set at the end of the
    worker loop `0x1443c4140`.
  - Workers may keep recording later jobs during a merge. They write only their own slot and index
    columns, so this is a race only if (a) or (b) holds.
  - None of our calls sits between a job's completion and that event. Its creation (`0x1419ecd00`),
    set and wait are kernel32/ntsync. **Confidence: medium-high.**

**Recommended runtime change (diagnostic, not a title patch).** Extend `fault_report` in
`shims/xmem/xmem.c`:

1. Print all general-purpose registers (`rbp` and `r10`–`r15` are missing). At this site
   `r14` = context, `r13` = tracking entry, `r15` = alias resource and `ebp` = tracking index.
2. When `Rip == game+0x4dbd74d`, dump with `readable_qword` guards:
   - Context: `+0xc`, `+0x12190`, `+0x12194`, `+0x1220c`, `+0x12295`, `+0x12300`.
   - Entry: `+0x50`, the 12 epochs, `+0x80` count, and the `[state, stamp]` pairs of every
     column, capped at a few hundred pairs.
   - The alias resource: `+0x10`, `+0x12`, `+0x30`.
   - The globals `0x1475e7eb8` (index mask) and `0x1475ddb7c` (slot mask).
   - For each `0x1475e7ec0[i]` interface: its context (`[iface+8]`), and that context's
     `+0x12190`, `+0x12194`, `+0x12295` and `+0x12300`.

   One crash with this dump decides between (a), (b) and (c):
   - (a): two live contexts share an index.
   - (b): the non-zero main-column stamps equal the epoch of the context at `idx_main - 1`.
   - (c): the stamps match no context's epoch.

   The existing `VISPOT_FAULT_PEEK` can already read the globals, for example
   `1475defe8>12190,1475e7eb8,1475ddb7c`. It cannot read the register-relative entry.

No shim behaviour change is indicated by the static evidence. Do not try to recover from this fault
in the vectored exception handler: skipping the record leaves the main list without the alias
barrier.
