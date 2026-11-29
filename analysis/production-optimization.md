# Production-grade optimization plan (lossless)

Owner requirement (2026-11-28): optimize the way professional console-to-PC
ports do — no memory leaks, low RAM/VRAM use, smooth frame pacing — **without
losing quality**. Quality-reducing measures (mip dropping, resolution cuts,
removed effects) are allowed only as opt-in settings that are off by default.

Target hardware (measured): RTX 3050 6 GB Laptop GPU, NVIDIA 615.78, 13th-gen
Intel i5 (hybrid P/E cores, 16 threads), 15 GB RAM. Title runs its Series S
profile (1080p, owner's choice).

## Why memory is the first problem

A console has one unified memory pool. VIspot keeps the title's memory (the
title reads, writes and streams into it) *and* a separate Vulkan image for every
placed texture. One story-loading run reached 4.6 GB of title physical pages,
3.4 GB of pinned host imports and 18,598 live texture images; the NVIDIA kernel
driver then logged `NV_ERR_NO_MEMORY` (VRAM and pinned system memory), texture
creation failed, and the title crashed in its own error path (`game+0x6eb3f2`).

## Techniques, mapped to VIspot

| Technique (console→PC practice) | VIspot work | Quality impact |
|---|---|---|
| Lifetime tracking, deferred destruction on GPU fences, leak telemetry | Free backend images/staging when the title releases a resource or re-places over its memory | none |
| OS-style residency management (D3D12 residency, WDDM paging) | Per-texture last-used frame from bound descriptors; `SetResidencyPriority`/`Evict`/`MakeResident`, which vkd3d maps to `VK_EXT_memory_priority` + `VK_EXT_pageable_device_local_memory` (driver pages VRAM↔RAM itself) | none (cold textures may be slower to sample until promoted) |
| Split unified memory: CPU-written GPU data in host-visible VRAM | Resizable BAR type (DEVICE_LOCAL+HOST_VISIBLE) for per-frame rings instead of pinning large title-memory ranges | none |
| Sub-allocation instead of one allocation per resource | vkd3d heaps; avoid dedicated allocations for small textures | none |
| Bounded transient memory | Reused staging/upload ring with fences | none |
| Graceful pressure handling | Evict and retry before failing an allocation; never hand the title NULL while eviction is possible | none |
| Memory budget telemetry | VRAM/pinned/RAM used vs `VK_EXT_memory_budget` in the periodic stats line; soak tests (hours, flat RSS/VRAM) | none |
| PSO/pipeline caching and precompilation | `VK_KHR_pipeline_binary` app-managed cache for slow pipelines; offline `vispot precompile` warming (AGENTS.md); `VK_EXT_graphics_pipeline_library` fast linking | none |
| Remove CPU trap overhead | Patch title CLZERO/MONITORX/MWAITX loops in memory at first trap (game files untouched) | none |
| Keep the GPU fed | Turn title WaitOnMemory into GPU-side waits; no CPU spins between submissions | none |
| Frame pacing | Triple buffering, present cadence, `VK_NV_low_latency2`; measure 1%-low frame times, not just averages | none |
| Hybrid CPU scheduling | Keep the title's main/render/submission threads on P-cores; workers may use E-cores | none |
| Asset decode off the critical path | DirectStorage zlib/BCPack on a worker pool sized from `available_parallelism()` | none |

## Unified console memory on a split-memory PC

On the console the CPU and GPU share one pool and one address space: the title
writes data with the CPU and the GPU reads the same bytes (and vice versa), with
no uploads. A PC has separate VRAM and system RAM. Emulators and ports bridge
this with four techniques, all lossless:

1. **Classify memory by its declared use, and place each class where it is
   cheapest.** The title declares the use of every graphics allocation through
   its page protection (official GDKX values, `graphics-memory-overview.md`):

   | `prot` (seen in our logs) | Decoded | Console class | VIspot placement |
   |---|---|---|---|
   | `0x4` | PAGE_READWRITE only | CPU-only | system RAM only; never pinned or imported |
   | `0x2404` | RW + WRITECOMBINE (`0x400`) + GRAPHICS_READWRITE (`0x2000`) | "Garlic": CPU writes, GPU reads | textures → VRAM images + dirty tracking; buffers → GPU reads the import, hot ranges via ReBAR |
   | `0x22004` | RW + GRAPHICS_READWRITE + GRAPHICS_COHERENT (`0x20000`) | "Onion": GPU writes, CPU reads | CPU-cached system RAM the GPU writes directly (host import) |
   | `0x1004` / `0x1404` | (WC +) GRAPHICS_READONLY (`0x1000`) | GPU read-only | GPU copy with dirty tracking |
   | `0x8404` | WC + GRAPHICS_EXECUTE_READ | shader / code memory | CPU-only for VIspot (shaders are translated) |
   | `0x42404` | + GRAPHICS_NOCACHE (`0x40000`) | fence / uncached writeback | host-coherent, immediately visible |
   | `0x801` | NOACCESS + GRAPHICS_NOACCESS (`0x800`) | reserved GPU view | only pages mapped later matter |

   Other flags: GRAPHICS_NOACCESS `0x800`, GRAPHICS_EXECUTE `0x4000`,
   GRAPHICS_EXECUTE_READWRITE `0x10000`. Physical-page allocations carry
   `XALLOC_MEMTYPE_*` types (xmem.h): 0 heap cacheable, 1 graphics WC,
   2 WC GPU read-only, 3 graphics cacheable (onion), 4 cacheable noncoherent GPU
   read-only, 5/6 command buffers, 7–9 physical, 10 GPU uncached, 11 shader,
   12 executable WC.

2. **Exact coherency through page protection instead of hashing.** Write-protect
   the CPU pages behind GPU copies (every alias of the physical page, from the
   xmem alias table); a write fault marks the range dirty and it is re-uploaded
   at the next submission. Pages whose current data lives on the GPU are
   read-protected; a read fault downloads it. This is the "texture/buffer cache"
   technique used by console emulators; it replaces the snapshot-and-hash
   tracker (exact, and near-zero cost when nothing changes).
3. **One owner per resource, synced lazily.** GPU-only resources (render
   targets, UAV outputs) need no system-RAM copy until the CPU touches them;
   their title pages can stay uncommitted until a fault. Uploaded, CPU-untouched
   texture data is an advanced reclaim candidate (write-back cache restored from
   VRAM on CPU access), only after 2 is proven.
4. **Zero-copy where the layout allows.** Buffers are already read by the GPU
   directly from imported title memory; hot CPU-written ranges can live in
   ReBAR VRAM (DEVICE_LOCAL + HOST_VISIBLE on this GPU).

## Verification standard

Every change is measured, not assumed: frame-time series (median and 1% lows)
from the `frame timing` log, VRAM/RAM/pinned peaks, `journalctl -k` free of
NVRM out-of-memory errors, and the Windows test suite. Long soak runs
(`scripts/inputs/auto.txt` into story loading and the world) guard against
leaks and regressions.

## Strategy: where the UMA tax is paid (owner discussion, 2026-11-29)

- A compatibility layer has a ceiling: data that both CPU and GPU touch must
  exist on both sides and be synchronized. That baseline cost cannot be
  removed without rebuilding the renderer for PC. A full decompile, non-UMA
  rewrite and recompile is out of scope: it is enormous, decompiled game code
  must never enter the repo, and it would still need every RDNA2 shader
  translated, because the title ships no other shader form.
- VIspot's advantages over a generic Xbox emulator:
  - the CPU runs natively, so there is no CPU translation tax;
  - VIspot is title-specific, so it can use the title's own knowledge of what
    each allocation is for (RAGE allocators, declared memory classes),
    instead of usage heuristics.
- Therefore:
  1. Informed placement. Hook the few title allocator / placement choke
     points (analysis/rhi-map.md), where purpose is known, and place memory
     as a PC port would:
     - GPU-only textures and targets in VRAM;
     - per-frame CPU-written rings in ReBAR;
     - readback data in host memory.
     Hook only where the call frequency times the hook cost is clearly below
     the saving.
  2. Exact page-protection coherency for data that genuinely crosses
     (write-protect, then dirty upload; read-protect, then download on
     fault). No "no-copy" guesses: an unexpected access is always caught.
  3. Every mechanism is measured (faults/s, cost per fault, bytes copied per
     frame, frame time) and kept only on a measured win. Each has an off
     switch.
