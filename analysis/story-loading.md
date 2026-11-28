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
  skips the draws, and it removes the hang.
- **Texture working set.** In the world the title keeps 22,000-27,000
  textures live (5.5-6.1 GB in title layout, ~4 GB distinct memory) and
  releases about 60. VRAM fills and 2-3 GB spill into pinned system memory.
  NVRM system-memory allocations then fail at 330-430 s.
  `VISPOT_MESH_GIANT_COMPILES=1` and `MALLOC_ARENA_MAX=2` do not change this.
  Fitting the texture set losslessly needs the residency work in
  production-optimization.md ("Unified console memory", technique 3), or
  backend images created at first use.

`VISPOT_ALLOC_TRACE=1` (xmem) attributes live virtual memory to call stacks.
