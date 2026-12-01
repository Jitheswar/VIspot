# `VISPOT_*` switch inventory

Static inventory at commit `be8fceb` (2026-12-01). No game run and no code change.
Line numbers are for that commit. "Read at" lists every line that reads the
value; "also" marks other references where there is no ordinary read.

## Scope and counts

143 variables. (The tree has 153 `VISPOT_*` tokens outside `analysis/` and
Markdown. The other 10 are C header guards and the
`VISPOT_CACHE_MARKER_MAGIC` macro in the vkd3d patch.)

- **112 are read by the runtime shims:** the 107 found by grepping
  `shims/*/*.c`, 4 in `shims/xg_xs/xg_xs.cpp` (`XG_DLL`, `XG_HARDWARE`,
  `XG_DIFF`, `XG_OFFICIAL`) and 1 in `shims/include/vispot_shim.h`
  (`SHIM_LOG`). The `*.c` grep misses the last 5.
- **1 is a phantom:** `FAULT_LOG`.
- **30 belong to the launcher, build scripts, RE scripts, tests and tools.**

Classes:

- **a**: user setting documented in `README.md`.
- **a\***: user or developer setting (path, tool or preference) that `README.md`
  does not list. It does not meet the strict definition of **a**, so it is
  counted separately.
- **b**: behaviour switch with a non-obvious default that affects correctness or performance.
- **c**: diagnostic only. Some change rendering when set; the rows say so.
- **d**: obsolete or dead.
- **internal**: script plumbing, not a switch.

| Group | a | a* | b | c | d | internal | Total |
|---|---|---|---|---|---|---|---|
| Runtime (including the phantom) | 2 | 7 | 36 | 38 | 30 | 0 | 113 |
| Launcher and scripts | 1 | 16 | 2 | 1 | 0 | 2 | 22 |
| Tests and tools | 0 | 3 | 0 | 5 | 0 | 0 | 8 |
| **All** | **3** | **26** | **38** | **44** | **30** | **2** | **143** |

## Traps

- **Presence-based switches.** For these, any value turns the switch on,
  including `0`: `CS_SAMPLER_HEAP`, `XDSP_SUBMIT_FAIL`, `TEX_NO_RT_UPLOAD`,
  `DRAW_TRACE`, `PSO_STREAM_TRACE`, `RAW_TABLE_TRACE`, `CS_PROBE`,
  `TEXTURE_MAP_TRACE`, `PSTORE_TRACE`, `GFX_NO_DEPTH`, `NATIVE_PROBE`,
  `NATIVE_BLEND_DEBUG`, `NATIVE_SAFE_STATE`, `NATIVE_STATE_DUMP`,
  `NATIVE_STATE_LOG`, `NATIVE_WM_ALL` and (in a Rust test) `TITLE_ALL`.
- **`GPU` is not implemented in the runtime.** `AGENTS.md` promises a
  `VISPOT_GPU` override, but only tests, examples and `tests/bench` read it.
- **Stale documentation.** `analysis/present.md:29` says the console default is
  `x`; `scripts/run.sh:58` defaults to `s`.

## Table

### Runtime: user settings, launch inputs and saves

| Variable (`VISPOT_` + …) | Read at | Default | What it does | Class | Recommendation |
|---|---|---|---|---|---|
| `GAME_DIR` | `crates/vispot/src/lib.rs:47`; `scripts/dis.sh:6`; `scripts/ghidra-project.sh:9`; `scripts/run.sh:10`; `shims/xcrdapi/xcrdapi.c:238`; `shims/xgameruntime/local.c:143` | resolved from `.vispot.local` | Game directory, opened read-only (XCRDAPI, xgameruntime, CLI, scripts). | a | keep |
| `OUTPUT_WIDTH` | `shims/d3d12_xs/present.c:470` | 1920 | PresentX window client width; non-numeric or 0 gives the default. | a* | keep; document in README |
| `OUTPUT_HEIGHT` | `shims/d3d12_xs/present.c:471` | 1080 | PresentX window client height. | a* | keep; document in README |
| `INPUT_SCRIPT` | `scripts/run.sh:150,152`; `shims/gameinput/gameinput.c:202,206` | unset (run.sh injects `auto.txt` on unattended windowed runs) | Timed gamepad presses `SECS:BUTTON[:MS]` and `every:…`. | a | keep (`none` is handled by run.sh) |
| `INPUT_MAP` | `shims/gameinput/keymap.c:152` | unset | Keyboard-to-gamepad remap string, applied after the map file. | a* | keep; README only links `analysis/input.md:96` |
| `INPUT_MAP_FILE` | `shims/gameinput/keymap.c:150` | unset | File holding a keymap. | a* | keep (`analysis/input.md:94`) |
| `INPUT_KBPAD` | `shims/gameinput/gameinput.c:426,451` | 1 | Expose the keyboard as a virtual gamepad. | a* | keep (`analysis/input.md:73`) |
| `INPUT_XINPUT` | `shims/gameinput/gameinput.c:428` | 1 | Expose Wine XInput controllers. | a* | keep (`analysis/input.md:74`) |
| `SAVE_DIR` | `shims/xgameruntime/local.c:158` | `<repo>/.cache/saves` | Save root; accepted only if it resolves under `.cache/saves`, otherwise saves are disabled. | a* | keep (test isolation) |

### Runtime: behaviour switches

| Variable (`VISPOT_` + …) | Read at | Default | What it does | Class | Recommendation |
|---|---|---|---|---|---|
| `BCPACK_DLL` | `scripts/run.sh:117`; `shims/xcrdapi/xcrdapi.c:574` | unset; run.sh sets it if `target/gdkx/xbtc/BCPack.dll` exists | Path of the owner's GDKX BCPack decoder. Without it, BCPack reads are zero-filled and return `E_NOTIMPL`. | b | keep |
| `BCPACK_ZERO_OK` | `shims/xcrdapi/xcrdapi.c:683` | 0 | `1` reports **success** for zero-filled BCPack data (asset data missing). | b | keep opt-in while the decoder is optional; `shims/xcrdapi/tests/pages.c` covers both values. Removing it is reasonable under "quality first" |
| `XG_DLL` | `scripts/run.sh:126`; `shims/xg_xs/xg_xs.cpp:644` | unset; run.sh sets it to a renamed copy of the GDKX `xg_xs.dll` if present | Use official XG texture layouts; unset or empty gives the clean-room AddrLib path. | b | keep |
| `XG_HARDWARE` | `scripts/run.sh:132`; `shims/xg_xs/xg_xs.cpp:32,665` | run.sh: 4 (Series S) / 5 (Series X). In the DLL: only 4 selects the Lockhart address config; official path defaults to 5 | XG hardware version. Must match the console profile. | b | keep |
| `SYNC_X` | `shims/d3d12_xs/d3d12_xs.c:574` | 0 | `1` makes SyncTop/BottomOfPipeX (slots 131/132) full global barriers; default is UAV barrier / no-op. | b | keep. Its only A/B (more black UI, `analysis/d3d12x-command-list.md:84-95`) predates the import-overlap root cause (`analysis/native-pso.md:333`), so it is confounded: re-test |
| `MEMWAIT_MS` | `shims/d3d12_xs/fence.c:271` | 100 | Maximum CPU wait for a WaitOnMemory32/64 condition before the submission is released. | b | keep |
| `IMPORT_GRANULE` | `shims/d3d12_xs/memory.c:207` | 2 MiB (0 = whole run; non-power-of-two = 2 MiB) | Alignment of title-memory host imports; larger spans pin more RAM. | b | fold into default (keep 2 MiB) |
| `IMPORT_STRICT` | `shims/d3d12_xs/memory.c:360` | 0 | `1` refuses GPU import of memory xmem never allocated (marked "experiment", commit aeb5fc2). | b | keep until the story-loading CPU corruption is explained (`analysis/story-loading.md:874`) |
| `CS_SAMPLER_HEAP` | `shims/d3d12_xs/vkexec.c:1877` | unset = off | Setting it at all (even `0`) enables the compute programs that use the sampler heap; by default they are skipped as placeholders. | b | keep; re-test, then make it the default (`analysis/rdna2-translator.md:935-948`). Test presence is a trap: parse the value |
| `XDSP_SUBMIT_FAIL` | `shims/chad/chad.c:41` | unset = accept (S_OK) | Setting it at all makes `XDspSubmitCommand` return `E_FAIL`. With the default, the title dies at the first cutscene (`analysis/story-loading.md:836`). | b | keep until XDsp is implemented, then remove |
| `TEX_RESIDENCY` | `shims/d3d12_xs/texture_upload.c:183` | 1 | Reserved (sparse) textures backed only while reachable; `0` = committed images. | b | keep (A/B) |
| `TEX_RESERVED_MIN_KIB` | `shims/d3d12_xs/texture_upload.c:189` | 256 | Smallest texture that gets a reserved image. | b | fold into default |
| `TEX_VRAM_GATE_PCT` | `shims/d3d12_xs/texture_upload.c:340`; `tests/win/d3d12_partial_residency.c:293` | 90 (0 = no gate) | No new tile pool past this share of the VRAM budget. | b | keep (a test forces 1) |
| `TEX_VRAM_HEADROOM_MIB` | `shims/d3d12_xs/texture_upload.c:837` | 512 | Free VRAM kept below budget before pressure eviction. | b | keep (a test forces it); should scale with the budget |
| `TEX_EVICT_AFTER` | `shims/d3d12_xs/texture_upload.c:835` | 120 (0 = only under pressure) | Submissions a texture stays unreachable before idle eviction. | b | fold into default |
| `TEX_PARTIAL` | `shims/d3d12_xs/texture_upload.c:454` | 1 | Back only mapped mips/slices; `0` backs whole textures. | b | keep (A/B) |
| `TEX_ZERO_UNBACKED` | `shims/d3d12_xs/texture_upload.c:520` | 1 | All-zero units get no tiles (they read as zero). | b | fold into default (a bug with it, green intro, is fixed by `rz_unbound_written`) |
| `TEX_SUPERSEDE` | `shims/d3d12_xs/texture_upload.c:710` | 1 | Unbind units whose pages a newer texture now occupies. | b | fold into default (without it: 10 NVRM OOM, run p3, `analysis/texture-residency.md:314-326`) |
| `TEX_RECHECK_EVERY` | `shims/d3d12_xs/texture_upload.c:769` | 256 (minimum 1) | Staggered re-check interval for pages with no change log. | b | keep (tests force 1) |
| `TEX_SCAN_ALL` | `shims/d3d12_xs/texture_upload.c:1374` | 1 | Digest-rescan CPU-written placed textures even without a write-watch hit (fixed black menus). | b | keep; `0` is known bad |
| `TEX_SCAN_PERIOD` | `shims/d3d12_xs/texture_upload.c:1390` | 8 (minimum 1) | Each texture is rescanned once every N submissions. | b | keep (tests force 1) |
| `PSTORE` | `shims/d3d12_xs/pipeline_cache.c:175` | 1 | Per-pipeline VkPipelineCache store in `.cache/pipelines/store`; `0` disables. | b | keep |
| `PSTORE_MIN_KIB` | `shims/d3d12_xs/pso_stream.c:466` | 256 | Minimum translated size for a non-mesh pipeline to use the store. | b | fold into default |
| `PSTORE_STALE_MS` | `shims/d3d12_xs/pipeline_cache.c:197` | 250 | A store hit slower than this is rewritten. | b | fold into default |
| `CORPUS` | `shims/d3d12_xs/pipeline_cache.c:307` | 1 | Record each deferred mesh PSO for `scripts/precompile.sh`; `0` disables. | b | keep |
| `VKEXEC_PCACHE` | `shims/d3d12_xs/vkexec.c:251` | 1 | Load and save the compute executor's `vkexec.pcache` under `VKD3D_SHADER_CACHE_PATH`; `0` disables. | b | keep (cold-compile measurements) |
| `SHADER_CACHE` | `shims/d3d12_xs/vkexec.c:336` | `.cache/shaders` (sibling of `VKD3D_SHADER_CACHE_PATH`) | Overrides the translator SPIR-V cache directory; no check that it stays in the repo. | b | remove, or restrict to the repo. No script sets it (`analysis/rdna2-translator.md:273`) |
| `MESH_ASYNC_BYTES` | `shims/d3d12_xs/pso_stream.c:969` | 1 (every mesh PSO deferred; 0 = off) | Translate and compile mesh PSOs on workers; draws are skipped until ready. | b | keep |
| `MESH_ASYNC_THREADS` | `shims/d3d12_xs/pso_stream.c:699` | logical CPUs / 2 | Number of compile workers. | b | keep |
| `MESH_GIANT_COMPILES` | `shims/d3d12_xs/pso_stream.c:739` | 2 (minimum 1) | Concurrent compiles of modules over 1 MiB. | b | keep (memory safety); should scale with host RAM |
| `COMPILE_RESERVE_PCT` | `shims/d3d12_xs/pso_stream.c:787` | 20 (0 = off) | Admit a heavy compile only while this share of RAM stays free. | b | keep |
| `SLEEP_HOLD` | `shims/d3d12_xs/title_hooks.c:232` | 1 | Hook the title's `Sleep` so a runtime call over 1 s does not advance its hang watchdog; `0` disables. | b | keep (`analysis/texture-residency.md:342-356`) |
| `SLEEP_HOLD_MAX_S` | `shims/d3d12_xs/title_hooks.c:212` | 300 | A held call older than this no longer holds the watchdog. | b | fold into default |
| `SKIP_INT3` | `shims/xmem/xmem.c:916` | 1 | Resume past the title's soft-assert `int3`; `0` lets it kill the process. | b | fold into default (`analysis/boot-trace.md:20`) |
| `EMULATE_AMD` | `shims/xmem/xmem.c:919` | 1 | Emulate CLZERO, MONITORX/MWAITX and SSE4a on CPUs that raise #UD; `0` disables. | b | fold into default; on AMD hosts the handler is not reached |
| `XMEM_HOOKS` | `shims/xmem/xmem.c:95` | 1 | Call the title's `__XMemAllocationHooks__`; `0` disables. | b | fold into default |

### Runtime: diagnostics (off unless set; defaults noted)

| Variable (`VISPOT_` + …) | Read at | Default | What it does | Class | Recommendation |
|---|---|---|---|---|---|
| `SHIM_LOG` | `shims/include/vispot_shim.h:24` | 1 | `0` silences informational shim logs; UNIMPL lines still print. | c | keep as diagnostic |
| `GPU_CRUMBS` | `shims/d3d12_xs/vkexec.c:2918` | 0 | GPU breadcrumbs around every translated draw/dispatch, plus loop diagnostics (changes emitted shaders). | c | keep as diagnostic |
| `GPU_CRUMBS_S` | `shims/d3d12_xs/vkexec.c:2808` | 3 | Seconds in flight before the crumb watcher reports. | c | keep as diagnostic |
| `GPU_CRUMBS_SLOW_MS` | `shims/d3d12_xs/vkexec.c:2949` | unset | With crumbs: log work in flight longer than N ms. | c | keep as diagnostic |
| `CS_PROBE` | `shims/d3d12_xs/vkexec.c:674,2410` | unset | Compute code ids (hex, up to 16) whose buffer descriptors and data are logged. | c | keep as diagnostic (`analysis/story-loading.md:906`) |
| `CS_SKIP` | `shims/d3d12_xs/vkexec.c:2541` | unset | Skip dispatches of listed compute ids (**changes rendering**). | c | keep as diagnostic |
| `CB_PEEK` | `shims/d3d12_xs/vkexec.c:2645` | unset | Log root-argument bytes of one compute code id. | c | keep as diagnostic |
| `CB_PEEK_OFF` | `shims/d3d12_xs/vkexec.c:2662` | 0x180 | Table offset used by CB_PEEK's compact form (hits after the 4th). | c | keep as diagnostic |
| `CB_PEEK_DW` | `shims/d3d12_xs/vkexec.c:2664` | 0 | Dword offset used by CB_PEEK's compact form. | c | keep as diagnostic |
| `RAW_TABLE_TRACE` | `shims/d3d12_xs/vkexec.c:1227,1275,1354,2153` | unset (`2` also write-protects a ring) | Log raw-table V# translation. `2` changes page protection. | c | keep as diagnostic |
| `DRAW_TRACE` | `shims/d3d12_xs/d3d12_xs.c:2067,2069,2097,2257`; `shims/d3d12_xs/vkexec.c:2208,2564` | unset | Log present-target draws, their tables and skips. | c | keep as diagnostic |
| `DRAW_FP` | `shims/d3d12_xs/d3d12_xs.c:1905` | unset | Present number; fingerprint every draw of 3 frames. | c | keep as diagnostic (also used after the black-UI work, `analysis/story-loading.md:288`) |
| `PSO_DUMP` | `shims/d3d12_xs/d3d12_xs.c:1266,1268`; `shims/d3d12_xs/native_gfx.c:399`; `shims/d3d12_xs/vkexec.c:1814` | unset | Hex ids; write native shader stages to `.cache/pso-dump/`. | c | keep as diagnostic |
| `PSO_STREAM_TRACE` | `shims/d3d12_xs/d3d12_xs.c:1253,1305,1313,1332` | unset | Log graphics PSO stream decode, cache and fallback. | c | keep as diagnostic (`shims/d3d12_xs/tests/slot86.sh` needs it) |
| `MESH` | `shims/d3d12_xs/pso_stream.c:1075` | 1 | `0` leaves mesh pipelines as placeholders (**changes rendering**). | c | keep as diagnostic |
| `MESH_SKIP` | `shims/d3d12_xs/d3d12_xs.c:2211` | unset | Skip DispatchMesh of listed PSO ids (**changes rendering**). | c | keep as diagnostic |
| `MESH_TRACE` | `shims/d3d12_xs/d3d12_xs.c:2215` | unset | Table dump of the first 4 DispatchMesh calls of listed ids. | c | keep as diagnostic |
| `RDNA2` | `shims/d3d12_xs/vkexec.c:436` | 1 | `0` disables the whole RDNA2 executor (**changes rendering**). | c | keep as diagnostic |
| `GFX_BACKEND` | `shims/d3d12_xs/pso_stream.c:1065,1116,1145` | unset (hybrid path) | `0` disables graphics translation; `1` disables the hybrid path, so mesh PSOs fail. | c | keep `0`; consider dropping the `1` path (`analysis/pso-stream.md:73` predates SPIR-V injection) |
| `XPSO_BACKEND` | `shims/d3d12_xs/d3d12_xs.c:1041` | 0 | `1` first tries the vkd3d DXIL backend for `CreateComputePipelineStateX`; the code comment says a later BVH shader crashes it. | c | keep until `XboxBvhBuilder` DXIL work (roadmap #9) |
| `CPUW_MASK` | `shims/d3d12_xs/fence.c:192` | 7 | Bit mask of CPU-emulated GPU memory writes; a cleared bit **drops** writes. | c | remove candidate: no note or later commit uses it (added ce03ce9). Not in the removal list because no conclusion is recorded |
| `IMPORT_VERIFY` | `shims/d3d12_xs/memory.c:141` | 0 | GPU-copy the first N imported placements and compare with CPU bytes. | c | keep as diagnostic (`analysis/story-loading.md:55`) |
| `STALE_PLACEMENTS` | `shims/d3d12_xs/memory.c:744` | 1 (fix on) | `0` only detects stale placements (restores a proven stray-write bug). | c | keep as the test's negative control (`analysis/story-loading.md:625-652`) |
| `TEXTURE_MAP_TRACE` | `shims/d3d12_xs/memory.c:1080` | unset | Log Map of placed textures. | c | keep as diagnostic |
| `PRESENT_PROBE` | `shims/d3d12_xs/present.c:222` | 0 | Readback of the presented image every 120th present; can trip the title watchdog (`analysis/story-loading.md:150-153`). | c | keep as diagnostic (`tests/win/d3d12_present.c` needs it) |
| `PLANE_DUMP` | `shims/d3d12_xs/present.c:673` | 0 (seconds) | Dump both present planes to `.cache/plane-dump/`. | c | keep as diagnostic |
| `STALL_DUMP_S` | `shims/xmem/xmem.c:644` | **8 (on)**; 0 = off | Dump all thread stacks when no present arrives for N s, and again at 20 s. | c | keep as diagnostic, default on |
| `ALLOC_TRACE` | `shims/xmem/alloc_trace.c:203` | 0 | Hook Nt allocate/free and attribute live memory to call stacks. | c | keep as diagnostic |
| `ALLOC_TRACE_SECS` | `shims/xmem/alloc_trace.c:206` | 30 | Report interval for ALLOC_TRACE. | c | keep as diagnostic |
| `XMEM_ALIAS_LOG` | `shims/xmem/physmem.c:115` | 0 | Log physical pages mapped at a second VA or freed while mapped. | c | keep as diagnostic (open next step, `analysis/rdna2-translator.md:947`) |
| `FAULT_PEEK` | `shims/xmem/xmem.c:594` | unset | Hex addresses or pointer chains printed by the fault reporter. | c | keep as diagnostic |
| `WATCH` | `shims/xmem/xmem.c:830` | unset | Up to 4 hardware breakpoints or watchpoints. | c | keep as diagnostic |
| `WATCH_BT` | `shims/xmem/xmem.c:834` | 8 | Backtraces logged per watch. | c | keep as diagnostic |
| `WATCH_PEEK` | `shims/xmem/xmem.c:712` | unset | Pointer chains logged at execution-watch hits. | c | keep as diagnostic |
| `XCRD_TRACE` | `shims/xcrdapi/xcrdapi.c:494` | 0 | Log every DirectStorage read and its result. | c | keep as diagnostic |
| `XG_DIFF` | `shims/xg_xs/xg_xs.cpp:669` | 0 | With official XG: log clean-room layout differences. | c | keep as diagnostic (`analysis/xg-official.md:33`) |
| `XG_OFFICIAL` | `shims/xg_xs/xg_xs.cpp:671` | both forwarded | `suggest` or `computer` forwards only that API; any other value forwards neither. | c | keep as diagnostic |
| `INPUT_TRACE` | `shims/gameinput/gameinput.c:422` | 0 | Log input readings. | c | keep as diagnostic |

### Runtime: obsolete or concluded

| Variable (`VISPOT_` + …) | Read at | Default | What it does | Class | Recommendation |
|---|---|---|---|---|---|
| `AMD_FAST` | `shims/xmem/amd_fast.c:33` | 0 | Fast paths for CLZERO loops and MWAITX waits. | d | **remove**. A/B found no frame-time or CPU change (`analysis/benchmarks.md:7-37`, a4c5914) |
| `TEX_RECLAIM` | `shims/d3d12_xs/texture_upload.c:1827,1835` | 0 | Discard title RAM behind uploaded or zero textures; restore on fault. | d | **remove**. About 70 MiB for about 4 ms per present; did not help (`analysis/texture-residency.md:190-236`, 1cb8b08) |
| `TEX_RECLAIM_QUIET` | `shims/d3d12_xs/texture_upload.c:1838` | 240 | Unchanged submissions before reclaim. | d | **remove** with TEX_RECLAIM |
| `TEX_RECLAIM_MIB` | `shims/d3d12_xs/texture_upload.c:2551` | 16 | Readback budget per batch. | d | **remove** with TEX_RECLAIM |
| `TEX_RECLAIM_MIN_KIB` | `shims/d3d12_xs/texture_upload.c:2550,2732` | 256 | Smallest reclaimable texture. | d | **remove** with TEX_RECLAIM |
| `TEX_RECLAIM_TRACE` | `shims/d3d12_xs/texture_upload.c:1837` | 0 | Log every reclaim step. | d | **remove** with TEX_RECLAIM |
| `PIPELINE_CACHE` | `shims/d3d12_xs/pipeline_cache.c:43` | 0 | vkd3d application-cache mode with a blob store; **turns PSTORE off**. | d | **remove**. Loses the driver disk cache (`analysis/story-loading.md:111-126`); superseded by PSTORE (`analysis/pipeline-warming.md:50`, 75f9223) |
| `PIPELINE_CACHE_MIN_MS` | `shims/d3d12_xs/pipeline_cache.c:51` | 250 | Slow-compile threshold in that mode. | d | **remove** with PIPELINE_CACHE |
| `RING_PROBE` | `shims/d3d12_xs/ring_probe.c:118` | 0 | Sample the title's constant ring (hardcoded title RVAs). | d | **remove**. Measured and option rejected (`analysis/rhi-map.md:193-262`) |
| `RING_PROBE_PERIOD_S` | `shims/d3d12_xs/ring_probe.c:52` | 5 | Probe window period. | d | **remove** with RING_PROBE |
| `ALLOC_PROBE` | `shims/d3d12_xs/alloc_probe.c:101` | 0 | Patch 3 title call sites in memory to record GPU allocations. | d | **remove**. Result: not the placement target (`analysis/rhi-map.md:173-191`, c612971). That note says it "stays opt-in for classifying static buffers", so confirm nobody still wants it |
| `MESH_DRAW` | `shims/d3d12_xs/d3d12_xs.c:2197` | 1 | `0` skips every mesh draw. | d | **remove** (keep MESH_SKIP). Its hang was fixed (`analysis/story-loading.md:200-250`, 5ba136c). Caveat: later run pc-s5 still hit Xid 109 at the first DispatchMesh (`analysis/pipeline-warming.md:96`) |
| `IMPORT_WHOLE_ALLOCATION` | `shims/d3d12_xs/memory.c:424` | 1 | `0` restores overlapping imports, the black-UI bug. | d | **remove; fold fix into default** (`analysis/native-pso.md:333-402`: 17/17 good boots) |
| `IMPORT_PHYS_CHUNKS` | `shims/d3d12_xs/memory.c:281` | 1 | `0` goes back to VA-run imports instead of one import per physical chunk. | d | **remove; fold into default** (`analysis/story-loading.md:39-58`) |
| `TEX_MAP_TILED` | `shims/d3d12_xs/memory.c:1059` | 1 | `0` rejects Map of tiled placed textures (title writes through NULL). | d | **remove; fold into default** (`analysis/story-loading.md:128-141`) |
| `TEX_SCAN_EVERY` | `shims/d3d12_xs/texture_upload.c:1403` | 0 | Rescan every texture up to N bytes each submission. | d | **remove**. Hypothesis ruled out (`analysis/native-pso.md:300`) |
| `TEX_NO_RT_UPLOAD` | `shims/d3d12_xs/texture_upload.c:2853` | unset | Skip CPU snapshot uploads into GPU render targets. | d | **remove the switch, keep the log**. Not the black-UI cause (`analysis/native-pso.md:302-304`; root cause :333). The same lines record a separate real bug (2x2 RGBA32F targets overwritten) that is still worth a note or fix |
| `UI_PROBE` | `shims/d3d12_xs/d3d12_xs.c:1605` | unset | Readback bisection of the interface target. | d | **remove**. Found the root cause (`analysis/native-pso.md:333-402`) |
| `GFX_NO_DEPTH` | `shims/d3d12_xs/pso_stream.c:1107` | unset | Disable depth/stencil in translated PSOs. | d | **remove**. Ruled out (`analysis/native-pso.md:254`) |
| `NATIVE_STATE_LOG` | `shims/d3d12_xs/native_gfx.c:378` | unset | Log decoded slot-57 output state. | d | **remove**. Ruled out (`analysis/native-pso.md:256`) |
| `NATIVE_STATE_DUMP` | `shims/d3d12_xs/native_gfx.c:109` | unset | Dump distinct register blocks for reverse engineering. | d | **remove**. Layout decoded from 1,024 blocks (`analysis/native-pso.md:110-133`) |
| `NATIVE_SAFE_STATE` | `shims/d3d12_xs/native_gfx.c:362` | unset | Force no cull and depth off for slot-57 PSOs. | d | **remove**. A/B for that decode (`analysis/native-pso.md:128`); the decode is the default (d803b4c) |
| `NATIVE_PROBE` | `shims/d3d12_xs/d3d12_xs.c:1366,1378`; `shims/d3d12_xs/native_gfx.c:292` | unset | Dump slot-57/67 descriptors and metadata blocks. | d | **remove**. Both layouts are decoded and translated (`analysis/native-pso.md:11,26-86`) |
| `NATIVE_WM_ALL` | `shims/d3d12_xs/native_gfx.c:374` | unset | Force all colour write masks. | d | **remove**. Black-UI A/B (89414a0); root cause elsewhere (`analysis/native-pso.md:333`) |
| `NATIVE_BLEND_DEBUG` | `shims/d3d12_xs/d3d12_xs.c:2045`; `shims/d3d12_xs/native_gfx.c:340,376` | unset | Paint covered pixels magenta (geometry test). | d | **remove**. First-pixel bring-up aid (05e8ca2); pixels work (`analysis/native-pso.md:153`). This one is my judgement: no note names it |
| `NATIVE_BLEND_DEBUG_ID` | `shims/d3d12_xs/d3d12_xs.c:2046`; `shims/d3d12_xs/native_gfx.c:341` | unset | The same for one VS digest prefix. | d | **remove** with NATIVE_BLEND_DEBUG |
| `PROBE_VA` | `shims/d3d12_xs/present.c:298,329` | unset | ASCII occupancy map of a title-memory image; also replaces the probed composite source. | d | **remove**. Black-UI era glyph-atlas probe (9beb3d1); root cause `analysis/native-pso.md:333`. No note names it |
| `PRESENT_PLANES` | `shims/d3d12_xs/present.c:968` | unset (both planes) | `1` presents plane 0 only. | d | **remove**. A/B for the composite, now covered by `tests/win/d3d12_present.c` (`analysis/present.md:31`) |
| `PSTORE_TRACE` | `shims/d3d12_xs/pso_stream.c:542` | unset | Log pipeline-store key parts. | d | **remove**. Key instability found and fixed (`analysis/pipeline-warming.md:39-48`) |
| `FAULT_LOG` | also `shims/xmem/xmem.c:537` | never read (limit hardcoded to 8) | Phantom: it exists only in a comment. | d | **remove from the comment** |

### Launcher and script variables

| Variable (`VISPOT_` + …) | Read at | Default | What it does | Class | Recommendation |
|---|---|---|---|---|---|
| `CONSOLE` | `scripts/run.sh:58,71` | `s` | Console profile: `s` Series S 1080p, `x` Series X 4K (writes registry ConsoleMode; sets XG_HARDWARE). | a | keep. `analysis/present.md:29` still says the default is `x` |
| `RUN_LOCK_WAIT` | `scripts/run.sh:30`; `shims/build.sh:13` | 1200 | Seconds `run.sh` and `shims/build.sh` wait for the run lock. | a* | keep |
| `DLL_DIR` | `scripts/precompile.sh:12`; `scripts/run.sh:77` | `target/win64-dlls` | Shim DLL directory (bisect builds). | a* | keep |
| `VKD3D_REPO` | `scripts/run.sh:100` | 1 | Prefer the pinned `target/vkd3d-build` over system vkd3d-proton. | b | keep |
| `VKD3D_DIR` | `scripts/run.sh:103` | pinned build, else `/usr/share/vkd3d-proton/x64` | Backend directory. | a* | keep |
| `DXVK_DIR` | `scripts/run.sh:104` | `/usr/share/dxvk/x64` | DXVK `dxgi.dll` directory. | a* | keep |
| `WSI_WARM` | `scripts/run.sh:163` | 1 | Warm NVIDIA Wayland WSI with `vkcube` once per boot. | b | keep |
| `HYPR_WS` | `scripts/hypr-place.sh:13`; `scripts/run.sh:167,168` | 5 | Hyprland workspace for game windows. `scripts/nav-run.sh:15` hardcodes 5, so screenshots ignore it. | a* | keep; fix nav-run.sh |
| `HYPR_FLOAT` | `scripts/hypr-place.sh:31` | 0 | Float the game window. | a* | keep |
| `KEEP_WINESERVER` | `scripts/run.sh:37` | 0 | `1` keeps a leftover wineserver (unsafe after headless runs). | c | keep as diagnostic |
| `MINGW_CC` | `crates/vispot-rdna2-capi/build-win.sh:16`; `shims/build.sh:7`; `shims/d3d12_xs/tests/run.sh:12`; `shims/d3d12_xs/tests/slot86.sh:7`; `tests/win/build.sh:6`; `tests/win/spirv/run.sh:14` | `x86_64-w64-mingw32-gcc` | C cross compiler for shim and test builds. | a* | keep |
| `MINGW_CXX` | `shims/xg_xs/build.sh:7` | `x86_64-w64-mingw32-g++` | C++ cross compiler for `xg_xs`. | a* | keep |
| `HOST_CC` | `shims/build.sh:38` | `gcc` | Host compiler for the Unixlib. | a* | keep (goes only if vispot_unix is removed with reclaim) |
| `VULKAN_INCLUDE` | `shims/build.sh:59` | `/usr/include` | Vulkan header directory. | a* | keep |
| `XG_OUT` | `shims/xg_xs/build.sh:8` | `target/win64-dlls` | Output directory for the `xg_xs` build. | a* | keep |
| `RUSTUP` | `crates/vispot-rdna2-capi/build-win.sh:9` | `rustup` on PATH | rustup used for the capi cross build. | a* | keep |
| `REA_NODE_BIN` | `scripts/rea.sh:12` | mise Node 26.13.1 `bin` | Node for `scripts/rea.sh`. | a* | keep |
| `GHIDRA_DIR` | `scripts/ghidra-project.sh:10` | `~/.local/share/ghidra/ghidra_12.2_PUBLIC` | Ghidra install. | a* | keep |
| `JAVA_HOME` | `scripts/ghidra-project.sh:11` | mise Java 27 | JDK for Ghidra. | a* | keep |
| `GHIDRA_TIMEOUT_S` | `scripts/ghidra-project.sh:23` | 21600 | Ghidra analysis timeout. | a* | keep |
| `RUN_ID` | `scripts/run.sh:178`; also `scripts/run.sh:145,178`; `scripts/hypr-place.sh:25` | generated `vispot-$$-$RANDOM` | Internal tag that `hypr-place.sh` uses to find this run's windows. Not a user switch. | internal | keep |
| `OEM_KEY` | `scripts/run.sh:64` | set inline for `awk` | Internal: passes the registry key name to awk. Not a user switch. | internal | keep |

### Tests, examples and offline tools (Rust / host C)

| Variable (`VISPOT_` + …) | Read at | Default | What it does | Class | Recommendation |
|---|---|---|---|---|---|
| `GPU` | `crates/vispot-rdna2/examples/dispatch_time.rs:78`; `crates/vispot-rdna2/examples/pipeline_stats.rs:123`; `crates/vispot-rdna2/examples/pipeline_time.rs:34`; `crates/vispot-rdna2/tests/gpu.rs:231`; `crates/vispot-rdna2/tests/gpu_graphics.rs:253`; `crates/vispot-rdna2/tests/gpu_mesh.rs:270`; `crates/vispot-rdna2/tests/gpu_ops.rs:1032`; `crates/vispot-rdna2/tests/gpu_sampler_heap.rs:73`; `crates/vispot-rdna2/tests/gpu_table_window.rs:60`; `tests/bench/ring_read.c:100` | discrete first | Vulkan device override in Rust GPU tests and examples (name substring) and in `tests/bench` (index). **No runtime shim reads it**, although `AGENTS.md:18` says the runtime is overridable with it. | a* | keep; implement it in the runtime or correct AGENTS.md |
| `CACHE_DIR` | `crates/vispot-rdna2/src/cache.rs:52` | nearest repo `.cache` | `vispot_rdna2::cache::default_dir` root for offline tools. | a* | keep |
| `WINE_DLLDIR` | `crates/vispot/src/main.rs:30` | derived from `wine` on PATH | Wine PE DLL directory for the `vispot` CLI import report. | a* | keep |
| `RDNA2_SHADERS` | `crates/vispot-rdna2/tests/gpu.rs:893` | all | Shader indices run by `tests/gpu.rs`. | c | keep as diagnostic |
| `OPS_CASE` | `crates/vispot-rdna2/tests/gpu_ops.rs:1344` | all | One case in `tests/gpu_ops.rs`. | c | keep as diagnostic |
| `TITLE_ALL` | `crates/vispot-rdna2/tests/title_corpus.rs:122,422` | every third container | Run the whole title corpus. | c | keep as diagnostic |
| `DUMP` | `crates/vispot-rdna2/tests/gpu_graphics.rs:1103` | unset | Print one pixel-shader case in `tests/gpu_graphics.rs`. | c | keep as diagnostic |
| `E2E_SHADERS` | `shims/d3d12_xs/tests/run.sh:28` | `2 6` | Shader indices for `shims/d3d12_xs/tests/run.sh`. | c | keep as diagnostic |

## Switches that scripts and tests set

Removing or renaming any of these means editing the line listed.

| Set at | Variables | Affected by the removal list? |
|---|---|---|
| `scripts/run.sh:118` | `BCPACK_DLL` (only when unset and the DLL exists) | no |
| `scripts/run.sh:129` | `XG_DLL` (only when unset; set but empty forces clean-room) | no |
| `scripts/run.sh:133` | `XG_HARDWARE` | no |
| `scripts/run.sh:145` | `RUN_ID` | no |
| `scripts/run.sh:150-153` | `INPUT_SCRIPT` (injects `auto.txt`; `none` unsets it) | no |
| `scripts/run.sh:63` | `OEM_KEY` (for `awk` only) | no |
| `scripts/quality-run.sh:55` | `INPUT_SCRIPT` | no |
| `tests/win/run.sh:23` | `AMD_FAST=1` (test `xmem_amd_fast`) | **yes** |
| `tests/win/run.sh:27` | `TEX_SCAN_PERIOD=1` | no |
| `tests/win/run.sh:30` | `TEX_SCAN_PERIOD=1`, `TEX_VRAM_HEADROOM_MIB=1000000` | no |
| `tests/win/run.sh:33` | `TEX_SCAN_PERIOD=1`, `TEX_RECHECK_EVERY=1` | no |
| `tests/win/run.sh:39` | `TEX_RECHECK_EVERY=1`, `TEX_VRAM_GATE_PCT=1` | no |
| `tests/win/run.sh:42` | `TEX_RECLAIM=1`, `TEX_SCAN_PERIOD=1`, `TEX_RECLAIM_QUIET=4` | **yes** |
| `tests/win/run.sh:59` | `SAVE_DIR` | no |
| `tests/win/run.sh:62` | `INPUT_MAP` | no |
| `tests/win/d3d12_residency.c:112-113` | `TEX_SCAN_PERIOD`, `TEX_VRAM_HEADROOM_MIB` | no |
| `tests/win/d3d12_texture_upload.c:248` | `TEX_SCAN_PERIOD` | no |
| `tests/win/d3d12_present.c:152-154` | `OUTPUT_WIDTH`, `OUTPUT_HEIGHT`, `PRESENT_PROBE` (parses the probe log line) | no |
| `tests/win/d3d12_stale_placement.c:90` (run from `tests/win/run.sh:47`) | `STALE_PLACEMENTS=0` | no (kept) |
| `shims/xcrdapi/tests/pages.c:120-165` | `BCPACK_ZERO_OK`, clears `BCPACK_DLL` | no (kept) |
| `shims/xg_xs/tests/layout.cpp:310` | `XG_HARDWARE` | no |
| `shims/d3d12_xs/tests/slot86.sh:18` | `PSO_STREAM_TRACE=1` (checks for the cache-hit log line) | no (kept) |

`scripts/nav-run.sh` and `scripts/precompile.sh` set none (`precompile.sh`
passes `DLL_DIR` and `VKD3D_DIR` through). No removal candidate is set by
`scripts/run.sh` or `scripts/quality-run.sh`, and a text search of
`scripts/quality-report.py` for the probe and reclaim log lines found no match.

## Removal list (class d, 30)

1. **AMD fast path (1):** `AMD_FAST`. Also remove `shims/xmem/amd_fast.c`, its
   calls at `shims/xmem/xmem.c:480-507`, and `tests/win/run.sh:23`. Keep the
   plain `xmem_amd` test.
2. **Title-memory reclaim (5):** `TEX_RECLAIM`, `TEX_RECLAIM_QUIET`,
   `TEX_RECLAIM_MIB`, `TEX_RECLAIM_MIN_KIB`, `TEX_RECLAIM_TRACE`. The largest
   job:
   - Remove the reclaim code in `texture_upload.c`, the xmem reclaim guards,
     `tests/win/d3d12_reclaim.c`, `tests/win/run.sh:41-43` and the entry at
     `tests/win/build.sh:29,35`.
   - `shims/vispot_unix` has only reclaim-related callers (`texture_upload.c`
     and the discard path in `physmem.c`). It could go too, with
     `shims/build.sh:31-40` and `scripts/run.sh:84-94`; `HOST_CC` would then be
     unused. Check the callers again when doing it.
   - `title_hooks.c` also holds the `Sleep` watchdog hook. **Keep that hook.**
3. **Application pipeline cache (2):** `PIPELINE_CACHE`,
   `PIPELINE_CACHE_MIN_MS`. Keep the per-pipeline store and corpus in the same
   file.
4. **RHI probes (3):** `RING_PROBE`, `RING_PROBE_PERIOD_S`, `ALLOC_PROBE`
   (`ring_probe.c`, `alloc_probe.c`).
5. **Mesh-draw kill switch (1):** `MESH_DRAW`. Keep `MESH_SKIP`; note the pc-s5
   caveat in its row.
6. **Fold the fix into the default (3):** `IMPORT_WHOLE_ALLOCATION`,
   `IMPORT_PHYS_CHUNKS`, `TEX_MAP_TILED`. Delete only the `=0` branch. The
   VA-import fallback used when chunk placement fails must stay.
7. **Black-UI and bring-up aids (13):** `TEX_SCAN_EVERY`, `TEX_NO_RT_UPLOAD`
   (keep its log line), `UI_PROBE`, `GFX_NO_DEPTH`, `NATIVE_STATE_LOG`,
   `NATIVE_STATE_DUMP`, `NATIVE_SAFE_STATE`, `NATIVE_PROBE`, `NATIVE_WM_ALL`,
   `NATIVE_BLEND_DEBUG`, `NATIVE_BLEND_DEBUG_ID`, `PROBE_VA`, `PRESENT_PLANES`.
8. **Other (2):** `PSTORE_TRACE`, and the `FAULT_LOG` comment.

**Weaker evidence.** No analysis note names `NATIVE_BLEND_DEBUG`,
`NATIVE_BLEND_DEBUG_ID` or `PROBE_VA`. `NATIVE_WM_ALL` rests on its code comment
and introducing commit, plus the later black-UI root cause. These four are
judgement calls. `ALLOC_PROBE` and `MESH_DRAW` have the caveats in their rows.

**Not in the list.** `CPUW_MASK` looks unused, but no recorded conclusion covers
it.

**"Fold into default" among class b (11, separate from the 30):**
`IMPORT_GRANULE`, `TEX_RESERVED_MIN_KIB`, `TEX_EVICT_AFTER`,
`TEX_ZERO_UNBACKED`, `TEX_SUPERSEDE`, `PSTORE_MIN_KIB`, `PSTORE_STALE_MS`,
`SLEEP_HOLD_MAX_S`, `SKIP_INT3`, `EMULATE_AMD`, `XMEM_HOOKS`. These are
recommendations to drop the knob and keep today's behaviour. No experiment
concluded them, so check for A/B needs first. `SHADER_CACHE` is a separate
remove-or-restrict recommendation.
