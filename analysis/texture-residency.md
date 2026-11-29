# In-world texture working set and lossless residency (2026-11-29)

All game runs here use `VISPOT_MESH_DRAW=0`. It is a diagnostic that skips
mesh draws, because the first in-world `DispatchMesh` hangs the GPU (Xid 109,
handled separately). Machine: RTX 3050 Laptop 6 GB (DXGI budget ~5.5 GB),
15.6 GB RAM.

## Measurements (telemetry in `tex_report`, every 120 presents)

| Run | Point | Live textures | Backend (est.) | Bindable now | GPU targets | CPU-sourced title memory, summed / distinct |
|---|---|---|---|---|---|---|
| rz0 | late story loading | 18,061 | 3,190 MiB | 17,320 (98%) | 817, 1,616 MiB | — |
| rz1 | entering the world | 20,672 | 4,240 MiB | 14,246 = 3,648 MiB | 817, 1,616 MiB | 1,527 / 1,213 MiB |
| rz1 | in the world, ~30 s before death | 27,344 | 7,898 MiB | 20,677 = 7,144 MiB | 818, 1,617 MiB | 4,995 / 3,763 MiB |
| rz3 | in the world, residency on | 28,646 | 8,251 MiB | 21,457 = 6,347 MiB | 817, 1,616 MiB | — |

- "Backend" is `GetResourceAllocationInfo` (64 KiB-aligned). It overstates
  small textures: vkd3d-proton suballocates small committed images aligned
  only to `bufferImageGranularity`.
- **Bindable** means a view of the texture sits in a shader-visible slot, or a
  raw-table slot (vkexec). Translated shaders read the bindless index from the
  descriptor window on the GPU (`rdna2-translator.md`, ABI v1). So the CPU
  cannot know which bindable texture a draw samples. The title's 1.2M-slot
  heap keeps a descriptor for nearly every streamed texture.
- In the world, 6,400-7,200 CPU-sourced textures (0.6-1.9 GB) are **not**
  bindable. No shader can reach them.
- GPU targets (RT/UAV) never overlap in title memory.
- CPU-sourced textures overlap heavily. The title places new textures over
  older ones' memory and releases almost none (released: 41-63).
- Staging is not the problem: its peak is 55-440 MiB, transient.
- At death in rz1: VRAM was full and "system" was 6.1 GB, of which 2.4 GB
  were host imports. That leaves ~3.7 GB of device allocations spilled into
  pinned system memory. RSS was 9.3 GB. NVRM `system_mem.c` allocations then
  fail, and the NVIDIA driver faults inside `vkAllocateMemory`.

## What was done: reserved images backed while reachable (7bff5fd)

See `shims/d3d12_xs/texture_upload.c` ("Residency") and `residency.h`.

- **Eligible textures.** CPU-sourced 2D placed textures of at least
  `VISPOT_TEX_RESERVED_MIN_KIB` (256) get a reserved backend image. Its 64 KiB
  tiles come from pooled 64 MiB heaps. Title memory stays the truth.
- **Binding.** A texture is bound and uploaded in full before the first
  submission that can reach it. Reaching it means a view of it in a
  shader-visible or raw-table slot (descriptors.c keeps a per-slot reference),
  a copy, or a barrier.
- **Unbinding.** A texture is unbound once it has been unreachable for
  `VISPOT_TEX_EVICT_AFTER` (120) submissions. Under DXGI budget pressure the
  limit is 8 submissions. Either way, every title submission that could reach
  it must have completed first. Per-queue fences are checked on the CPU, and
  no GPU queue waits on title work, so there are no cross-queue cycles.
- **Pinning.** GPU-written textures (copy destination, write-state barrier)
  are never unbound.
- **Off switch.** `VISPOT_TEX_RESIDENCY=0` gives the old behaviour.
- **Why the idle rule matters.** The driver spills to system memory while
  DXGI still reports headroom (rz2: 4.5 of 5.56 GB used, ~600 MiB already
  spilled). So idle eviction, not the budget, does the work.

This is exact: anything a shader can reach is backed with the current
title bytes. Tests: `tests/win/residency_policy`, `tests/win/d3d12_residency`.

| Run | Code | World reached | Survival in the world | NVRM OOM | Notes |
|---|---|---|---|---|---|
| rz1 | telemetry only | yes | ~720 presents (~33 s), then AV | 14 | spill ~3.7 GB |
| rz2 | residency, budget trigger only | no (loading slow; 720 s run) | — | 0 | no evictions: budget never "full" |
| rz3 | + idle eviction | yes | ~2,400 presents (~110 s), then driver fault | 14 | 3.4 of 4.9 GB reserved backed; spill ~1.2 GB |
| rz4 | `VISPOT_TEX_RESERVED_MIN_KIB=64` | — | stopped | — | bad threshold: 64 KiB-aligned allocation info makes ~10k tiny 16x4 textures one 64 KiB tile each (17.6k reserved); keep 256 |
| rz5 | 7bff5fd + overlap telemetry | yes | ~1,440 presents (~65 s), then driver fault in `vkAllocateMemory` | 18-26 (window includes another agent's run) | 2.0 of 4.3 GB reserved backed; **spill ~0.5 GB**; RSS 8.5 GB |

Run-to-run variance is large (menus/loading timing with `scripts/inputs/auto.txt`),
so survival times are indicative only. After residency, VRAM spill is small
(~0.5 GB vs ~3.7 GB); the remaining failure is NVIDIA's pinned system-memory
allocations failing under host RAM pressure (title RSS 8.5-9 GB on 15.6 GB,
plus the desktop and other agents' builds). rz5 also measured the
"overwritten texture" potential: 909 backed textures, 528 MiB, overlapped by
newer ones (all bindable).

## Why this is not enough, and the options left

In the world the title keeps ~6.3 GB of backend textures *bindable*: 1.6 GB
GPU targets plus ~4.7 GB CPU-sourced. That is more than the 5.5 GB budget.
No exact rule can unbind a texture a shader can reach. So one of these is
needed:

1. **Overwritten textures.** A texture whose title memory a newer texture
   now occupies, and whose bytes were then rewritten. On the console, sampling
   it reads the new texture's bytes, so its own image is meaningless. Dropping
   it saves up to the title overlap (~1.2 GB in rz1, and it grows over time).
   - Not exact: it cannot tell "overwritten by the newer texture" from "the
     title re-initialised the older alias". Sampling a dropped texture gives
     zeros, not the console's garbage.
   - Measured in rz5: 528 MiB of backed textures (all still bindable). That
     would not close the gap on its own.
2. **Reclaim the title copy of uploaded textures** (now the most valuable
   lever, since RAM is what fails) (production-optimization.md
   technique 3). RAM, not VRAM, is what finally fails, and the title copy is
   ~3.8 GB.
   - Exact only with page protection on every alias. xmem maps each physical
     page at least twice: the title view and the chunk view.
   - Restoring needs a GPU readback plus XG re-tiling, verified to round-trip
     byte-exactly before reclaiming.
   - Pinned host imports must be excluded.
   - This is an xmem and d3d12_xs change, not a tuning knob.
3. **GPU usage feedback.** The translator marks the bindless indices it
   loads into a usage buffer, which gives per-frame usage. That only informs
   *which* bindable textures to demote. A demoted texture must still be
   readable, so it needs system-memory placement and helps VRAM, not RAM.
