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

## Verification standard

Every change is measured, not assumed: frame-time series (median and 1% lows)
from the `frame timing` log, VRAM/RAM/pinned peaks, `journalctl -k` free of
NVRM out-of-memory errors, and the Windows test suite. Long soak runs
(`scripts/inputs/auto.txt` into story loading and the world) guard against
leaks and regressions.
