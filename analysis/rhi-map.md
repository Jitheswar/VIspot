# Title RHI map: where CPU↔GPU shared data comes from, and how to sync it

Scope: a feasibility survey and map, with no hooks implemented. Addresses are preferred-image VAs in
`game_scarlett_master.exe`. Runtime numbers come from the Series S run `.cache/logs/q-g2.log`
(726 s: boot, story loading, world). The method:
- a whole-`.text` capstone sweep bounded by `.pdata`, which tracks device-global → vtable → `call [vt+off]`,
  import thunks, direct-call edges and `.rdata` code pointers (fallback scan);
- REA/Ghidra `decompile` and `procedure-references` for the key functions;
- cross-checks against [victory-reference.md §P](victory-reference.md).

Only facts are recorded here. No decompiled code is included.

Strategy context (owner): we are **not** replacing the RHI. Shared data has an irreducible copy-and-sync
cost. The plan is to make that cost cheap with exact coherency ([production-optimization.md](production-optimization.md)
item 2, [ps5-emulators-uma.md](ps5-emulators-uma.md)) and to hook only where the saving clearly exceeds
the hook's cost.

## 0. Recommended first steps

1. **A record-only hook on the GPU memory allocator `0x142474690`.** It logs the purpose (caller: buffer
   `0x14006dc20` or texture `0x14193de10`), size, alignment, both flag fields and the returned address into
   our allocation map. It runs at creation time only, a few thousand calls per loading burst, so the cost is
   negligible. It gives every title-owned buffer/texture allocation a class *before* the first write.
   Streamed textures do not pass here (§2), so pair it with the existing `CreatePlacedResourceX` and
   `XMemMapPhysicalPagesScatter` boundaries.
2. **Measure our constant-ring traffic.** This is the 0x8404 region at `[0x1475df140]`, carved in
   `0x141e86440`. Measure:
   - bytes written per frame (write-watch page count × 64 KiB upper bound);
   - how often the GPU reads it through the host import (today it is inside the 175 MiB import at
     `0x103800000`).
3. **Measure the descriptor rescan cost per submission.** This covers write-watch pages of shader-visible
   heaps and records re-synced per frame. victory measured about 4,300 placed SRVs, 2,100 CBVs and
   3,700 copies re-created every frame.

These three numbers decide whether any hook in §5 is worth it.

## 1. Device entry points and their title callers

The device pointer lives at `0x1475df048`, with copies at `0x1475deff8`–`0x1475df040` and `0x148759d00`,
all written in `0x142478440`. The static sweep found **89 device vtable calls in 52 functions**, almost all
in small dedicated functions. Of the 71 other `call [reg+0x428]` sites, the sampled ones are game-object
virtuals with two arguments and are not the device. Two arguments are too few for the device method, which
takes six.

| Device slot (offset) | Method | Title function(s) (size, bytes) |
|---|---|---|
| 133 (`+0x428`) | CreatePlacedResourceX1 | buffer `0x14006dc20` (574), texture `0x14193de10` (1481, 2 sites), lazy view-resource `0x1456f7fc0` (139), descriptor/ring region `0x141e86440` (1200) |
| 127 (`+0x3f8`) | CreateCommittedResource3 | `0x14193de10` committed path (`0x14193e1b4`; device copy `0x1475df040`) |
| 27 (`+0xd8`) | CreateCommittedResource | `0x142481aa0` (348) |
| 70 (`+0x230`) | CreatePlacedRawShaderResourceViewX | `0x144ecc800` (48), `0x144d9dce0`, `0x144d9f200`, `0x144e31bb0`, `0x144e32500`, `0x144eecb40` (360–463) |
| 17–22 (`+0x88`–`+0xb0`) | CBV/SRV/UAV/RTV/DSV/Sampler | `0x14006dc20` (CBV), `0x140164ee0` (SRV, 48), `0x1416475f0` (UAV, 53), `0x140cc2960` (RTV), `0x1414a6940` (DSV) |
| 24 (`+0xc0`) | CopyDescriptorsSimple | `0x144ecc830` (flush), `0x144fd2b50`, `0x144fd2bf0`, `0x144fd2c60`, `0x14555eb70` |
| 61 (`+0x1e8`) | CreateSamplerX | `0x1412b9800` (48) |
| 14/15 (`+0x70/+0x78`) | descriptor heap / GetDesc etc. | `0x141c744f0`, `0x141cf3280`, `0x141f75f60`, `0x145cabb00` |
| 74 (`+0x250`) | RegisterPagePoolX | `0x141e6c110` (pool setup) |
| 86 / 55 / 62 / 67 / 57 (`+0x2b0/+0x1b8/+0x1f0/+0x218/+0x1c8`) | PSO creators | `0x142479760`, `0x142479f40`, `0x14247fd30`, `0x142480050`, `0x1424774c0` |
| 16 (`+0x80`) | CreateRootSignature | `0x140fa09f0` |
| 25 / 108 | GetResourceAllocationInfo(2) | `0x140343e80`, `0x141a0dc40`, `0x140abfae0` |

Imports:

| Import | Call sites → function |
|---|---|
| `XMemVirtualAlloc` | 23 sites in `0x141e1cf60`, `0x141e86440`, `0x141e6c110`, `0x14193de10`, `0x142478440`, `0x145eb1fa0`, `0x142216390`, `0x141d6e620`, `0x145ba6c10` |
| `XMemAllocatePhysicalPages` / `MapPhysicalPages` | `0x141e6c110`, `0x141e86440`, `0x1422163d0`, `0x145eb2780`, `0x142216940`, `0x142473090`, `0x142474660` |
| `XMemMapPhysicalPagesScatter` | `0x140f2c470` (streaming page remapper), `0x140b18dc0` |
| `XMemAlloc` | `0x141d6bdf0`, `0x145b52510`, `0x142474500`. All use attributes `0xf0814000` or `0x80`, which is memory type 7 (PHYSICAL_CACHEABLE, CPU), so none are graphics. |
| `DStorageGetFactory` | `0x141d8e4d0`. Enqueue sites `0x144ffd772` (paged) and `0x1428c9a0b` (contiguous), from [directstorage.md](directstorage.md). |

**Boundary verdict:** the creation layer is **out-of-line and hookable**. About 95 % of resource-creation
call sites sit in functions under 1.5 KB with a single purpose; only device init `0x142478440` (4.7 KB) is
large. All three creators are reached through a thin wrapper or a virtual call:
- buffer `0x14006dc20`: its only caller is the jump stub `0x144ec54f0`;
- texture `0x14193de10`: callers `0x140325090`, `0x14034beb0`, `0x14131a270`;
- allocator `0x142474690`: 3 sites.

Labels come from structure, not strings. The master build has no grc/rage strings, and the only RTTI is
`std` (38 type names).

## 2. Who creates CPU↔GPU shared data (Series S sizes, measured)

The title's graphics pools come from the XMemVirtualAlloc log. `prot` is the console class
([production-optimization.md](production-optimization.md) table).

| Pool (setup fn) | Size, prot, XMem flags | Holds | Who writes / reads |
|---|---|---|---|
| Physical dual view: CPU view `0x7ff000000000`, GPU view `0x7fb755e70000` (`0x141e1cf60` reserves; pages mapped by `0x140f2c470`) | 16 GiB VA each; prot 4 (CPU view) and 0x801 (GPU view); 64 KiB pages | **Streamed textures.** 37,434 of 38,045 CreatePlacedResourceX calls (98 %), about 9.2 Gtexel, placed at GPU-view VAs | DirectStorage decompresses into the pages (paged requests). The title translates CPU→GPU with the window `[0x149e1dac0]` base, `[0x149e1dac8]` size, `[0x149e1dad0]` GPU base, with 66/55 code references (e.g. `0x144ecc8f0`, `0x14006dc20`, `0x14193de10`). Remap: `0x140f2c470` runs 4 calls per run, each with 1 to 6,720 pages, from a 21-bit packed free list at `0x1471bfcd0`. |
| Heap 2, garlic (`0x141e1cf60`, allocator init `0x145b1a7d0`) | 1,277 MiB, 0x2404, GPU-optimal | Self-allocated textures and static buffers (allocator `0x142474690` kind 0/1). About 370 placed textures; 71 raw-VA buffer imports (184 MiB) | CPU writes once at creation (memcpy / XG swizzle `0x1416f7100`), then the GPU reads |
| Heap 0, onion (`0x141e1cf60`, `0x14221a4f0`) | 1,162 MiB, 0x22004 | Allocator kind 2/3: CPU-readable/dynamic buffers; 77 raw-VA imports (158 MiB) | CPU writes, GPU reads; the GPU may also write, for CPU readback |
| Heaps 4/5, onion (`0x141d14170`) | 194 + 258 MiB, 0x22004 | Allocator objects `0x147444b30` / `0x1474438b0` | Only `0x141e1cf60` references them statically; the users are virtual and not traced |
| 32-bit graphics region (`0x141e86440`, sized by `0x145c5ff00`) | 185 MiB reserve at `[0x1475df188]`/`[0x1475df190]`: A 0x1004 (10 MiB, descriptors), B 0x1404 (1 MiB), **0x8404 (27 MiB, constant ring, `[0x1475df140]` CPU = `[0x1475df138]` GPU, identical)**, 0x2404 (47 MiB, `[0x1475df148]`), 0x2004 (100 MiB, `[0x1475df150]`) | The main descriptor heap and **the constant ring**. One 182,452,224-byte buffer over ring + the two later regions (`[0x1475df108]`, copy `[0x1475df120]`) | The CPU writes constants and descriptor tables every draw; the GPU reads |
| Page pool (`0x141e6c110`, RegisterPagePoolX) | 3,977 MiB reserve, 0x2004 | Tiled-resource pages (tile pools 896 MiB at the end of the run) | GPU |
| `0x145eb1fa0` (← `0x142473e20`, renderer init) | 1,800 MiB reserve, 0x2404 | Renderer-init reservation. Contents not traced; candidate home of the 818 GPU-target textures (1,591 MiB VA, 273 MiB pages touched) | Unverified; measure with §0.1 |
| Fence page (`0x142478440`) | 64 KiB, 0x42404 | Fences / labels (Write64BitValueBottomOfPipeX, GetGpuAddressX) | GPU writes, CPU polls |
| `0x14193de10` direct XMemVirtualAlloc | 4.8 MiB commit, 0x2004 | Texture flag `0x40` with `[tex+0x45]&4` | — |

Other volumes at the end of the run:
- 34,353 textures live (8.3 GB title layout).
- CPU-sourced textures: 33,538, with 889 MiB of distinct physical pages actually touched. Of that, 4.5 GB is VA.
- Host imports: 2.9 GB.
- Placement rate: zero in most 120-present windows, up to 15,149 per window during loading bursts.
- Buffers created through `0x428` are *not* counted. The shim logs only Xbox-tiled layouts after the first 8 calls.

**Correction to production-optimization.md:** prot `0x8404` is **not** "shader code, CPU-only". In this
title it is the constant ring region, and it must stay GPU-visible.

## 3. Sync policy per class

These policies fold in [ps5-emulators-uma.md](ps5-emulators-uma.md). Our Wine has async-userfaultfd
write-watch, so `MEM_WRITE_WATCH` + `GetWriteWatch` tracks CPU writes without faults. NVIDIA shader reads
from imported host memory are 3-4× slower than from device memory.

| Class | Cheapest exact policy | Notes |
|---|---|---|
| Streamed textures (dual view) | **Leave the data path as is.** DirectStorage completion is the exact producer notification. Write-watch on the *CPU view* catches the rare other writers. | The GPU view is never CPU-written. Every protection or watch must cover the CPU-view alias of the same pages. Remaps go through `0x140f2c470` → `XMemMapPhysicalPagesScatter` (already an import boundary): drop stale backend images/imports there. |
| Self-allocated textures and static buffers (heap 2) | Write-watch dirty plus upload per ExecuteCommandLists, with a 64 KiB generation stamp | Written once at creation. Steady-state cost is near zero. |
| Constant ring (0x8404) | **Ring, not tracking:** device-local + host-visible (ReBAR) placement of the whole 27 MiB region, or a per-frame copy of the bump range | It is read through the host import today (3-4× slower). Moving it needs the CPU base `[0x1475df140]` and GPU base `[0x1475df138]` to stay consistent; victory P4.4 lists the copies and blockers. Measure first (§0.2). |
| Descriptor regions A/B | Keep the record scheme. Optionally use writer notifications instead of write-watch (victory layer 1: 11 replaced, 14 wrapped, 449 changes per frame, all notified) | Only worth doing if the §0.3 rescan cost is large. victory saw no frame-time gain. |
| Onion heaps 0/4/5 (CPU-written dynamic buffers) | Write-watch plus upload for small ones. Device-local + host-visible (ReBAR) for hot ranges found by the §0.1 map | Vertex/index data read from imports should be copied to the device. |
| GPU→CPU readback (triple-buffered rings; reader `0x145121690`) | Asynchronous download at fence completion, one batch per fence. The title reads a slot 3 frame ticks later without a fence wait. | Read-protect only ranges with a history of CPU reads, and download a 512 KiB window per fault. |
| Fence page | Host-coherent, as now | |
| Render targets / page pool | GPU-only; no CPU copy | No CPU access was found statically (victory P3 also found no Map and no texel re-read). |

## 4. Facts that make page protection / write-watch safe

- **The title never changes page protection.** It imports no `VirtualProtect`/`VirtualProtectEx`, and the
  string does not exist, so there is no `GetProcAddress` route. XMem has no protect API. Protections are set
  once by XMemVirtualAlloc (§2).
- **`VirtualQueryEx`** has one site, `0x1455e968e` in `0x1455e9570`, inside the unhandled-exception
  reporter cluster `0x1455e86a0`–`0x1455e9ce5`. It is crash-path only.
- **No vectored handler.** There is no `AddVectoredExceptionHandler` import; the title only calls
  `SetUnhandledExceptionFilter` (crash reporter, and the D3D-failure path `0x142474500` reached from the
  HRESULT check `0x144e9b660`). An xmem VEH therefore gets first chance on every fault.
- **Kernel-side writers into graphics memory** are the remaining risk. `ReadFile` has 4 sites:
  `0x140314272`, `0x140314315`, `0x140f4368a`/`0x140f43763` (DirectStorage file-open header reads,
  0x1000 bytes). A read into a protected page returns an error instead of faulting. Write-watch has no such
  issue. Verify at runtime that no ReadFile destination falls in a protected range.
- **Aliases.** Physical pages are mapped at two VAs (the CPU and GPU views of the 16 GiB pair), and xmem's
  alias table must be used for every protection or watch reset.
- **Fail-stop paths** that make mistakes loud: the title's out-of-memory `int3` at `0x1422106e0` (from
  `0x142219650`), and an `int3` after every failed create in `0x141e1cf60` and `0x1456f7fc0`. "The pools
  have no slack" (victory P3), so do not shrink the pools.
- **Hang watchdog flag, resolved.** The monitor thread loop is `0x142215a60` (thread entry, no direct
  callers).
  - It exits when bit 0 of **`0x1471b6340`** is set (tests at `0x142215ab8`, `0x142215c44`,
    `0x142215dba`). The stop routine `0x1422161b0` (caller `0x1421b5cc0`) sets it, so this is the **quit
    flag**.
  - **`0x1471b6330`** is a baseline-refresh flag. When it is set, the loop rewrites its last-seen timestamp
    `[0x1471b6338]` (`0x142215b5b`, `0x142215cff`), so no age accumulates. `0x142214a90` and
    `0x1422159d6` set it.
  - Poking `0x6330` keeps the thread alive but blind. Poking `0x6340` ends it.
  - Not verified: that this thread is the "GPU Loc Sig" watchdog, and what the timeout handler pointer at
    `[0x1471b6348]` does.

## 5. Hook candidates (positive expected value only)

| # | Function | Contract | Frequency | Value / 1:1 check |
|---|---|---|---|---|
| 1 | `0x142474690` GPU memory alloc (record-only) | in: class bits, heap-kind bits (0/1 → heap 2 garlic, 2/3 → heap 0 onion, via `0x144fc99c0`), size, align (bit 0 rounds to 128). out: CPU VA or 0 | Creation only: 3 sites, a few thousand per burst | Classifies every owned allocation by purpose. Check: forward to the original and log `(ret, size, flags, caller)`. Compare with xmem's page map. |
| 2 | `0x14193de10` texture create (record, later placement) | in: texture object (`+0xe` usage, `+0x10` alloc bits, bit 4 = owns memory; `+0x18` memory; `+0x38` desc; `+0x44` flags) and optional init struct (`+0` source, `+0x10` caller memory, `+0x18` size). out: bool, resource at `+0x20` | About 38k per run, all at load time | Gives texture identity, ownership and the *linear source pointer* before the XG swizzle `0x1416f7100`. Check: the original's `+0x428` arguments against ours. |
| 3 | `0x1416f7100` CPU swizzle into title memory | in: dest VA, linear source, layout, desc | Linear sources only (water/river reflections, "DownloadedTexture" `0x140979c40`, `0x1403441f0`) | Upload straight from the linear source and skip swizzle + detile + dirty scan. Moderate value; only worth it if these textures update every frame. Check: a byte compare of the title-layout output. |
| 4 | Constant-ring base (`0x141e86440` carve, no per-draw hook) | Set `[0x1475df140]`/`[0x1475df138]` to a ReBAR region once at init | Once | Removes import reads of the hottest stream. Gate on §0.2. Check: shader-visible addresses stay base+delta-consistent (victory P4.4 list). |
| 5 | Remap notification (already at the `XMemMapPhysicalPagesScatter` import, caller `0x140f2cc43`) | page list, VA array | 4 calls per run (batches) | No title hook needed; invalidate imports and images there. |

**Not hookable to staging:** CPU writes to buffers, the ring and textures are plain stores through VAs. The
title has no lock/map helper (victory found no Map), so there is no API call to redirect. Coherency must stay
page-based.

**Verdict:** a full RHI replacement is not needed, and an RHI-level removal of UMA is impractical, because
the writers are thousands of inlined stores. The creation layer, however, is cleanly hookable: about 5
functions in total, 1–2 worth doing now (#1, then #4 if measurements justify it).

## Probe result: allocator 0x142474690 (VISPOT_ALLOC_PROBE=1, run probe1, 2026-11-29)

Record-only hook on the three call sites (shims/d3d12_xs/alloc_probe.c),
committed build, 420 s boot into story loading. It installed cleanly, with no
faults and no allocation failures. Totals (calls / MiB):

| Caller | kind 0 | kind 1 | kind 2 | kind 3 |
|---|---|---|---|---|
| buffer `+0x6dce2` | 51 / 3 | 2048 / 182 | 21 / 0 | 10 / 2 |
| texture `+0x193df37` | 26 / 0 | 26 / 0 | 0 | 0 |
| texture `+0x193e243` | 0 | 153 / 312 | 0 | 0 |

The title's own GPU allocator handles only ~0.5 GB in this window: static
buffers (mostly kind 1, garlic) and ~180 self-allocated textures. As §2
predicts, the multi-GB working set is streamed textures placed over pool
pages, which never pass through this allocator. So informed placement must
target the streamed-texture path (CreatePlacedResourceX over the page pool,
and remaps at XMemMapPhysicalPagesScatter), not this allocator. The probe
stays opt-in for classifying static buffers.
