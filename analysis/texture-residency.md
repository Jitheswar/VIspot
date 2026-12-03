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

## Title-memory reclaim (option 2, implemented)

`texture_upload.c` "Title-memory reclaim", `xmem/physmem.c` "Reclaim
guards", `d3d12_xs/title_hooks.c`, `shims/vispot_unix` (Unixlib).
Opt-in: `VISPOT_TEX_RECLAIM=1` (off by default, see "Game results"); it also
stays off when `vispot_unix.dll` is missing (e.g. an older `VISPOT_DLL_DIR`).

Two record kinds: **image records** (uploaded textures, rebuilt from a GPU
readback as below) and **zero records** (textures whose title bytes are all
zero, verified under the read-only guard: discarded pages already read as
zeros, so a restore only reopens them; no image is involved, so unbacked and
never-uploaded textures qualify).

### Host mechanisms, measured under Wine 11.20 (probe, 512 MiB)

| Memory | Discard | RSS after | Restore without exposing zeros |
|---|---|---|---|
| private (`VirtualAlloc`) | `VirtualAlloc(MEM_RESET)` on the PAGE_NOACCESS range | RssAnon 525 → 1 MiB; reads 0 | `/proc/self/mem` write (FOLL_FORCE reaches PAGE_NOACCESS private pages), then reopen |
| physical (xmem pagefile sections, shmem) | `MEM_RESET` / `DiscardVirtualMemory` keep the data (no free); `madvise(MADV_REMOVE)` on the chunk view frees it for every view | RssShmem 512 MiB → 4 KiB | write through xmem's chunk view while the title's aliases stay PAGE_NOACCESS |

- A raw `syscall` from PE code does not reach Linux under Wine 11 (it
  returns STATUS_NOT_IMPLEMENTED: Wine treats it as an NT system call). So
  `MADV_REMOVE` and the `/proc/self/mem` write go through a Wine Unixlib:
  `vispot_unix.dll` (builtin-marked PE, `winebuild --builtin`) +
  `vispot_unix.so`, in `target/win64-dlls/unix/`. Wine only loads it as a
  builtin when its PE half exists in system32 and WINEDLLPATH has the pair;
  `scripts/run.sh` does both and sets `vispot_unix=b`.
- Reading a hole of a shmem page re-allocates it, so discarded pages must
  stay inaccessible until restored (they do).
- `ReadProcessMemory` on PAGE_NOACCESS pages fails cleanly
  (ERROR_PARTIAL_COPY), so texture snapshots restore and retry only on failure.

### What is exact, and why

restored bytes = retile(read-back image) XOR residual, where residual = title
bytes XOR retile(image) computed while every alias was read-only, from the
same image. The image cannot change while reclaimed: nothing uploads into it,
unbinds it or lets the GPU write it before the title bytes are restored, and a
digest of the read-back rows taken at reclaim is re-checked at every restore
(counted as "digest mismatches"; must stay 0). Bytes no subresource covers
(mip padding, stale data) live in the residual; textures whose residual is
over 1/16 of their size are not reclaimed.

Restore triggers: CPU fault on any alias (vectored handler, any thread);
xmem map/unmap/free/scatter or DirectStorage page writes touching a guarded
page (guard hook, before xmem's lock is taken); XCRDAPI VA writes; title
`VirtualAlloc`/`VirtualFree`/`ReadFile`/`WriteFile` (in-memory import hooks
of the title's own modules); a GPU import of the range (memory.c); a new
texture placed over it; and before the image changes (GPU write, dirty
upload, residency unbind, release). A write fault marks the whole texture
dirty (the write may come through another alias).

Excluded: GPU targets, pinned (GPU-written) textures, video planes, spans not
aligned to 64 KiB (physical) / 4 KiB (private), textures overlapping another
live texture, and pages imported for the GPU (by title VA or chunk view).

Lock order: memory.c lock → upload_lock → (rc span table | xmem lock), the
last two innermost. XCRDAPI's storage-write notifications no longer take
upload_lock (they run inside xmem's page callback, which holds xmem's lock);
completions are queued under `io_lock` and marked dirty at the next
submission, before anything inspects textures.

Knobs: `VISPOT_TEX_RECLAIM_QUIET` (submissions unchanged before reclaim,
240; also the back-off base after restores), `VISPOT_TEX_RECLAIM_MIB` (read-
back per batch, 16), `VISPOT_TEX_RECLAIM_MIN_KIB` (256),
`VISPOT_TEX_RECLAIM_TRACE=1` (every step). The periodic report line
`d3d12_xs: reclaim:` gives discarded MiB, residual, restores by reason,
restore mean/max ms, pass ms, rejects by reason.

### Test

`tests/win/d3d12_reclaim`: 512x512 RGBA8, 10 mips, 1.4 MiB title layout with
a pattern in non-texel bytes, in xmem physical pages mapped at two VAs, plus
the same texture in private memory. Reclaimed (both aliases PAGE_NOACCESS),
read back through the alias then the title VA: every byte equal, including
43,712 residual bytes; written through the alias after a second reclaim:
restored first, new bytes kept, GPU image re-uploaded and checked; reclaimed
a third time from the new bytes. Fault path: 1.0 ms for the private
1.4 MiB texture; 13 ms for the first physical one (includes creating the
restore queue).

### Game results (VISPOT_MESH_DRAW=0, Series S, scripts/quality-run.sh, 1200 s)

| Run | Reclaim | Died at | Cause | RSS peak | Reclaimed |
|---|---|---|---|---|---|
| rz5 (before, 9967090) | — | ~65 s in the world | NVRM OOM in vkAllocateMemory | 8.5 GB | — |
| rc1 | image records | ~300 s, story loading | VRAM full → NVRM OOM (10) in vkAllocateMemory | 9.3 GB | 45 MiB |
| rc2 | + per-state telemetry | ~306 s, story loading | same (10 NVRM OOM) | 9.3 GB | 58 MiB |
| rc3 | + zero records | ~304 s, story loading | same (8) | 9.7 GB | 71 MiB |
| **rc0** | **off** (same DLLs) | **~340 s, story loading** | **same** | 9.5 GB | — |
| rc4, rc5 | on + RAM-by-state telemetry | ~300 s | same (6) | 9.0 / 9.5 GB | 70-79 MiB |

No run reached the world, with or without reclaim; rc0 shows the loading
death is not caused by reclaim (it also happens in the other agent's
mhfinal run). Every run: 0 digest mismatches, 0 restore failures, 0 visual
parity regressions.

What the telemetry shows (rc5, last report before the death):
- `memory: VRAM 5576/5576 MiB, system 5931 MiB, host imports 2277 MiB`: VRAM
  is full and ~3.6 GB of device allocations sit in pinned system memory. RSS
  jumps from ~5 GB to ~9.5 GB within 30 s at that point in every run. That
  spill, not title texture pages, is what exhausts host RAM.
- Title physical pages in use stay at 4,712 MiB the whole run (allocated up
  front).
- **"CPU-sourced distinct 4188 MiB" is VA, not RAM.** Counting distinct
  *mapped* physical pages (aliases once, unmapped slots not at all) plus
  private bytes, all CPU-sourced textures together hold ~1.6 GB:
  never uploaded 475 + 355 (private), small (< 256 KiB) 299 + 10, changed
  recently 234, backing off 161 + 25, reclaimed 58 + 13. Most never-uploaded
  textures are sparse: their spans are largely unmapped (xmem refused 568
  guards, 1,173 MiB, "slot unmapped").
- Uploaded, quiet, aligned textures (what image records target) are a small
  slice in loading. Rejects: unaligned 99 MiB (4 KiB-aligned textures inside
  shared 64 KiB pages), overlap 19 MiB, imported 24 MiB, residual 37 MiB.
- Cost: the reclaim pass took ~466 ms per 120 presents (~3.9 ms/present on the
  submission thread) for ~70 MiB held. Restores: mean 1.2-3.5 ms, max 19 ms;
  almost all from xmem remaps (the title remapping pages under a texture).

So reclaim is exact and works, but in the phase that currently kills the run
it can free at most ~1.6 GB (realistically a few hundred MiB) against a
~3.6 GB device-memory spill. It stays opt-in. Next levers, in order:
1. Keep device allocations out of pinned system memory once VRAM is full
   (the spill): budget-driven eviction before allocation, smaller reserved
   pools, mip-drop for cold textures.
2. Then re-measure in the world (rz5-style): if the title texture RAM there is
   large, extend reclaim to multi-texture records (shared 64 KiB pages) and to
   the mapped subset of sparse textures, and move the verify work off the
   submission thread.

## Late-loading VRAM spill: measured and fixed (bf4d078, fa075ef, d0f25ac, 94984a4)

Series S, scripts/inputs/auto.txt, `scripts/quality-run.sh`. Before: every
run died ~290-340 s into story loading (VRAM 5,576/5,576 MiB, ~3.6 GB of
device allocations in pinned system memory, NVRM out-of-memory,
`vkAllocateMemory` fault).

### What the device memory was (ledger, `device memory by kind`)

memory.c tags every backend resource and heap with a token
(SetPrivateDataInterface; vkd3d releases it with the object), so live bytes
per kind are exact. Bytes are GetResourceAllocationInfo sizes (64 KiB-aligned:
this overstates small committed images, which vkd3d suballocates; the
"unattributed" remainder goes negative by ~0.3-0.6 GB because of it).

| Kind (late loading, m1/p1) | MiB |
|---|---|
| render targets (434) | 1,267-1,283 |
| depth (352) | 472 |
| UAV-only (382) | 343 |
| committed CPU-sourced textures (< 256 KiB, 17-30k) | 1,150-2,380 (overstated) |
| reserved texture pools (before) | up to 5,500 (rc5) / 3,264 (p1) |
| title committed resources | 152 |
| staging | transient, peak 518 |
| unattributed (vkd3d heaps, pipelines, swapchain) | ~350-500 |

The reserved pool was the variable part. Of its resident tiles at the end of
m1 (727 MiB, 1,872 MiB if every reachable texture were bound): 723 textures
were only *partly* mapped (title pages of their large mips not mapped yet), and
a per-mip rule would back 314 MiB of them. In rc5/p1, 1.6-1.8 GB of the resident
pool belonged to textures a newer placement had overlapped.

Other measurements:
- GPU targets: 817 textures over 1,590 MiB of title VA, but only **272 MiB of
  distinct physical pages** (xmem): on the console render targets alias
  physical memory. We hold 2.1 GB of RT/DS/UAV images for them. Aliasing them
  by physical page is the largest remaining lossless VRAM lever (~1.8 GB).
- CPU-sourced textures: 3.5 GB distinct VA but 584 MiB of mapped physical
  pages at ~300 s.
- Committed CPU-sourced images by title size (p3): < 16 KiB 20,798 (1,305 MiB
  at 64 KiB each, overstated), 16-64 KiB 2,665, 64-128 KiB 1,167, >= 128 KiB
  2,239; 7,875 of them overlapped by newer placements.

### Fixes

1. **Per-unit residency** (texture_upload.c "Residency units"). A reserved
   texture is backed per unit (each standard mip, plus the packed tail), only
   for units whose title span has committed pages. Unbound tiles read zero
   (`residencyNonResidentStrict`). Units bind before the next submission once
   xmem maps their pages (`VispotXMemMapChanges`, a ring of changed ranges) or
   a staggered re-check finds them (private memory), and are released once the
   title unmaps them and every earlier submission has completed. GPU-written
   textures stay fully backed. Partly mapped textures now upload their mapped
   bytes (before: a single unmapped page meant no upload at all).
2. **Superseded units**: units over committed pages that a newer placement
   occupies are released and not rebound; those bytes are the newer
   texture's on the console. `VISPOT_TEX_SUPERSEDE=0` keeps them.
3. **Zero content** (exact): units whose title bytes are all zero get no tiles;
   bound units found all-zero at upload are released. Re-checked on map
   changes, DirectStorage and CPU write notifications (XCRDAPI reports paged
   writes at every title alias of the page), and the stagger.
4. **Admission gate**: no pool heap is created while device demand (VRAM in
   use plus device allocations already spilled; real allocations, never free
   tiles) plus the heap would pass `VISPOT_TEX_VRAM_GATE_PCT` (90) % of the
   budget. Refused binds are deferred (counted; the next pass evicts
   unreachable textures). The NVIDIA Linux driver does not page overflow out
   gracefully, so spill is never the fallback.
5. **Compile admission** (pso_stream.c): a backend compile starts only while
   host available memory stays above `VISPOT_COMPILE_RESERVE_PCT` (20) % of
   RAM, unless none runs. In g2, compiles on ncpu/2 workers took the game's
   anonymous RSS 5.3 -> 7.3 GB in 30 s.
6. d0f25ac fixes a lock-order inversion introduced by the gate (g1 deadlock).

Tests: `d3d12_partial_residency` (bind on map, exact upload, release on unmap,
supersede, zero content), `d3d12_residency_gate`.

### Results

| Run | Code | NVRM OOM | VRAM peak | Spill at end | Reserved resident | RSS peak | End |
|---|---|---|---|---|---|---|---|
| m1 | before (telemetry only) | 12 | 5,848 | ~3.6 GB (rc5) | 5,461 (rc5) | 9.2 GB | ~290 s, `vkAllocateMemory` fault |
| p1 | per-unit | 0 | 5,851 | 1.66 GB | 3,207 | 10.9 GB | ~380 s, title GPU watchdog |
| p3 | per-unit, supersede off | 10 | 5,849 | 1.36 GB | 2,681 | 10.2 GB | ~357 s, `vkAllocateMemory` fault |
| p4 | + supersede | 0 | 4,780 | 0 | 891 | 9.6 GB | ~384 s, title GPU watchdog |
| g2 | + gate, zero content | 0 | 4,728 | 0 | 632 | 10.6 GB | ~735 s, title GPU watchdog |
| n1 | + compile admission, `VISPOT_MESH_DRAW=0` | 0 | 4,752 | 0 | 875 | 11.3 GB | ~388 s, Xid 109 + watchdog |

VRAM no longer overflows and NVRM out-of-memory is gone. The gate never had
to defer a bind (0 deferrals in every run).

### What stops the runs now

- **The title's 30 s stall watchdog** (`game+0x23cf683`, called from
  `game+0x2215c35`) fires once the world renders: presents stop. In p2 and n1
  the kernel logged Xid 109 (CTX SWITCH TIMEOUT), a GPU hang; n1 had mesh
  draws off, so it is not only the mesh-draw path. Other runs stop without an
  Xid. The stall monitor (xmem `stall:` lines, d3d12_xs heartbeat at every
  present) logs every thread's stack after 8 s and 20 s without a present, to
  show what the main thread waits on.
- **Host RAM**: in the world the game holds ~6.2 GB of title physical pages
  (RssShmem) plus 3.3-4.7 GB anonymous; MemAvailable drops to ~1.4 GB on this
  15.6 GB machine. Title-memory reclaim (opt-in) and physical-page RT
  aliasing are the next levers.

### After the memory fixes: what stopped the runs (stall monitor), and results

The `stall:` thread stacks showed, in order:
1. **FidelityFX compiles at world entry** (s1-s3): the title creates FFX compute
   PSOs synchronously; module `8b7992b25efa21d7` (41.5 KB native, 2,644,157
   SPIR-V words) takes the NVIDIA compiler 41.3 s cold (`examples/pipeline_time`
   on the dumped module; 60 s in-game). Fixed by the persistent vkexec
   VkPipelineCache (`.cache/pipelines/vkexec.pcache`, 49 MiB) and by holding the
   title's 1 s watchdog tick (`game+0x2215b01`, `Sleep(0x3e8)`, 30 ticks) while
   one runtime call has held the title for over 1 s (title_hooks.c).
2. **Driver allocation stalls** (g5): the main thread spent 20+ s inside
   CreatePlacedResourceX -> vkd3d CreateCommittedResource while host RAM
   thrashed (MemAvailable 1.2-2.1 GB, swap in use). Placement and creation
   now hold the tick too.
3. **Xid 109 GPU hang** (g4, g6, also n1 with mesh draws off): the GPU stops
   once the story starts. Not memory; translator/GPU work, still open.

| Run | Code | NVRM OOM | VRAM peak | RSS peak | Crash | Picture |
|---|---|---|---|---|---|---|
| g3 | memory fixes | 0 | 5,044 | 10.9 GB | watchdog ~405 s | loading spinner |
| g4 | + pipeline cache, held compiles | 0 | 4,952 | 9.1 GB | none (1200 s) | black after Xid ~300 s |
| g5 | + 1 s tick only | 0 | 4,918 | 10.7 GB | watchdog ~400 s (allocation stall) | loading spinner |
| g6 | + placement holds, per-thread holds | 0 | 5,164 | 10.8 GB | none (1200 s), leaks 0.0 MiB/min | "Vice City, two years ago" story card from 360 s, frozen by Xid 109 |

Host imports pin ~3.2 GB (1,247 imports at the 2 MiB granule) of the 3.45 GB
GPU-visible system heap: the next host-RAM lever (Low-memory fork fixed its
16 GB crash by a 64 KiB import grid; mesh vertex streams run ~2.4 MB past
their start, so bounds must still cover the whole mapped run).
