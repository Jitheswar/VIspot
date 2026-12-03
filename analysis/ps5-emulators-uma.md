# PS4/PS5 emulators and the UMA-to-discrete-GPU problem

Clean-room survey, 2026-11-29. Facts and mechanisms only, written in our own
words. **No code was copied.** All three projects were read from shallow
clones in `target/ref/` (deleted afterwards) and through the GitHub API.

| Project | What it is | License | Revision read |
|---|---|---|---|
| shadPS4 (`shadps4-emu/shadPS4`) | PS4 emulator: HLE kernel, native x86 CPU, GCN-to-SPIR-V, Vulkan | GPL-2.0-or-later | `a575ac28` (2026-11-29) |
| Kyty (`InoriRus/Kyty`) | PS4/PS5 emulator, early. Default branch last changed 2022 | MIT | `4733b7e1` (2022-10-03) |
| "anyps5" = AnyPS5 (`boykopovar/AnyPS5`) | Not an emulator. A **relinker**: it turns the PS5 ELF into a native PE/ELF and supplies native prx libraries (`libSceAgcDriver` over Vulkan). Its CPU model is the same as VIspot's | GPL-2.0-only | `1341e222` (2026-11-30) |

Identification: "AnyPS5" is `github.com/boykopovar/AnyPS5`, public since
2026-08 and covered in the press (Tom's Hardware, Notebookcheck). The same
author also has `boykopovar/AnyBox` (GPL-2.0), an early Xbox Series
compatibility layer for Windows that uses AnyPS5's RDNA recompiler. It does
not render a frame yet. "KytyPS5", which press articles mention, is a
different project from InoriRus/Kyty and was not studied.

GPL rule: we may reuse ideas and mechanisms (they are not copyrightable), but
no code, structure-by-structure ports or shader sources from shadPS4 or
AnyPS5/AnyBox.

---

## 1. Guest memory to host

| | shadPS4 | Kyty | AnyPS5 |
|---|---|---|---|
| CPU-side guest memory | Host pages from the HLE memory manager (`core/memory/`). Copies use `MemoryManager::CopySparseMemory` / `TryWriteBacking` | Plain host memory | Native process memory. Linux uses a memfd-style shared backing where needed |
| GPU-side buffers | **One sparse device-local buffer ("arena") per 4 GiB of guest VA**. 16 KiB or larger sparse blocks are made resident on demand (`vkQueueBindSparse` batched before each submit). There are no per-resource buffers and no overlap joins (`buffer_cache.cpp`, PR #5047 `965c97c8`) | **A separate Vulkan object per guest resource**: storage buffers are `HOST_VISIBLE\|COHERENT\|CACHED`, vertex/index/images are `DEVICE_LOCAL` filled from staging | **Imports guest memory**: `VK_EXT_external_memory_host` where the driver allows it, dma-buf (udmabuf) on Linux, otherwise copies. Imports are made in 64 MiB windows under an LRU budget (`GuestBufferMemory.cpp`) |
| `VK_EXT_external_memory_host` | Tried in the DMA PR #2819 (`f9bbde9c`). The current tree has no import code: everything goes into the device-local mirror | No | Yes, but with probes (see section 6) |
| Pointer (BDA) access from shaders | A device-local BDA page table holds one device address per sparse block. A shader access to a non-resident block reads null and sets a bit in a **GPU fault bitmap**. A compute pass compacts the bitmap, and the CPU makes those blocks resident for the next frame (`fault_manager.cpp`, `spirv_emit_context.cpp` ~L1225) | No | BDA page tables plus a fault buffer as well |

## 2. CPU writes to the GPU

**shadPS4** (`page_manager.cpp`, `buffer_cache/region_manager.h`, `memory_tracker.h`)
- 4 KiB pages. Each 16 MiB region keeps two bitsets: CPU-dirty and
  GPU-dirty, as 64-bit words plus a per-region summary word for fast
  "any set / any clear" checks. A lock-free early-out skips calls that would
  change nothing (#5277).
- Each page has a watcher count (u8 for writers, u8 for readers). Protection
  changes only when a count crosses zero. Adjacent pages with the same new
  protection are merged into one `mprotect` or `UFFDIO_WRITEPROTECT` call.
  Locks are per region instead of one global lock (#3155, #3070).
- Fault paths: SIGSEGV with `mprotect` (default), or **synchronous
  userfaultfd write-protect** (`--userfaultfd`, #5036). A handler thread
  reads fault messages, invalidates the page, then `UFFDIO_WAKE`s the
  faulting thread. `UFFD_FEATURE_THREAD_ID` detects faults raised by the GPU
  command thread itself, to avoid deadlocks (#5040, #5069).
- On a write fault, the page is marked CPU-dirty and unprotected. The guest
  then writes it freely until the next GPU use.
- Upload on use: `ObtainBuffer`, then `ForEachUploadRange` merges dirty
  pages into runs. All runs go into one staging allocation and one
  `vkCmdCopyBuffer`, after which the pages are re-protected.
- **Hot small data:** a read-only access of 16 KiB or less
  (`STREAM_THRESHOLD`) that the GPU has not modified is copied into a 128 MiB
  device-local stream ring every time and is never tracked. This avoids
  render-pass breaks and protect/fault churn on constants.
- There is **no per-page "fault N times, then stream" counter** on the CPU
  write path. The tracker keeps no history.
- Lesson on batching uploads: #5100 deferred uploads into batched "upload
  command buffers" per fence packet. #5165 removed this four days later
  because reordered uploads corrupted data. Batching uploads across guest
  fence points needs exact ordering.

**Kyty** (`Graphics/Objects/GpuMemory.cpp`)
- No page protection. `GpuMemoryWatcherEnabled()` returns false.
- Each object is re-hashed (xxHash64 over its whole range) when it is first
  used in each new submit. If the hash changed, the whole object is
  re-uploaded. This is simple and correct, but the cost grows with the bytes
  bound per submit.

**AnyPS5** (`core/libs/prx/libc/src/GuestWriteWatch.cpp`, `libSceAgcDriver/Execution/src/GuestMemory.cpp`)
- Linux: **asynchronous userfaultfd write-protect
  (`UFFD_FEATURE_WP_ASYNC` + `WP_UNPOPULATED`) collected with the
  `PAGEMAP_SCAN` ioctl** (`PM_SCAN_WP_MATCHING`, category
  `PAGE_IS_WRITTEN`). A CPU store never traps: the kernel clears the
  write-protect bit itself. At collect time, one ioctl returns the written
  runs and re-arms them. This needs Linux 6.7 or newer and is checked at
  startup. Windows uses `MEM_WRITE_WATCH` + `GetWriteWatch`. macOS uses
  `mprotect` faults and unprotects a 64 KiB "fault-ahead" block per fault.
- Collected writes are stamped per 64 KiB block with a generation.
  Collection happens at "collect epochs": submission start, a
  `WAIT_REG_MEM` the CPU may satisfy, drains, and reaping completions.
  Caches (resources, descriptor tables, draws) keep "proofs" that stay valid
  until `GuestMemory::BreakProofs` moves a serial.
- Memory outside the watch, or imports whose driver drops tracking, falls
  back to byte comparison against a snapshot, memoised per epoch and stamp.
- Hot draw inputs: vertex and index data are bound in place from the host
  import (no copy). The exception is NVIDIA's Windows driver, where they are
  copied unless the draw reads them at most 512 times (see section 6).

## 3. GPU writes to the CPU

| | shadPS4 | Kyty | AnyPS5 |
|---|---|---|---|
| Default | `readbacksMode = Disabled`: GPU-written buffer data is **not** copied back to guest memory | At every label/EOP write: wait for the GPU to go idle, then copy every in-use writable storage buffer (and readable render textures) back | Pending GPU results (storage images, "unit shadows", labels) are stored to guest memory at labels, at hooked CPU reads and at idle |
| Precise path | `Precise`: GPU-dirty pages are **read-protected** (reader watcher). A CPU read or write fault flushes them. `Relaxed` (#4085, #4091): only write faults flush. It is "far better" for Bloodborne, with stutter during loads | No | macOS: "label read traps": `PROT_NONE` at the label, and the first touch stores the whole image (`docs/dev/debt/libSceAgcDriver.md` L244) |
| Download granularity | **Widened to a 512 KiB window around the fault** (#4839 `e5fcae6a`). Servicing one 4 KiB page per fault broke open-world inFAMOUS: scattered faults caused a storm | Whole object | Whole image or 64 KiB block units |
| Images | Linear or small (width ≤ 8) GPU-written images are queued for **async download at the next fence/submit** (`readback_linear_images`, #3204, #4743). Since #5571 the CPU waits once per batch, not once per image | As above | As above |
| Merging with concurrent CPU stores | Not handled | Not handled | `WriteChangedKeepingGuest`: a byte takes the GPU value only where the shader changed it **and** guest memory still holds the value from upload time, so a CPU store made in between survives |

Unmerged design worth knowing: shadPS4 #3404 (Readback optimizations).
- Insight: on UMA, the guest must still **fence** before it reads GPU output.
- Mechanism: guess which label writes are CPU fences. A label that the GPU
  itself waits on with `WAIT_REG_MEM` is treated as a GPU-to-GPU barrier,
  not a CPU fence.
- Read-protection of GPU-dirty pages is deferred until such a fence.
- "Preemptive download": a page flushed more than a threshold number of
  times gets its future GPU data copied back asynchronously and eagerly. A
  later fault then only waits; it does not copy.

## 4. Texture cache

**shadPS4** (`texture_cache/texture_cache.cpp`, `tile_manager.cpp`)
- **Lookup:** a multi-level page table with 256 KiB granularity, from
  guest address to image ids. Key = address + `ImageInfo` (size, format,
  tile mode, mips/layers). Compatible-format views are reused.
- **Overlap resolution:**
  - same address with a different block size, or a different tile mode:
    the old image is freed if unused for 32 ticks (pool reuse);
  - a sub-image becomes a view (mip/slice);
  - a larger image "expands", copying the old contents into a new image.
- **CPU invalidation:** images write-protect their pages. A write inside
  the image marks it `CpuDirty`. A write only to a shared head or tail page
  untracks that page and **hashes the partial edge**; the hash is checked on
  the next re-track. Images smaller than a page become `MaybeCpuDirty`, and
  a hash of the first 8x8 texels decides whether to re-upload.
- **Storage-buffer writes** that alias an image mark it `GpuDirty`
  (re-upload from the buffer arena on next use).
- **Detiling:** on the GPU, with compute shaders for micro and macro tiling
  at 8 to 128 bpp. The tiled data goes into a staging or arena buffer, is
  detiled, then copied into the image. The reverse (retile) path is used for
  downloads.
- **VRAM pressure:**
  - Trigger, pressure and critical thresholds come from the
    `VK_EXT_memory_budget` total (fixed 1.5 / 3 GiB if no budget).
  - An LRU by tick evicts images older than 16, 80 or 160 ticks, 10 to 40
    per pass.
  - GPU-modified images are downloaded (retiled) to guest memory before
    deletion, and only under pressure.
  - A sampler GC is bounded by `maxSamplerAllocationCount`.
  - Bug class found (#5450 `eedf851a`): evicting an image whose pages had
    already been untracked wrote stale texture data over memory the title
    had reused for its heap (6 of 6 runs crashed before the fix, 0 of 7
    after). Only download on eviction when every page is still tracked.

**Kyty**
- Objects are matched by address range with an explicit overlap relation
  table (Equals / Contains / Crosses, per object type pair), plus a few
  "scenarios" (mip generation, texture triplets).
- Detiling runs **on the CPU** (`Tile.cpp`), with re-hash per submit.
- No VRAM budget or eviction. Objects die only on guest free/unmap or by
  overlap rules.

**AnyPS5**
- The sampled-texture cache is keyed by the 8-dword T# descriptor.
- RDNA2 swizzle modes (256 B / 4 KB / 64 KB, with `_X` pipe-bank XOR) are
  detiled and retiled by **GPU compute** (`TextureDetiler.cpp`). Large
  surfaces are split into bands.
- The resource cache is bounded by element and byte counts, LRU. Arrays
  above `maxImageArrayLayers` are windowed to the slices viewed.

## 5. Buffer cache: shader accesses vs guest memory

- **shadPS4:**
  - Every V#/SSBO binding resolves to (arena buffer, offset). Data is the
    device-local mirror, synced by the tracker.
  - Written bindings mark pages GPU-dirty and record `gpu_modified_ranges`.
  - Shaders that dereference raw pointers ("DMA") read through the BDA page
    table, with the fault-bitmap residency loop.
  - Performance history:
    - DMA was "quite slow, mainly because of the amount of memory
      protections and synced buffers" (#3070).
    - The 16 KiB-page buffer scheme with join-on-overlap caused GB-scale VRAM
      spikes and a two-pass binding (#5047). Sparse arenas removed both.
  - No frame-time figures are published in those PRs.
- **Kyty:** one Vulkan buffer per guest resource. Storage buffers sit in
  host-visible cached memory, so the GPU reads system memory over PCIe.
- **AnyPS5:**
  - Imported guest memory is bound in place for reads.
  - **Written or atomic elements are staged:** copied to device memory
    before the dispatch or draw and copied back after it, with the
    changed-bytes merge above.
  - Known cost: ASTRO BOT binds 8 and 12 MiB light-cluster buffers in six
    draws per frame, and each draw moves the whole buffer across the bus.
    Keeping one device-local copy across consecutive GPU users is listed as
    not implemented (debt L420).

## 6. Measured costs and lessons

| Source | Finding |
|---|---|
| Wine MR 7871 (Gofman), via AnyPS5 and Wine lists | Fault-based write watch is slow because of the **SIGSEGV round trip and `mprotect` VMA split/merge**. Async uffd + `PAGEMAP_SCAN` removes both. **The installed `/usr/lib/wine/x86_64-unix/ntdll.so` (and Proton-GE) contains the `UFFDIO_WRITEPROTECT`/`PAGEMAP_SCAN` paths**, so `GetWriteWatch` under VIspot's Wine is already fault-free on this 7.2 kernel |
| shadPS4 #4839 | 4 KiB-per-fault readback servicing caused fault storms that broke open-world rendering. 512 KiB windows fixed it and were faster |
| shadPS4 #4085 | Read-protection (Precise) is costly. Write-only fault detection (Relaxed) kept correctness for the vertex-explosion case at much lower cost. Precise readbacks are off by default |
| shadPS4 #5571 | Syncing each image download separately meant one GPU idle wait per image. Batching to one wait fixed The Last Guardian's slowdown (found with `perf`) |
| shadPS4 #5165 | Reordering uploads to batch them corrupted data. Order must follow guest fence points |
| AnyPS5 ARCHITECTURE L165 | NVIDIA Windows driver: shader reads of a **host-pointer import are far slower** than device memory (Astro Bot: 164 vs 45 ms of draws per frame). Binding Astroneer's small hot inputs in place raised GPU time from 41 to 68 ms. A reads-count threshold (≤ 512) brought it to 42 ms |
| AnyPS5 ARCHITECTURE L166 | On Linux RADV, the **first submission that uses a 3 GiB dma-buf import stalled about 2 s** (kernel page mapping). Fix: "settle" each large import with a 4-byte GPU copy on a side queue right after it is made. Some drivers mark every page of a host import as written until its first GPU use completes, so write-watch results are wrong until then. AnyPS5 probes each driver (`ProbeImportWriteProtection`) |
| AnyPS5 debt L266 | On Linux, host-pointer imports can **drop uffd write tracking**, while udmabuf imports keep it. udmabuf is limited to 64 MiB by default (`size_limit_mb`). NVIDIA's proprietary driver imports no dma-buf |
| VIspot `analysis/d3d12-loader-reference.md` L175 | The D3D12 reference loader reference: each `GetWriteWatch` call costs about 3.5 µs whatever the range size, so ranges closer than 64 MiB are merged |

---

## Applicable to VIspot (ranked)

Case: native CPU, D3D12.X, explicit fences, and the title declares memory
classes (garlic/onion style, GPU read-only, CPU-cached/WC, D3D12 heap types).

1. **Trust declarations first; track only what can cross.** None of the
   emulators has reliable intent, so they track everything (shadPS4) or
   compare bytes (AnyPS5). VIspot can:
   - place GPU-read-only and GPU-only classes device-local, uploaded once
     at creation or at an explicit update, with no tracking;
   - keep CPU-written per-frame classes in ReBAR rings or host-visible
     memory;
   - send READBACK classes to host-cached memory.

   Tracking then covers only the residue, which is what keeps fault and
   scan cost bounded. This matches the UMA strategy in
   `production-optimization.md`.
2. **Async write tracking, not fault-based protection.** Use
   `MEM_WRITE_WATCH` + `GetWriteWatch(WRITE_WATCH_FLAG_RESET)` once per
   `ExecuteCommandLists` (Wine maps it to uffd `WP_ASYNC` + `PAGEMAP_SCAN`),
   or call the same ioctls directly from a Unixlib. Merge watched ranges to
   amortise the per-call cost. Stamp 64 KiB blocks with generations and let
   caches hold "valid since generation N" proofs (AnyPS5's epoch model).
   This removes fault storms by construction, because a store never traps.
   Keep `mprotect`/SIGSEGV only for read traps.
3. **Fence-driven GPU-to-CPU, never read-protect by default.** D3D12 gives
   what shadPS4 #3404 had to guess: the title must `Signal` and wait (or poll
   a fence) before it reads GPU output.
   - Copy GPU-written host-visible ranges back at fence completion,
     asynchronously, in one batch per fence (#5571).
   - Reserve read-protection for ranges that history shows are read, and
     service faults in widened windows (512 KiB, #4839).
   - Pages that keep faulting switch to eager preemptive download (#3404).
4. **Device-local write staging with a changed-bytes merge.** For writable
   buffers that must stay in host-visible guest memory: copy them in before
   the GPU work, copy back after, and keep the CPU's byte wherever the CPU
   changed it in between (snapshot compare, as in AnyPS5). Keep the
   device-local copy across consecutive GPU users; AnyPS5's open debt shows
   the cost of not doing so.
5. **Small hot data goes through a ring, not tracking.** shadPS4 copies
   read-only accesses of 16 KiB or less into a device-local stream ring on
   every use. Do the same for root constants, root CBVs and small CPU-written
   descriptor or constant blocks that are not already in ReBAR.
6. **Avoid relying on host-pointer imports on NVIDIA.** Shader reads of
   imports are 3 to 4 times slower than device memory on NVIDIA. dma-buf
   imports are not supported on the proprietary driver. On Linux, imports
   can drop write tracking. If imports are used at all:
   - probe tracking per driver;
   - limit them to sequential, low-reuse data;
   - "settle" large imports right after creation.
7. **Texture cache hygiene** (shadPS4 lessons): GPU compute detiling (already
   the `xg_xs`/addrlib direction); hash partial edge pages; budget, pressure
   and critical thresholds from `VK_EXT_memory_budget`; LRU eviction by
   tick. Download on evict only when every page is still tracked (#5450).
   Never evict GPU-modified images without pressure.
8. **Sparse VA mirror + BDA page table (shadPS4 #5047, #2819).** Only if the
   title's D3D12.X GPU virtual addresses (root descriptors, `ExecuteIndirect`
   arguments, raw BDA in RDNA2 shaders) are used outside resources VIspot
   knows. A device-local sparse buffer per 4 GiB of VA with on-demand
   residency gives stable (buffer, offset) handles without overlap joins.
   The GPU fault bitmap reports non-resident pointer targets for the next
   frame.
9. **Do not adopt Kyty's per-submit full-object hashing**, except for small
   objects. Its cost grows with bound bytes every submit.

## Sources

- shadPS4 `a575ac2843da28a7e7cf2d066a5d79650a195a4c`:
  - `src/video_core/page_manager.{h,cpp}`
  - `buffer_cache/{buffer_cache.cpp,region_manager.h,region_definitions.h,memory_tracker.h,fault_manager.cpp}`
  - `texture_cache/{texture_cache.cpp,tile_manager.cpp}`
  - `host_shaders/fault_buffer_process.comp`
  - `shader_recompiler/backend/spirv/spirv_emit_context.cpp`
  - `renderer_vulkan/vk_rasterizer.cpp`
  - `core/emulator_settings.h` (`GpuReadbacksMode`)
- shadPS4 PRs (merge commit):
  - DMA, BDA and fault buffer:
    - #2819 `f9bbde9c` (DMA, BDA, host import attempt)
    - #3809 `3f86c2e9` (fault manager)
  - Page manager, region manager and userfaultfd:
    - #3070 `be12305f`, #3155 `9f37ede3` (page and region manager)
    - #5036 `5b92da8f`, #5040 `42c555b7`, #5069 `4c564cf2` (uffd)
    - #5277 `99e33b7e` (lock-free region bypass)
  - Readbacks:
    - #3178 `0594dac4` (readbacks)
    - #4085 `6a8c50c3`, #4091 `636efaf2` (Relaxed/Precise)
    - #4839 `e5fcae6a` (512 KiB window)
    - #3404 (unmerged: fence detection, preemptive downloads)
  - Image downloads and texture GC:
    - #3204 `7fedbd52`, #4743 `9f31e643`, #5571 `914e78c3` (image downloads)
    - #3350 `841aa9e4`, #3396 `e6faa2e3`, #5450 `eedf851a` (GC)
  - Buffer cache, uploads and budgets:
    - #5047 `965c97c8` (sparse arenas)
    - #5100 `1eab1796`, #5165 `fca10b26` (upload batching added, then removed)
    - #5193 `2338a06f` (budget floors)
    - #3374 `d9108cd3` (tile manager rework)
- Kyty `4733b7e1c91b10554a52007903d74dc76c39a230`:
  - `source/emulator/src/Graphics/Objects/{GpuMemory,StorageBuffer,RenderTexture,Texture}.cpp`
  - `source/emulator/src/Graphics/Tile.cpp`
- AnyPS5 `1341e2228ec9992adc11c687475a67497b4a2a10`:
  - `docs/dev/ARCHITECTURE.md` (L163-166, L205-212)
  - `docs/dev/debt/libSceAgcDriver.md` (L242-266, L415-427)
  - `core/libs/prx/libc/src/GuestWriteWatch.cpp`
  - `core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp`
  - `core/libs/prx/libSceAgcDriver/Graphics/src/{GuestBufferMemory,TextureDetiler,TextureCache,Texture}.cpp`
- AnyBox: `github.com/boykopovar/AnyBox` README (status only).
- Wine async uffd write watches: MR 7871 (Paul Gofman),
  <https://list.winehq.org/archives/list/wine-gitlab@list.winehq.org/thread/KFDYRF6H53TAVE5I5NROLFJS74UV6GNO>.
  Presence checked with `strings` on the local `ntdll.so`.
- Identification of AnyPS5:
  <https://www.tomshardware.com/video-games/playstation/open-source-anyps5-dumps-emulation-to-run-playstation-5-console-games-natively-on-pc-amd-zen-2-architecture-enables-proton-like-binary-translation-for-windows-and-linux>,
  <https://www.notebookcheck.net/Playing-PS5-titles-on-PC-might-be-possible-using-a-different-route-altogether-with-AnyPS5.1409700.0.html>.
