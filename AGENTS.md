# AGENTS.md — VIspot

> **Architectural Foundation v1.0 (Frozen)**: Engineering principles, subsystem boundaries, hard rules, licensing constraints, and quality requirements are frozen ([analysis/architecture.md](file:///home/jitheswar/Projects/VIspot/analysis/architecture.md)), extended with offline shader precompilation and GPU pipeline cache warming. Provisional and blocked technical choices remain adaptable to empirical evidence at their roadmap gates.

## Project Goal & Architecture

**VIspot** is a native Linux compatibility and translation runtime for an Xbox Series X|S (GDK) title (**Grand Theft Auto VI**, `game_scarlett_master.exe`, built with April 2026 GXDK Update 5 / `clang.19.1.7_rsg-llvm`), legally owned and dumped by the user.

Because Xbox Series X|S uses an AMD Zen 2 x86-64 CPU, **no CPU translation or recompilation is needed**. VIspot uses a **modular hybrid native-speed architecture**:

1. **Execution Host (`wine-11.20` + `/dev/ntsync` + `gamescope`/`winewayland.so`)** *(Provisional)*:
   - Reuses `wine-11.20 (Staging)` (`LGPL-2.1+`) for PE32+ loading, `.reloc`, `.tls`, `GS`-segment TEB/PEB, `.pdata` SEH / `__CxxFrameHandler4`, `MSVCP140` / `VCRUNTIME140*` / `api-ms-win-crt-*` UCRT, `api-ms-win-core-*`, `MFPlat`/`MFReadWrite`, and `FAudio` (`XAudio2_9.dll`).
   - Uses kernel `/dev/ntsync` and defaults to `gamescope` (`BSD-2-Clause`) with `DISPLAY` unset (`--display-mode=gamescope|wayland` fallback to `winewayland.so`) so Xwayland is never used and game/driver faults cannot destabilize Hyprland.
   - Prefix state lives in `.cache/wineprefix`; custom Xbox PE DLLs live in `target/win64-dlls/` via `WINEDLLPATH` so the game folder is never modified or copied.
2. **D3D12.X -> Vulkan 1.3 (`d3d12_xs.dll` over `vkd3d-proton`)** *(Provisional)*:
   - Wraps a commit-pinned `vkd3d-proton` (`LGPL-2.1+`) behind an interchangeable `D3D12Backend` contract, keeping upstream diffs strictly minimal (SPIR-V injection + required Xbox extensions).
   - Reuses `vkd3d-proton`'s descriptor heaps, root signatures, barriers, timeline semaphores, `VK_KHR_acceleration_structure`, `dxil-spirv` (`MIT`, for `XboxBvhBuilder.dll`'s 52 SM 6.5 DXIL shaders), and `VkPipelineCache`.
   - **Hardware-Adaptive Resource Policy**: Ranks Vulkan 1.3 physical devices dynamically (`DISCRETE_GPU` > `INTEGRATED_GPU`, overridable via `VISPOT_GPU`) and adapts memory usage dynamically from `VK_EXT_memory_budget` without hardcoded GPU IDs or fixed GiB/thread limits.
3. **Clean-Room RDNA2 Shader Translation (`vispot-rdna2`: `RDNA2 -> SPIR-V`)** *(Provisional)*:
   - Main game and FidelityFX shaders ship as native Scarlett RDNA2 (`gfx1030`) binaries (`ACCC`/`FSPX` v1 with ISA at `sec[2]+0x24`, stripped `DXIL`+`NOBC`+`PRIV`, and `RPF9`-packed `shaders.rpf`), not portable DXIL/DXBC.
   - **Licensing Rule**: `shadPS4` is `GPL-2.0+` — **never copy `shadPS4` source code**. Implement `vispot-rdna2` cleanly (`MIT`/`Apache-2.0`) using `rspirv`, intact `DXBC` `PSV0`/`RTS0`/`ISG1`/`OSG1` reflection, and offline-only `LLVM AMDGPU` (`Apache-2.0 WITH LLVM-exception`) decoding tests (never link LLVM at runtime).
   - Validate emitted shaders with both `spirv-val --target-env vulkan1.3` **and** headless Vulkan compute/graphics reference tests, caching SPIR-V + `VkPipelineCache` in `.cache/shaders/` and `.cache/pipelines/`.
   - Behind the `ShaderTranslator` trait, `amd_fidelityfx_upscaler_xbox.dll` can translate via `vispot-rdna2` or route to native PC FidelityFX FSR 2/3.
4. **Offline Shader Precompilation & GPU Pipeline Cache Warming (`vispot precompile`)**:
   - **Pre-Launch Warming**: Discovers all accessible shaders (`shaders.rpf`, `amd_fidelityfx_upscaler_xbox.dll`, `XboxBvhBuilder.dll`, embedded `DXBC` blobs) read-only from `VISPOT_GAME_DIR`, translates/optimizes/validates them in parallel (`available_parallelism()`-scaled), and precompiles discoverable compute and static graphics pipelines through the native Vulkan driver into `.cache/pipelines/` (`VkPipelineCache`) and `vkd3d-proton`'s cache (`VKD3D_SHADER_CACHE_PATH=.cache/pipelines/`).
   - **Resumable, Invalidation-Safe & Self-Contained**: Uses atomic write-then-rename + checkpoint manifest for resume/incremental runs, reports progress, cache stats, and per-shader failures, and invalidates automatically on game content, GPU/driver (`vendorID`, `deviceID`, `driverVersion`, `pipelineCacheUUID`), translator ABI, or pipeline-config changes.
   - **Runtime Miss Capture & Zero Home Spillover**: Runtime-only PSO permutations discovered during gameplay are compiled once via `vkd3d-proton` and persisted to `.cache/pipelines/` for subsequent launches. Launcher sets `VKD3D_SHADER_CACHE_PATH`, `__GL_SHADER_DISK_CACHE_PATH`, `MESA_SHADER_CACHE_DIR`, and `XDG_CACHE_HOME` inside `.cache/` so zero driver caches leak outside the repo.
5. **Xbox Memory, Tiling, Runtime & Generic DirectStorage (`xmem`, `xg_xs`, `XCRDAPI`, `xgameruntime`)**:
   - `xmem.dll` *(Provisional)*: `PhysicalMemoryBackend` implemented via `VirtualAlloc2` + `MapViewOfFile3` (`MEM_REPLACE_PLACEHOLDER`) (clean-room; do not copy `LGPL-3.0` `WinDurango` code), with a Linux `memfd_create`/`mmap` Unixlib fallback if needed.
   - `xg_xs.dll` *(Provisional)*: Integrates `Mesa src/amd/addrlib` (`MIT`, commit-pinned) only if non-linear `gfx10` tiling modes are invoked at boot; otherwise clean-room linear/pitch math.
   - `XCRDAPI.dll` (`DStorageGetFactory`): **Generic GDK DirectStorage shim** decoupled from `vispot-rpf` (reusable for future GDK games), scaling worker threads dynamically from `available_parallelism()` and reading `VISPOT_GAME_DIR` read-only.
   - `vispot-rpf`: Standalone in-memory `RPF9` reader/analysis crate for `shaders.rpf` inspection without bulk extraction.
   - `xgameruntime.dll` (loaded via `LoadLibraryW`): GDK lifecycle/save/UI stubs backed by `.cache/saves/`.
6. **Audio, Input & Guaranteed Offline Operation**:
   - `AcpHal.dll`, `chad.dll`, `xapu.dll` -> PipeWire / `FAudio` (`XAudio2_9.dll`); `GameInput.dll` (`Ordinal#1`) -> Wine `XInput`/RawInput or Linux `evdev`.
   - Stub `libHttpClient.GDK.dll`, `XCurl.dll`, `WINHTTP.dll`, `WS2_32.dll`, and PSM/Xbox Live/Store calls to fail closed offline with zero outbound sockets. **Never contact Microsoft or game servers.**
7. **Target Quality & Performance (`1080p @ 60 FPS Desired / 30 FPS Minimum In-Game, Full Shaders`)**:
   - Configurable output (default `1920x1080`) targeting **`>= 60.0 FPS` desired (`<= 16.7 ms` median)** and **`>= 30.0 FPS` minimum (`<= 33.3 ms` median)** in active in-world gameplay (not menus/cutscenes), with full world streaming, all encountered shaders translated and semantically validated, pre-warmed shader/pipeline caches (plus persisted runtime PSO misses) eliminating repeat compile stutter and loading delays, and zero `VK_EXT_memory_budget` thrashing/OOM.

---

## Locating the Game Directory (Never Hardcode)

Code and tools **must** resolve the game directory dynamically in this order:
1. `VISPOT_GAME_DIR` environment variable.
2. `.vispot.local` at the repository root (single line: `VISPOT_GAME_DIR=/path/to/game`).

`.vispot.local` is gitignored and local to this machine. **Never** hardcode `/home/jitheswar/Game`, GPU PCI IDs, fixed VRAM/thread constants, or user paths in source, tests, scripts, or committed files. Use `vispot::resolve_game_dir()` in Rust.

---

## HARD RULES

### HARD RULES: GAME FILES
- NEVER modify, move, rename, delete, chmod or write anything inside the game folder.
- NEVER copy the game folder, the exe, DLLs or .rpf/.xvd files into the repo or anywhere else.
- NEVER extract or unpack .rpf archives or gameos.xvd in bulk. Read headers or small samples only, in memory or to small temp files that you delete afterwards.
- Never commit or print large binary content. Never put game data in git.

### HARD RULES: NO SYSTEM BLOAT
- Everything you create goes inside ~/VIspot. No files elsewhere in my home or system. *(Repo root on this machine is `/home/jitheswar/Projects/VIspot`.)*
- Put caches and build output in ~/VIspot/target or ~/VIspot/.cache and gitignore them.
- Analysis output must be small text files (import lists, notes, summaries), not dumps of binaries or disassembly of the whole exe.

---

## Repo Layout & Build / Test Commands

```text
.
├── AGENTS.md                  # Agent guide (symlinked as CLAUDE.md)
├── CLAUDE.md -> AGENTS.md
├── Cargo.toml                 # Cargo workspace root
├── .gitignore                 # Ignores .vispot.local, target/, .cache/, binaries/archives
├── .vispot.local              # Local-only VISPOT_GAME_DIR (gitignored)
├── analysis/
│   ├── imports.txt            # All 68 imported DLLs & 587 imported functions
│   ├── import-summary.md      # Grouped DLL analysis & PE32+ metadata
│   ├── shader-format.md       # Shader container & RDNA2/DXIL findings
│   └── architecture.md        # Frozen v1.0 foundation, decision states, contracts, approval gate
└── crates/
    └── vispot/                # Config resolution, PE verification, CLI entrypoint
```

### Build & Test Commands

```bash
cargo check
cargo test
cargo run -p vispot
```

---

## Findings

- [analysis/imports.txt](file:///home/jitheswar/Projects/VIspot/analysis/imports.txt): Complete list of all 68 imported DLLs and 587 functions from `game_scarlett_master.exe` (0 delay-load imports).
- [analysis/import-summary.md](file:///home/jitheswar/Projects/VIspot/analysis/import-summary.md): `MicrosoftGame.Config` / `appxmanifest.xml` metadata, PE32+ verification, DLL breakdown into MSVC/UCRT (13 DLLs, 299 imports), Third-Party middleware (4 exe-imported DLLs / 72 imports, 6 shipped in dump), and Xbox/Win32 system DLLs to implement (51 exe-imported DLLs, 216 imports; plus dynamically loaded `xgameruntime.dll`, `dbghelp.dll`, `rpcrt4.dll`, `kernel32.dll`).
- [analysis/shader-format.md](file:///home/jitheswar/Projects/VIspot/analysis/shader-format.md): Small-sample shader inspection proving main shaders ship as native Scarlett RDNA2 binaries (`ACCC`/`FSPX`, stripped `DXIL`+`NOBC`+`PRIV`, and `RPF9` in `shaders.rpf`) rather than portable DXIL, while `XboxBvhBuilder.dll` ships SM 6.5 `DXIL`.
- [analysis/architecture.md](file:///home/jitheswar/Projects/VIspot/analysis/architecture.md): Frozen v1.0 foundation, adversarial review, `Verified`/`Provisional`/`Blocked` decision matrix, licensing boundaries, subsystem contracts, crash isolation, and acceptance criteria.

---

## Dynamic Dependency-Aware Roadmap (Exit-Criteria Gated, No Deadlines)

Advance only when the prerequisite exit gate passes. Adapt or reorder steps if empirical evidence invalidates a provisional choice.

1. **`RPF9` (`9FPR`) Reverse Engineering & In-Memory Reader (`vispot-rpf`)** *(Resolves Blocked `shaders.rpf`)*
   - *Gate*: Unit-tested in-memory TOC parser + decompressor verified on `shaders.rpf` headers/sample blobs (no bulk extraction); confirms exact in-archive shader container format.
2. **Clean-Room RDNA2 (`gfx1030`) -> SPIR-V Shader Lifter & Offline Precompiler (`vispot-rdna2` / `vispot precompile`)** *(Validates Provisional Shader Architecture)*
   - *Gate*: Parallel, incremental, resumable offline precompiler translates `amd_fidelityfx_upscaler_xbox.dll`'s 29 `FSPX`/`ACCC` shaders + sample `shaders.rpf` shaders (and `XboxBvhBuilder.dll` DXIL via `dxil-spirv`) with zero GPL code, passes `spirv-val --target-env vulkan1.3` and headless Vulkan compute reference tests, prewarms `.cache/shaders/` + `.cache/pipelines/` (`VkPipelineCache`), invalidates cleanly on key mismatch, and reports progress/stats/failures.
3. **Crash-Isolated Launcher (`vispot-launcher`: `wine-11.20` + `gamescope`/`winewayland.so` + `/dev/ntsync`)** *(Validates Provisional Host & Isolation)*
   - *Gate*: Launches a minimal `win64` test PE DLL via `WINEDLLPATH` inside `gamescope` (`DISPLAY` unset, `RLIMIT_CORE=0`, `.cache/wineprefix`, clean `SIGTERM`/`SIGKILL` containment) and benchmarks `gamescope` vs direct `winewayland.so` stability on Hyprland.
4. **Offline Network & Runtime Stubs (`libHttpClient.GDK`, `XCurl`, `WINHTTP`, `WS2_32`, `xgameruntime`, `psm`)**
   - *Gate*: All network/Xbox Live/Store calls fail closed offline with zero outbound sockets; `xgameruntime` saves map to `.cache/saves/`.
5. **`xmem.dll` & `xg_xs.dll` Memory/Tiling Shims** *(Validates Provisional `xmem`/`xg_xs`)*
   - *Gate*: `PhysicalMemoryBackend` (`VirtualAlloc2` + `MapViewOfFile3`) scatter/aliasing verified under `wine-11.20` (with `memfd` Unixlib fallback if needed); `xg_xs.dll` covers exact `XG` modes requested at boot (`addrlib` integrated only if non-linear modes are required).
6. **Boot-to-First-GPU-Call Trace & `d3d12_xs` COM Surface Audit** *(Resolves Blocked `d3d12_xs` COM Delta)*
   - *Gate*: `game_scarlett_master.exe` executes read-only under `vispot-launcher` up to `D3D12XboxCreateDevice` / `DStorageGetFactory`, producing a complete ordered log of missing APIs, `GetProcAddress` probes, and `d3d12_xs` COM vtable calls.
7. **`vkd3d-proton` Minimal-Hook PoC & `d3d12_xs.dll` Core** *(Validates Provisional `vkd3d-proton` Contract; depends on #2, #5, #6)*
   - *Gate*: Commit-pinned `vkd3d-proton` proves minimal SPIR-V + `RTS0` injection renders cleanly on the dynamically ranked discrete GPU while respecting `VK_EXT_memory_budget`; `VKD3D_SHADER_CACHE_PATH`, `__GL_SHADER_DISK_CACHE_PATH`, and `MESA_SHADER_CACHE_DIR` stay inside `.cache/`; `CreatePipelineStateX` + `VkPipelineCache` warm hits and runtime PSO miss persistence operational.
8. **Generic `XCRDAPI.dll` (`DStorageGetFactory`) Async Streaming** *(depends on #7)*
   - *Gate*: Generic GDK DirectStorage worker pool (sized from `available_parallelism()`) + transfer queue streams `.rpf` byte ranges without blocking render threads.
9. **Full RDNA2 Shader Coverage, Precompile Corpus, `XboxBvhBuilder` & FidelityFX** *(depends on #2, #7)*
   - *Gate*: `vispot precompile` warms all accessible game shaders & discoverable compute/graphics pipelines before launch; zero silently skipped shaders across in-world rendering; runtime PSO misses persist for subsequent launches; `XboxBvhBuilder.dll` validated via `dxil-spirv` + `VK_KHR_acceleration_structure`; FidelityFX upscaling verified at target resolution.
10. **Audio & Video (`AcpHal`, `chad`, `xapu`, `XAudio2_9`, `Bink2Scarlett`, `MFPlat`)** *(depends on #6)*
    - *Gate*: PipeWire audio output + Bink/MF video playback verified without A/V desync or thread starvation.
11. **Input (`GameInput.dll`) & Hardware-Adaptive Acceptance Profiling** *(depends on #8, #9, #10)*
    - *Gate*: Active in-world gameplay verified at `1920x1080` with `MangoHud` CSV telemetry confirming **`>= 30.0 FPS` minimum (`<= 33.3 ms`)** and profiling toward **`60.0 FPS` desired (`<= 16.7 ms`)**, pre-warmed + persisted shader/pipeline caches eliminating repeat compile stutter and loading delays on subsequent launches, zero driver caches outside `.cache/`, zero silently skipped shaders, and stable VRAM within `VK_EXT_memory_budget`.

---

## Conventions

- **Preferred Language**: **Rust (`edition = "2024"`)** is the preferred language for VIspot crates and tooling. Use **C, C++, Zig, or assembly** wherever clearly superior for ABI trampolines, PE DLL exports, or external C/C++ boundaries (`vkd3d-proton`, `Mesa addrlib`).
- **ABI**: Every Xbox/Windows-facing exported/shimmed function **must** use `pub unsafe extern "win64" fn ...`.
- **Module Organization**: **One module per shimmed DLL** (e.g., `d3d12_xs`, `xmem`, `xg_xs`, `xcrdapi`, `xgameruntime`, `game_input`, `acphal`, `chad`, `xapu`, `ws2_32`, `winhttp`, etc.).
- **Unimplemented API Logging**: Log **every** unimplemented API call **by exact DLL and function name** (rate-limited after first occurrence per symbol) before returning a safe error or stub value.
- **GDKX First**: When you do not know how an Xbox API, D3D12.X feature, file/texture format, audio/DSP interface or hardware behaviour works, look it up in the owner's Xbox GDKX (gitignored `target/gdkx/`: `docs/` Markdown docs, `include/`, `samples/`, `tools/`, `pc/`; `listing.txt` indexes it) **before** guessing, reverse engineering or trial runs. Write our own code and notes; never commit SDK files, headers, samples or tool binaries.
- **Reverse Engineering Uses REA**: Do all static RE of game binaries with the REA CLI (Ghidra backend) via `scripts/rea.sh` (supported Node; REA/Ghidra state in `.cache/rea`; ephemeral read-only imports). REA's Ghidra backend stages a transient copy of the target: the owner allows this **only inside the repo** (`target/rea/tmp`, removed on exit) — never run bare `rea` or an REA MCP server without `TMPDIR` set to that dot-free path, or it stages copies in `/tmp`. Raw `llvm-objdump`/capstone scans are a fallback only; `llvm-mc -mcpu=gfx1030` remains the offline AMDGPU decode oracle. Never commit REA evidence bundles or decompiled game code.
- **Waiting for other runs**: never poll with `pgrep -f <pattern>` loops (they match their own command line and deadlock parallel agents). Use `scripts/wait-idle.sh` (takes the shared run lock) and detect the game with `ps -eo comm | grep '^game_scarlett_m'`. To hold the GPU across several commands, wrap them in `flock .cache/run/run.lock <cmd>`; `scripts/run.sh`, `shims/build.sh` and `scripts/wait-idle.sh` started underneath reuse the caller's lock (`scripts/run-lock.sh`) instead of waiting on it.
- **No Silent Hardcoded Paths or Hardware Limits**: All game file access goes through `VISPOT_GAME_DIR` / `.vispot.local` read-only; GPU, VRAM, thread counts, and resolution must be probed/configured dynamically.
