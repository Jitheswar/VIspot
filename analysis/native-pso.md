# Xbox-native PSOs (device `+0x218` slot 67, `+0x1c8` slot 57)

The D3D12.X device has two methods that create pipelines from shader parts
that are **already resident in title GPU memory** (CPU-visible: the shim reads
them in place). They are not DXBC. Until tranche 6 both returned
placeholders, and all work using them was skipped.

Sources:
- REA/Ghidra decompilation of the two creating functions (`scripts/rea.sh decompile`
  on the return addresses logged by the probe).
- Runtime dumps from `VISPOT_NATIVE_PROBE=1`, which logs descriptors and
  metadata blocks but never code.

Decoder: `crates/vispot-rdna2/src/native.rs` (unit-tested). C entry point:
`vr2_native_compute_desc`.

## Callers

| slot | method | creating function | key | how it is used |
|---|---|---|---|---|
| 67 | `+0x218` | `FUN_142480050` | hash map node (`next, prev, key`), descriptor at node `+0x18`, `[0]` = root signature passed in | `SetPipelineState` from `0x14248C341` → `Dispatch`: **compute** |
| 57 | `+0x1c8` | `FUN_1424774c0` (worker, iterates a list, locked) | descriptor at list node `+0x40`; the result is stored `>> 1` in an `unordered_map` keyed by a hash of node words 3..7 | `SetPipelineState` from `0x1400327BC` → `DrawInstanced`/`DrawIndexedInstanced`: **graphics** |

Both pass the same IID (`0x1461e06b8`) and an `out` pointer.

## Slot 67 (compute): 9 u64

```text
[0] root signature   [1] HwState* [2] 0x1c   [3] ShaderId* [4] 0x14
[5] code VA (title GPU memory)   [6] code size (0x180..0x1900, multiple of 0x40)
[7] Bindings*        [8] 24 + 32n
```

These are exactly the four `FSPX` section bodies of an `ACCC` chunk, held
separately (`HwState` → `ShaderId` → `Bindings` are contiguous in memory):

- **HwState:** `ident 0x4005cf00 0x6c090102 0`, threads (u16 x, y, then u16 z
  with the wave32 flag in the high half), RSRC1, RSRC2.
  Observed RSRC2 `0xb8a`: 5 user SGPRs, TGID x/y/z, TIDIG_COMP_CNT 1 (8×8×1 groups).
- **Code:** 9-dword hash prologue, then ISA.
- **Bindings:** version `0x403`, typically:
  - `0x401` static sampler (root param 11);
  - `0x300` SRV, `0x303` UAVs and `0x302` CBV, all in one descriptor table (user SGPR 4, root param 0);
  - `0x2` root descriptors as a raw V# (kind 6) in some shaders.

Execution goes through `vkexec.c` (ABI 2):

1. `vkx_create_compute_pso_native` validates the descriptor, checks the
   memory is readable, and copies the four parts to a private heap buffer
   (never to disk).
2. `vr2_translate_parts` builds `Accc::from_parts` and translates it.
3. The SPIR-V cache digest is the code digest with the HwState and bindings folded in.

## Slot 57 (graphics): 13 u64 (translated since tranche 7)

```text
[0] root signature
[1] register state* [2] 0x17c / 0x184
[3] interface*      [4] 0xbc
[5] PS code VA      [6] size        (0, 0: depth-only pipeline, no PS)
[7] PS bindings*    [8] 16 + 32n    (header: version 2, payload, code dwords, packed count)
[9] VS code VA      [10] size
[11] VS bindings*   [12] 16 + 32n
```

(Tranche 6 had the two stages swapped; the code digests settle the order.)

- **The blocks are transient.** The title reuses the state, interface and
  binding blocks after the call, so the shim copies them at creation. The code
  stays resident.
- **The stages are `shaders.rpf` programs.** Each code's hash-prologue digest
  (first two `v_nop` triples) equals the FSSM stage digest of one rpf
  container. `title::build_index` maps all 17,030 digests in about 0.5 s, and
  `vr2_title_open` / `vr2_title_dxbc` read the matching DXBC in memory. Both
  stages then go through the slot-86 hybrid path (`pso_stream_create_graphics`).
- **Interface block = input layout.** u32 count at `+0x4c`, then per element
  `{u32 name length incl. NUL, name, u32 semantic index, DXGI format, slot,
  byte offset, class, step}`, unaligned. Example: POSITION R32G32B32_FLOAT +0,
  COLOR R8G8B8A8_UNORM +12, TEXCOORD R32G32_FLOAT +16.
- **Register block (0x184 bytes).** `CB_BLEND0..7_CONTROL` at `+0xd0`, e.g.
  `0xe5010501` = ONE / INV_SRC_ALPHA, separate alpha, enabled. Raster and depth
  are not decoded yet; the defaults are no cull and depth off.
- **Render-target formats are not in the descriptor.** The backend PSO is
  created at the first draw for the bound RTV/DSV formats (`native_gfx.c`),
  then cached per format set.

### Raw descriptor tables

For these pipelines the title binds root descriptor tables that are **not in a
descriptor heap**. `FUN_140032130` allocates a table from a per-frame ring in
its own memory (`FUN_142484aa0`) and fills it on the CPU (`FUN_144d9efc0`).
It then binds `cpu + DAT_1475e73b0`.

That global is `shader-visible heap GPU start − CPU start`, which is 0 on
Xbox. Here it is `0x200000000 − 0xEC2A0000`, so the bound address must be
mapped back to the CPU pointer.

The table holds:
- VIspot view records the title copied there (`'VSDV'`, view id);
- raw V#s, whose bases are title CPU VAs;
- possibly raw T#s.

`vkexec.c raw_table` translates each use into a 64K-slot ring that follows
the heap slots of the graphics mirror:
- view records → the graphics-ABI slot of that view, with images given a
  reserved shader-visible slot (the top 4,096 slots of the shadow heap);
- V# bases → backend device addresses;
- T#s → `{index, class}`.

### Raster / depth / stencil (tranche 8)

There are four register-block sizes: 0x17c (no PS), 0x184, 0x18c and 0x194.
The tail grows with the word at `+0x0c`; the part up to `+0xf0` is common.
Decoded from 1,024 distinct blocks (`VISPOT_NATIVE_STATE_DUMP=1`):

| Offset | Register | Fields |
|---|---|---|
| `+0xa0` | `PA_SU_SC_MODE_CNTL` | `[0]` cull front, `[1]` cull back, `[2]` FACE (0 = CCW front, the D3D render-target convention) |
| `+0xb8` | `DB_DEPTH_CONTROL` | `[0]` stencil, `[1]` Z, `[2]` Z write, `[3]` depth bounds, `[6:4]` Z func, `[7]` back-face stencil, `[10:8]` / `[22:20]` stencil func |
| `+0xbc` | `DB_STENCILCONTROL` | fail / z-pass / z-fail, front then back |
| `+0xc0` | `DB_STENCIL_REF_MASK` | read mask `[15:8]`, write mask `[23:16]`; `+0xc4` holds the back face |
| `+0xcc` | `CB_TARGET_MASK` | 4 bits per MRT |
| `+0xd0` | `CB_BLEND0..7_CONTROL` | per MRT |

- AMD compare functions are `D3D12_COMPARISON_FUNC − 1`.
- Stencil ops map KEEP/ZERO/REPLACE/INCR(_SAT)/DECR(_SAT)/INVERT; ONES becomes REPLACE.
- Depth and stencil are dropped when no DSV is bound.
- `VISPOT_NATIVE_SAFE_STATE=1` restores the old defaults (no cull, depth off) for A/B tests.

The ring delta is no longer read from the exe. Candidates are the GPU − CPU
deltas of the shim's own shader-visible heaps (`desc_shader_visible_deltas`),
each validated by the CPU range being committed; failing that, the address
is used as is (Xbox semantics, delta 0).

### RECTLIST

The UI passes draw with Xbox topology `0x11`: three vertices per rectangle.
The fourth corner is `v3 = v0 + v2 - v1`, applied per attribute.

For slot-57 and slot-86 draws over a CPU-readable slot-0 vertex buffer,
`native_gfx.c` rewrites each rectangle as two triangles in a 32 MB upload
ring, using the PSO's input layout. Indexed draws are gathered through the
title's index buffer. A slot-86 PSO keeps its per-vertex layout as private
data on the backend PSO.

`ExecuteIndirect` under RECTLIST is only counted for now, because its
arguments may be GPU-written.

Slot-86 streams with topology class **19** are the Xbox class that goes with
RECTLIST. Since rectangles are expanded at draw time, class 19 is created as
a TRIANGLE pipeline.

### Result (tranche 7, ~170 s run)

- All slot-57 draws execute: ≥32,768 executed, 0 skipped.
- All present-target draws execute.
- The present probe reads 99.93% non-zero.
- Workspace-5 screenshots are 96.96% non-black: the title's dark UI
  background with the "ACCOUNT PICKER (Y)" prompt.

### Scalar buffer range

The title's CBV V#s carry a stride (16) with `num_records` in elements. RDNA2
`s_buffer_load` uses `num_records × stride` bytes when the stride is nonzero.
The emitter and the interpreter used to check `num_records` as bytes, which
zeroed the VS matrix and clipped every triangle.

## Title compute corpus

`shaders.rpf` holds 2,689 compute containers (DXIL kind 5). Their FSSM puts
the CS record at **stage-table entry 11** (`+0x70`), with all six graphics
stages absent. See `fssm.rs` (`Fssm::compute`) for the record fields: code,
flags, bindings, RSRC2 `+0x78`, threads `+0x7c/+0x80/+0x84`. The FSSM code
carries only the two digest triples of the prologue.

`tests/title_corpus.rs::title_cs_translate_and_validate` translates all of
them through `translator::title_compute_frontend` and runs `spirv-val` on
every module:
- **865/2689 (32.2%)** translate, all of them valid;
- the coverage floor is 30%.

The remaining gaps, in order:
1. Compute images other than 2D (1D, 2D-array, 3D, cube): the compute set 0
   has only 2D arrays.
2. Images loaded from a table at a dynamic offset (`DynamicTable`).
3. `s_getpc_b64`-relative data.
4. Non-immediate samplers.

## Tranche 6 translator changes

- **Multi-dimensional workgroups:** they run as a 1-D Vulkan group, with
  v0/v1/v2 rebuilt from the x-fastest linear index.
- **Partial waves:** a group smaller than one wave becomes one partial subgroup,
  with EXEC holding only the present lanes.
- **New instructions:** `v_mad_u32_u16` / `v_mad_i32_i16`, `s_bitcmp0/1_b32/b64`,
  `s_pack_{ll,lh,hh}_b32_b16`, `s_lshl/lshr_b64`, `s_ashr_i64`, LDS atomics
  (`ds_{add,sub,min,max,and,or,xor}` with and without `_rtn`), and
  `s_waitcnt_*cnt` (SOPK, no-op).
- **`v_cvt_pkrtz_f16_f32` fix:** it emitted invalid SPIR-V, which crashed the
  NVIDIA driver in `vkCreateComputePipelines`. It now rounds to nearest even;
  RTZ differs by at most 1 ulp.
- **ABI 2:** compute static samplers moved from set 0 binding 3 to a
  per-pipeline **set 1 binding 0** of immutable samplers built from the S#
  (`abi::SAMPLER_SET`). The executor also accepts table CBVs and root-V#
  bindings, and records compute root SRV/UAV VAs.

## Tranche 9: non-2D compute images, compute raw tables (ABI 3)

- **Non-2D images.** Compute shaders that access 1D, 3D or 2D-array images
  (MIMG dim 0/2/5), 2D images through dynamic tables, and `image_sample_l`
  now translate.
  - The emitter declares arrays of those image types that **alias** set 0
    bindings 0 (sampled) and 1 (storage), the graphics descriptor-aliasing
    model. It indexes them with dword 0 of the T# the shader loaded.
  - The compute mirror's image slots now hold `{slot index, class}`.
  - vkexec creates 1D / 2D-array / 3D / cube SRV and UAV views (explicit and
    default) with their real view type into the slot bindings.
  - The title CS corpus goes from 32.2% to 39.5% translated, all
    `spirv-val`-clean.
- **Compute raw tables.** The slot-67 shaders the title runs after setup bind
  root descriptor tables in the same per-frame ring as slot 57. `vkx_dispatch`
  translates them into a ring after the compute mirror:
  - view records become compute-ABI words;
  - images get reserved indices at the top of the image arrays (`cs_raw_image`);
  - raw V#s get backend addresses.
- **Result.** After first-run setup, every slot-57/86 draw and every RDNA2
  dispatch executes (0 skipped, 0 placeholders). The present image is still
  0.000% after "Confirm" (see the tranche-9 report).


## Intermittent black UI: findings (2026-11-28)

Scored with the setup script (`A` every 8 s, screenshots at 70/100/130/165 s;
a good boot shows the brightness/subtitles/legal screens, a bad one is all
zero from about 130 s). Over 40 boots on HEAD-based builds, about half are
good, with no setting at 6/6. Runs that add hitches around the logo-to-setup
transition (draw fingerprints, GPU readback probes) skew bad.

What a bad boot looks like:
- The composite (slot-57 PSO, VS `04cf10b4`, blend ONE/INV_SRC_ALPHA) runs
  every frame and samples the interface target (3840x2160 RGBA8, a
  display-flag committed resource). That target stays entirely zero
  (`composite-source probe`, RGB and alpha).
- The interface draws (24-30 per frame: text `acf05b29`, fills `56e99966`,
  glyph-cache quads `5e1fb701`, slot-86 panels) do run, and they render into
  the same resource the composite samples (`VISPOT_DRAW_FP` rt0 vs the
  composite's raw slot 1). It is not a split resource.
- The frame differs from a good boot's at the same present: no full-screen
  slot-86 draws into the present target before the composite, and extra
  quads into a separate offscreen target. The title is at an earlier point
  of its flow (logo stage), not drawing the setup screens invisibly.

Ruled out, each with at least one bad boot under the condition:
- Depth/stencil: `VISPOT_GFX_NO_DEPTH=1` (no depth or stencil test in any
  translated PSO).
- Slot-57 register-block decode races: `VISPOT_NATIVE_STATE_LOG=1` shows the
  nine menu PSOs' blocks, write masks and blend states identical in good and
  bad boots.
- Two backend images at one title VA (VA-only view materialised before the
  placement): the interface target is not placed. Duplicates do occur
  (transient RG16 pools, about 200 per boot, now logged) but in good and bad
  boots alike.
- Composite vertex colour or fade: the composite's vertex colour is
  `ffffffff` in both.
- A blocked title thread: three `winedbg bt all` snapshots per boot show the
  same thread set in good and bad boots. Bink workers are idle in both by
  140 s.
- Wine audio: `WINEDLLOVERRIDES=winepulse.drv,winealsa.drv=d` still gives 1
  bad boot in 4.
- Undispatchable exceptions (`Exception frame is not in stack limits`): 1-2
  per boot regardless of outcome.

Side finding (not the cause, but a real bug): raw-table slots whose second
16 bytes hold float data (`1.0` = `0x3f800000`) are rewritten by
`raw_vsharp(w + 4)` as if they were a V#: zeroed or relocated.

Open: why the title's flow stalls after the logo in about half the boots,
while every thread looks the same. The title then keeps drawing its
logo-stage passes. Next candidates are a polled completion the title gates
the next screen on (a GPU-written value or fence read by the CPU; a
file-I/O completion outside DirectStorage), or a title timer with a timeout
path that a hitch triggers.

### Update: the boot flow is not stalled (2026-11-28, later)

`VISPOT_DRAW_FP` now logs each draw's title call chain (`fp bt`, module
offsets) and the device address each raw V# translates to. At the same
present (#1700), a bad boot (`bt1`) and a good boot (`bt2`) issue **identical
command streams**: the same draws, PSOs, render targets and call chains, the
same vertices (at a ring offset 0x4000 apart), the same descriptor-table
contents (view formats and sizes, the first 4 KiB behind every raw V#) and
the same root constants. The title draws the setup UI in bad boots too, and
the result is black. A title state-machine stall is therefore not the
cause; the fault is nondeterminism below the title.

Ruled out since, each with bad boots under the condition (setup script,
175 s):
- Raw V# translation of the constant ring (below 4 GiB): every base
  translates to a non-zero device address in good and bad boots.
- Stale small textures: `VISPOT_TEX_SCAN_EVERY=262144` rescans every texture
  up to 256 KiB on every submission (2 bad of 6).
- CPU snapshots overwriting the interface target: none ever hit it. Two
  GPU-rendered 2x2 RGBA32F targets *are* overwritten on same-page write-watch
  hits; that is a real bug, unrelated here (no UI draw samples them).
- Uninitialised GPU memory: a vkd3d-proton experiment that zero-cleared every
  RT/DS/UAV image on its initial transition (reverted) still gave 2 bad of 4.
- Round-robin rescans (`scan_round`): 2 good of 6; no change in the black
  rate.

Remaining suspects: GPU-side ordering between queues or lists (the
interface target cleared or overwritten after the UI pass), and concurrency
in the recording layer outside the per-draw table ring (whose reservation is
atomic).

### Update: GDKX-backed checks (2026-11-28, evening)

- `VISPOT_UI_PROBE=<present#>` copies the interface target into a readback
  inside the title's list, right before the composite. In 6 boots all read 0%
  at present 1700. Caveat: those boots also ran the global-barrier
  experiment, and none was clearly good, so a good-boot reference is still
  missing. The probe's barrier assumes PIXEL_SHADER_RESOURCE.
- SyncTop/BottomOfPipeX (list slots 131/132, now identified from the official
  header) as full global barriers made black boots more frequent (2 good of
  9). It is opt-in (`VISPOT_SYNC_X=1`).
- Every boot meets every WaitOnMemory at submit (no waits, no timeouts), so
  the memwait path is not what races.
- Slot 72 now follows the official Write64BitValueBottomOfPipeX flags, but
  the title only ever requests GPU timestamps there, so nothing changes.
- Early-boot crashes (`ucrtbase memset` from `game+0x3e1a999`) in one series
  came from a shared xg_xs.dll built from another delegate's uncommitted
  work, not from these changes.

### Root cause: overlapping host-memory imports (2026-11-28, night)

**Bisection.** `VISPOT_UI_PROBE=<present#>` copies the interface target into
small readbacks inside the title's lists. Each probe copies 8 full-width bands
of 16 rows, because a second full 33 MB readback fails with E_OUTOFMEMORY.
The probes arm from that present and lock onto the first 3840x2160 RGBA8
non-present target drawn. They capture:
- after its clear;
- after UI draws 1 and 2 of frame A;
- after frame B's last UI draw;
- before frame B's composite.

Each probe reports the non-zero fraction 30 presents later. For the first
draws it also logs the full state: PSO description (`ngfx_describe`), first
viewport and scissor (slots 21/22 are now tracked), RTV/DSV, topology and
vertices read through the index buffer.

Series X profile, present 3200 (setup screens), 11 boots (5 good, 6 bad):

| Point | Good | Bad |
|---|---|---|
| Draw 1: slot-86 full-screen triangle | black, alpha 1 | black, alpha 1 |
| Draw 2: slot-86 RECTLIST quad `40a1c2b28b4bd1e8` | clears to 0,0,0,0 | clears to 0,0,0,0 |
| Draw 3: native VS `2ef33934` / PS `e607033b` | 100% non-zero | 0% |
| Last UI draw / before composite | 100% | 0% |

Draw 3 is indexed, 30 indices, R16 index buffer, stride-16 vertices (two
RGBA8 colours plus an R32G32 position), blend SRC_ALPHA/INV_SRC_ALPHA. The
first divergence is draw 3. Its PSO state hash, blend, viewport, scissor,
RT/DS formats, index range, vertex words and CB bytes are identical in good
and bad boots. There are no root constants.

**GPU vs CPU bytes.** At draw 3 the probe copies the index range, the vertex
range and the first raw-table V# (the CB) on the GPU timeline through the
backend buffers. It compares them with the title bytes snapshotted when the
draw was recorded, then repeats the copy 10 presents later:

| Boots | Index buffer | Vertex buffer | CB |
|---|---|---|---|
| Good | identical | identical | identical |
| Bad | identical | 98 of 128 bytes differ: the GPU reads zeros; still zeros 10 presents later, CPU bytes unchanged | identical |

So this is not a race with the title rewriting its ring. The backend heap
behind the vertex buffer is **persistently not the title's memory**.

**Mechanism.** The index and vertex rings sit in one 1.17 GB committed
XMemVirtualAlloc block (0xDF0000..0x4A1F0000). `heap_for` imports ordinary
committed memory starting at `VirtualQuery(va).BaseAddress`, which is va's
page, not the allocation start. The index buffer was looked up first, which
imported 0x5917000..end as heap A. The vertex buffer below it then imported
0x57F7000..end as heap B: a second host-pointer import over the same pages
as A, plus a prefix. In bad boots the GPU reads zeros through B's prefix,
where the vertex ring lives; A reads correctly. Good boots show the same two
imports but read correctly, so the failure is nondeterministic below us
(winevulkan/driver host-pointer import of overlapping ranges).

**What doesn't fix it.** Write-faulting every page before import does not
help: the pages were already populated (1.1 GB in 7 ms).

**Fix.** `heap_for` now imports the whole committed run of the allocation
that holds va, from its start. Every later lookup in that allocation then
falls inside the one heap, so there are no overlapping imports.
`VISPOT_IMPORT_WHOLE_ALLOCATION=0` restores the old behaviour.

| Build | Series X | Series S |
|---|---|---|
| Before the fix | about 55% bad over 23 boots; 7 good / 5 bad on HEAD DLLs | not measured |
| With the fix | 11/11 good, every GPU vertex copy identical | 6/6 good, setup screens at 165 s |

The S boots ran with no probes.

xmem physical runs (`VispotXMemMappedRun`) can still be re-imported with the
same base and a larger size as pages get mapped (e.g. 0x7FF401860000 +0x3200000,
then +0x4b00000, then +0x66f0000). That is the same overlap class. No failure
is attributed to it yet; it is the next candidate if any GPU-sees-zeros
symptom remains.

**GDKX docs on list state.** Xbox command lists don't inherit state across
ExecuteCommandListsX submissions or bundles beyond desktop D3D12 rules. Only
HiStencil (per resource) and shader limits (per PSO) persist. The title never
calls ExecuteCommandListsX (list slot 89).
