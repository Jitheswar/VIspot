# Boot Trace (Roadmap Step 6, in progress)

Reproduce with `mkdir -p .cache/logs && shims/build.sh && timeout 180 scripts/run.sh --timeout 150 > .cache/logs/boot.log 2>&1`.
Windowed runs open on Hyprland workspace 5 by default. Windows-side tests run with `tests/win/run.sh`.
(sandbox: game dir read-only bind mount, `--unshare-net`, prefix in `.cache/wineprefix`).

## Key findings

1. **Wine 11.20 already provides every `api-ms-*` / `ext-ms-*` set, MSVC/UCRT, MFPlat,
   XAudio2_9, WS2_32, WINHTTP, bcrypt.** `vispot imports --missing` shows only 7 DLLs
   (39 symbols) absent: `xmem`, `d3d12_xs`, `xg_xs`, `XCRDAPI`, `AcpHal`, `chad`, `xapu`.
   Plus dynamically loaded `xgameruntime.dll` and Wine's stub `GameInput.dll`
   (its `GameInputCreate` returns `E_NOTIMPL`), both now shimmed.
2. **Shim loading**: Wine only consults `WINEDLLPATH` for names already present in
   `system32`. `scripts/run.sh` therefore symlinks `target/win64-dlls/*.dll` into the
   private prefix's `system32` and forces `name=n` load order (needed to shadow Wine's
   builtin `gameinput`). Shims must NOT carry the Wine builtin marker.
3. **Soft asserts**: the profile build executes `int3` after failed HRESULT checks and
   then continues (`int3; jmp`). `xmem.dll` installs a vectored handler that logs each
   site once and resumes (`VISPOT_SKIP_INT3=0` disables).

## Ordered call log (current frontier)

| # | Call | Observed args / behaviour | Status |
|---|------|---------------------------|--------|
| 1 | `d3d12_xs!D3D12ConfigureVirtualMemoryX` @0x141e1cfe0 | `(cfg*)`; 32-byte struct, `+4` = page-count-derived value; title `int3`s on failure | returns `S_OK` |
| 2 | `xmem!XMemVirtualAlloc` | ABI is **5 args**: `(addr, size, allocType, attrs, protect)`. Two 24 GiB `MEM_RESERVE\|MEM_PHYSICAL(0x400000)\|0x20000000` reservations, then commits of 1.2 / 2.2 / 0.56 / 0.6 GiB + 20 MiB with `PAGE_GRAPHICS_*` protect bits (e.g. `0x22004` = RW \| GRAPHICS_READWRITE 0x2000 \| GRAPHICS_COHERENT 0x20000) | VirtualAlloc with sanitized flags (lazy commit) |
| 3 | `xgameruntime` loader @0x1455e2a70 | `LoadLibraryW("xgameruntime.dll")`, resolves `QueryApiImpl`, `InitializeApiImpl{,Ex,Ex2}`, `UninitializeApiImpl`, `XErrorReport`; calls `InitializeApiImplEx2(0x633600002712, 0x65f400001edd, 2, NULL)` | `S_OK` |
| 4 | X* APIs | each API thunk calls `QueryApiImpl(&provider, &iface, &p)` (dispatcher @0x1455de048, **161 call sites**) then a vtable slot; interfaces are IUnknown-based | tracer objects log `{iface}[slot]` |
| 5 | `GameInput!#1` (`GameInputCreate`) @0x145925869 | then `IGameInput` slot 9 | tracer |
| 6 | `XCRDAPI!DStorageGetFactory(riid, ppv)` @0x141d8e4f0 | factory, staging buffer, 12 `G:\*.rpf` archives opened | implemented (`analysis/xcrdapi.md`) |
| 7 | `xmem!XMemAllocatePhysicalPages(attrs, &count, pfns)` | 64 KiB pages; maps into title placeholders | implemented (placeholder backend) |
| 8 | `RegisterClassExA`/`CreateWindowExA` | requires a display: run windowed (`scripts/run.sh` without `--headless`) | Wine Wayland driver |
| 9 | `D3D12XboxCreateDevice` -> vkd3d-proton on the RTX 3050 | device, 1 direct + 4 compute queues (`+0x180`), direct/compute lists (`+0x248`), `SetFrameIntervalX` 33333 us, `ScheduleFrameEventX` | implemented |
| 10 | `CreatePlacedResourceX` (`+0x428`) | 182 MB buffer on imported title memory | implemented (buffers) |
| 11 | descriptor heaps | title writes heap memory itself (free list) | emulated: VIspot-owned heap memory + records + shadow heaps (`analysis/memory-and-descriptors.md`) |
| 12 | `+0x230` SRV-from-VA, `+0x3f8` CreateCommittedResource3 (2x 3840x2160 display RTs), implicit buffers over committed memory | | implemented |
| 13 | `XboxBvhBuilder` (`+0x1f0` compute PSOs, SM 6.5 DXIL) | dxil-spirv: "Unhandled instruction"; later shader crashes backend | **UNTRANSLATED placeholders** (work skipped, counted) |
| 14 | 99,776-page (6.2 GiB) physical map | per-page views were quadratic -> watchdog killed title | multi-page views, ~7 ms |
| 15 | `+0x250` register memory, `+0x2b0`/`+0x218`/`+0x1c8` PSO creation, CreateCommandSignature (Xbox arg type 105) | | accepted / placeholders |
| 16 | xg_xs texture layout (delegate WIP), DirectStorage queues, shader blobs streamed from `shaders.rpf` (zlib) | ~13 reads before the stop | working |
| 17 | default textures (`0x145204e60` -> `0x14034beb0` -> `0x14193de10`) returned NULL -> crash `game+0xcc2861` | title sizes pooled textures with device `+0x360` (slot 108, `GetResourceAllocationInfo1`, `ret = f(ret*, this, mask, n, descs, infos1)`); unimplemented -> garbage size/alignment -> pool alloc fail (REA decompile) | fixed: slots 25/108 from xg_xs (AddrLib) sizes; Xbox descs (layout `0x1xx`, flags `0x300000`) converted for vkd3d |
| 18 | `CLZERO` (`0F 01 FC`) at `0x144e8aa70` -> #UD on Intel | Zen-only instruction (cache-line zeroing) | emulated in xmem VEH (`VISPOT_EMULATE_AMD=0` disables); ~460 hits/boot at one site |
| 19 | queue slot 18 called as `hr = q->f(&u64)` | Xbox queue: slot 18 = `GetTimestampFrequency` (desktop 16); hypothesis: Xbox-only 16/17 | mapped; 16/17 logged stubs |
| 20 | command allocator slot 9 `(callback, ctx)` | Xbox allocator: title callback supplies command-buffer memory | allocators wrapped; callback recorded (backend owns command memory); unwrapped in CreateCommandList(X)/Reset |
| 21 | title exports `__XMemAllocationHooks__` `{alloc, free}`; dispatches by allocator id `(attrs>>16)&0xff` (D3D = 128) to per-thread handlers | GDK hook mechanism; Xbox D3D runtime allocates descriptor heaps/committed memory through it (soft asserts `0x141cf336c`, `0x14247af2d`) | xmem `XMemAlloc/XMemFree` route through hooks; d3d12_xs does not allocate via XMemAlloc yet |
| 22a | texture SRVs by VA (`+0x230`) point into title memory pools (the title stores texture data there, Xbox-tiled) | resolve to the implicit buffer over title memory; executor guarded (no VkImage over a buffer) | **open**: per-texture backend images + detile/upload via xg_xs `VispotXGDetileSubresource` |
| 22 | Xbox list vtable (`analysis/d3d12x-command-list.md`): 30..54 = desktop 26..50, 61 ExecuteIndirect, 71 Write32BitValueBottomOfPipeX, 131/132 cache ops, 139 ResetX | explicit slot map; root/IA VAs translated; tests call Xbox slots (`shims/include/vs_xbox_list.h`) | done |
| 23 | depth targets with UAV flag (Xbox-legal) -> desktop size `UINT64_MAX`; placed buffers at 4 KiB title offsets -> E_INVALIDARG (desktop needs 64 KiB) | UAV dropped on depth descs; buffers placed `delta` early, copies shifted | done |
| 24 | Device slot 80 `WaitFrameEventX`, queue slot 35 extended list submission, queue slot 32 `PresentX` | Token 1 and one successful DXGI present of the 3840×2160 RGBA8 display plane. Window screenshot shows a black client area. | **Next:** fence slot 12 CPU completion address at `0x144fb0aef` asserts inside vkd3d-proton. Watchdog still fires at `0x142215c35`. See [presentation trace](present.md). |
| 25 | Xbox fence slot 12 `UINT64 *GetCompletedValueAddress()`; title spins on it with MONITORX/MWAITX (Zen-only) | fences wrapped (`shims/d3d12_xs/fence.c`): watcher mirrors the completed value via SetEventOnCompletion; MONITORX/MWAITX emulated | done |
| 26 | queue slot 16 = `Signal(fence, value)` (title evidence) -> Xbox-only 11/12, desktop 11..18 at 13..20 | queue map corrected; tests use Xbox slots | done |
| 27 | list 72 `(va,0,0,1)` timestamp, 74 `(va,7,value,1)` 64-bit write, 71 32-bit marker into CPU memory | recorded per list, applied when the submission's internal fence completes | done |
| 28 | first PresentX (black: draws are placeholders); then NULL program pointer in pipeline-key hash `0x140b5a5d0` from `0x140032764` | The context reset `0x144e8a7b3` runs. The immediate draw's pass bind `0x1454793f0`, called from `0x14012494e` via `0x140b39840`, copies a NULL entry from the immediate effect's program table. 129 of 131 program builds failed with E_NOINTERFACE: stage bytes were not DXBC. The stage blob's 64 KiB physical page was also mapped 16:1 at neighbouring VAs. Xbox physical page numbers are 4 KiB frames. The title packs them as `n >> 4` and maps `index << 4` at `0x140f2c470`. xmem returned consecutive integers. | fixed: xmem exports frame numbers (page × 16). 502/502 program builds succeed, and the run reaches PresentX ≥11 (black: graphics PSOs untranslated). [Details](graphics-program-binding.md) |
| 29 | `acphal.dll!ApuCreateHeap(0x1c700000, 0x226e00, …)` unimplemented -> E_NOTIMPL, soft asserts `0x1443ad94e`, `0x1443a657e`, `0x1425a4ca0`, `0x142425df4` (audio thread), then `AV write 0xfc4` at `0x1457f9a81` <- `0x142426a2b` <- `0x1421b8f3e` <- `0x140063e78` | | done (APU heap/SHAPE contexts/IAcpHal, XApu, XDsp accepted; software mixer path): ACP heap (audio roadmap #10) |
| 30 | Xbox-only DXGI formats 118 D16_UNORM_S8_UINT / 119 / 120 (2560x1440 depth) -> size UINT64_MAX, allocation assert `0x140344196` | xg_xs: 16-bit depth + stencil plane; backend: R24G8_TYPELESS resource, D24S8 / R24X8 / X24G8 views | done |
| 31 | memset into NULL global grids (`0x145ebea10`): their allocator `0x144fd2940` reads a texture's GPU VA through ID3D12Resource slot 11; desktop returns 0 for textures | placed textures record their title VA; backend slot 11 wrapped to report it (Xbox GPU VA = title VA) | done |
| 32 | Stream initialization faults at `0x1413360a3` (or during cleanup at `0x141335dcb`). Another run faulted in the heap free list at `0x14538d68e`. | Desktop `ID3D12Resource::Map` returned `E_INVALIDARG` for a linear title placement backed by a separate desktop image. The title's scratch path computed a zero-byte allocation for internal format `0x0a` and copied 4 KiB into it. A write watch caught the fill at `0x14550e613` replacing the stream object's vtable pointer with two `1.0f` values. The resulting noncanonical indirect call was reported as a read at `0xffffffffffffffff`. | Placed linear textures with one mip and one slice now map to their CPU-visible title placement. The Xbox smoke test checks the mapped pointer and a write through it. `VISPOT_TEXTURE_MAP_TRACE=1` traces the direct path. |
| 33 | The title passes raw vertex-buffer VAs in committed CPU memory to Xbox list slot 48. | The first observed view had a 16-byte stride and a size of 1,179,648 bytes. vkd3d bound a null VA because the memory had no registered backend buffer. | The shim imports the containing run on demand and reuses one implicit buffer per heap. The vertex VA warning disappeared on capped title runs after this change. |
| 34 | `XApuGetResultCount` returned `E_NOTIMPL`; the title used it directly as a loop count. | The routine at `0x144eaa840` checks only for zero before iterating. The baseline reached at least 2,147,483,648 calls to `XApuDequeueResult`. | The software-only channel reports zero pending results. The streaming or heap crash still occurs with this fix. |
| 35 | Graphics PSO variant request at device slot 55 falls back to a complete slot 86 stream when the output is null. | `VISPOT_PSO_STREAM_TRACE=1` checks for 0x2b0-byte streams and logs the first four base and fallback tag sequences. Observed tags: `00 01 02 03 04 05 08 09 0a 15 11 0c 0e 0f 10`. | Slot 55 returns `E_NOTIMPL` and clears the out parameter. Slot 86 returns aligned placeholders with zeroed state. Command lists disable inline recording on creation and reset. [PSO ABI details](pso-stream.md) |

| 36 | Every frame clears the 3840x2160 present image, then draws into it only with slot-57 native graphics PSOs (`VISPOT_PRESENT_PROBE=1` readback, present-target tracing). | Slot-57 translation (05e8ca2, e8b8588, d803b4c) gives the first visible frame: the account picker. | implemented |
| 37 | XUser sign-in (xgameruntime XUser provider slots 13/19) and GameInput `IGameInput[9]` (device callbacks). | offline local user (c00e635); GameInput v0 with keyboard-to-pad and XInput (88f0c06); `VISPOT_INPUT_SCRIPT` timed presses for test runs (c7da857). | implemented |
| 38 | After pressing A, Bink2Scarlett workers write through NULL (`Bink2Scarlett.dll+0xc4b1`). The plane textures (`FUN_14442f760` -> lock `FUN_145121690` -> `Map`) are placed in the streaming pool's GPU view, whose pages are mapped only through queue `+0xf8` (slot 31): `(count, {u64 va, u32 n, ranges*}, pool)`, with 12-byte ranges `{op 1 map / 2 unmap, poolPage, count}`. The CPU view is mapped by `XMemMapPhysicalPagesScatter` in `FUN_140f2c470`. | GPU-view pages are aliased onto the pool's physical pages (30a4781); that span is not imported as backend host memory, because the NVIDIA driver faults with an integer divide by zero. | implemented |
| 39 | `insertq` (SSE4a, AMD only) at `0x1402E7FF1` and, hot, at `0x14455BAC7` -> #UD on Intel. | EXTRQ/INSERTQ are emulated in xmem (e456d09), with tests/win `xmem_sse4a`. | emulated |
| 40 | DirectStorage requests with destination pages (`0x200001` zlib, `0x20000a` BCPack) return `E_NOTIMPL`. | delegated | open |

| 41 | Intermittent fault at `0x145EB24BF`, a NULL `DAT_1475df128`, seen in 18 logs. Renderer init `FUN_142478440` returned false (soft assert `0x1419F4F58`) because `CreateWindowExA` failed with Wine `nodrv_CreateWindow`. Cause: the wineserver from a preceding `--headless` run, which had `WAYLAND_DISPLAY` unset, was still alive with its display-less desktop. | `scripts/run.sh` starts a fresh wineserver for every run (7545b67). Without the fix, a headless run followed by a windowed run reproduces the crash; with it, both test pairs were clean. | fixed |

**Rendering status (2026-11-27, c7da857):** With scripted A presses the title plays
the Bink intro, shows the first-run setup screens (UI text size, subtitles,
brightness, finish setup), and reaches a 3D scene at about 165 s. Remaining defects:
- 3D geometry is distorted.
- Most text glyphs are missing.
- Some draws are skipped (slot 57 about 24%, slot 86 about 40%, plus all slot-67 compute).
Reproduce with `VISPOT_INPUT_SCRIPT="55:A,62:A,70:A,80:A,95:A,110:A,125:A,140:A" target/nav-run.sh NAME 170 50 75 105 140 165`.
Topology `0x11` is [rectangle list](pso-stream.md#rectangle-list-topology).

### xgameruntime interfaces seen so far (provider / iface → slots used)

| provider | iface | slots |
|---|---|---|
| 073b7dcb-1fcf-4030-94be-e3c9eb623428 | same | 12, 29 (29 called very frequently: `(0, 0x18, ptr)`) |
| 37e56907-2f10-41e8-b72f-36edb185331a | bf2346b2-39af-4658-b5ea-44713c7e83b3 | 15 |
| 01acd177-91f9-4763-a38e-ccbb55ce32e0 | same | 33 (`(0, ctx, fnptr)`: callback registration) |
| 973a344e-24bf-4d0f-8457-56c534892b29 | 2549f142-6419-4a06-97b5-931aab7c2f34 | 3 |
| e349bd1a-fc20-4e40-b99c-4178cc6b409f | 1861cf2e-e18b-4834-a9f5-b4a4e6efb4cf | 4 |

API-family names for these GUIDs are not yet identified (no symbols in the exe);
they will be derived from the thunk call patterns.
