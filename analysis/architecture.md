# VIspot Architectural Foundation — Version 1.0 (Frozen)

> **Status**: **Foundation v1.0 (Frozen)**. Engineering principles, subsystem responsibilities, hard rules, licensing boundaries, and quality gates are locked. Provisional and blocked technical choices remain **explicitly adaptable** to empirical evidence collected at early roadmap gates.

---

## 1. Frozen Engineering Principles & Quality Requirements

1. **Correctness & Semantic Parity**: Every translated shader and API shim must be functionally verified (`spirv-val` + headless Vulkan compute/graphics reference parity + unit tests), never silently skipped or stubbed with fake placeholders.
2. **Hardware-Adaptive Resource Management**: No hardcoded GPU PCI IDs, fixed VRAM GiB ceilings, fixed thread-count clamps, or fixed user paths. Probe Vulkan physical devices, `VK_EXT_memory_budget` headroom, and CPU parallelism (`available_parallelism()`) dynamically at runtime, with optional environment overrides.
3. **Language Pragmatism**: **Rust (`edition = "2024"`) is preferred** for VIspot crates and tooling for safety and maintainability, but **C, C++, Zig, or assembly** may be used wherever clearly superior for ABI trampolines, PE DLL shims, `vkd3d-proton`, `Mesa addrlib`, or shader-compiler FFI.
4. **Minimal Dependencies & Upstream Diffs**: Prefer UNIX-composable libraries over monolithic frameworks. Keep external C/C++ integrations commit-pinned and isolated behind clean trait/ABI boundaries; never link LLVM at runtime.
5. **Verified Licensing Purity**: Never copy `GPL-2.0+` (`shadPS4`) or `LGPL-3.0` (`WinDurango`) source code into VIspot. All VIspot-authored code stays permissively licensed (`MIT` / `Apache-2.0`), cleanly separated from `LGPL-2.1+` external hosts/forks (`wine`, `vkd3d-proton`).
6. **Crash Containment & Guaranteed Offline Operation**: Game, Wine, or Vulkan driver faults must never destabilize Hyprland or Xwayland (`DISPLAY` unset, nested Wayland compositor isolation, process-group teardown, `RLIMIT_CORE=0`). Network/Xbox Live/Store APIs fail closed offline with zero outbound sockets.

---

## 2. Adversarial Review Summary (Flaws Resolved in v1.0)

| Prior Flaw / Risk | Resolution Locked into v1.0 |
| --- | --- |
| Coupled `XCRDAPI.dll` (DirectStorage) to `vispot-rpf` (`RPF9`) | Decoupled completely: `XCRDAPI.dll` is a generic GDK async byte-range reader; `vispot-rpf` is a standalone offline/corpus reader. |
| Hardcoded GPU IDs, `5.2 GiB` VRAM, `[2, 6]` thread clamps, `1080p` flags | Replaced with dynamic Vulkan device ranking, `VK_EXT_memory_budget` driver-reported headroom, `available_parallelism()` scaling, and configurable output/upscaling. |
| Assumed `vkd3d-proton` SPIR-V injection is trivial / low-debt | Isolated behind `D3D12Backend` and gated on an early minimal-diff PoC before building `d3d12_xs.dll` on top of it. |
| Equated `spirv-val` pass with shader correctness | Added mandatory headless Vulkan compute/graphics reference parity tests alongside `spirv-val`. |
| Unverified `xmem.dll` `MapViewOfFile3` aliasing & `gamescope` NVIDIA sync | Isolated behind `PhysicalMemoryBackend` (with `memfd`/`mmap` Unixlib fallback) and `--display-mode=gamescope\|wayland` toggle. |
| Mixed C++ `sirit` + Rust + LLVM sprawl | Preferred pure-Rust `rspirv` for SPIR-V emission; LLVM `AMDGPU` restricted strictly to offline/test validation. |
| Unrealistic `100%` cache hit / zero-stall / rigid P99 metrics | Replaced with realistic sustained gameplay targets: `1080p` with **`>= 60.0 FPS` desired (`<= 16.7 ms`) and `>= 30.0 FPS` minimum (`<= 33.3 ms`)** median in-world gameplay, warm cache eliminating repeat shader compile on revisited scenes, zero dropped shaders, and zero VRAM thrashing/OOM. |

---

## 3. Subsystem Boundaries, Ownership & Interchangeable Contracts

```text
+-------------------------------------------------------------------+
| Parent Wayland Compositor (e.g. Hyprland)                         |
|  +-- Isolated Display Boundary (gamescope | direct winewayland)   |
|       +-- PE/Win32 Execution Host (wine-11.20 + /dev/ntsync)      |
|            +-- game_scarlett_master.exe (RO access, GAME_DIR)     |
|            |    +-- WINEDLLPATH -> VIspot PE shims:               |
|            |         |-- xmem.dll        (PhysicalMemoryBackend)  |
|            |         |-- xg_xs.dll       (TilingBackend/addrlib)  |
|            |         |-- XCRDAPI.dll     (Generic DirectStorage)  |
|            |         |-- d3d12_xs.dll    (D3D12Backend)           |
|            |         |     +-- ShaderTranslator -> .cache/shaders |
|            |         |-- xgameruntime / libHttpClient / WS2_32    |
|            |         |     (Fail-closed offline & .cache/saves)   |
|            |         +-- AcpHal / chad / xapu / GameInput         |
+-------------------------------------------------------------------+
```

- **Filesystem Ownership**:
  - `VISPOT_GAME_DIR`: **Strictly read-only** (`O_RDONLY`), resolved via `vispot::resolve_game_dir()`. Zero writes, copies, or bulk archive unpacking.
  - `.cache/`: Owns all mutable runtime state (`wineprefix/`, `shaders/`, `pipelines/`, `saves/`, `logs/`), gitignored.
- **Frozen Subsystem Contracts**:
  - `ShaderTranslator`: `(blob: &[u8], reflection: &ShaderMetadata) -> Result<TranslatedSpirv, ShaderError>`. Allows `vispot-rdna2`, `dxil-spirv`, or native FSR replacements per shader/middleware without modifying `d3d12_xs` core.
  - `PhysicalMemoryBackend`: Abstracts `xmem.dll` virtual reservation, commit, and scatter-aliasing (`VirtualAlloc2`/`MapViewOfFile3` primary; `memfd_create`/`mmap` Unixlib fallback).
  - `D3D12Backend`: Abstracts `d3d12_xs.dll` over `vkd3d-proton` (with dynamic discrete-first GPU selection and `VK_EXT_memory_budget` residency management) or an alternate Vulkan backend if the `vkd3d-proton` PoC fails.
  - `XCRDAPI.dll` (`DStorageGetFactory`): Generic GDK async file-range reader decoupled from `RPF9` internals, reusable for future GDK titles.

---

## 4. Decision States (Verified vs. Adaptable Provisional / Blocked)

| Decision | State | Evidence / Current Basis | Empirical Gate / Adaptation Trigger |
| --- | --- | --- | --- |
| Dynamic `VISPOT_GAME_DIR` / `.vispot.local` & RO verification | **Verified** | Implemented & tested in `crates/vispot`; verified PE32+ x86-64 (`game_scarlett_master.exe`, `GXDK 10.0.26100.7901`). | Complete. |
| Static & dynamic DLL inventory (`68` IAT + UTF-16LE `LoadLibraryW`) | **Verified** | Parsed PE IAT (`587` imports) + `.rdata` (`xgameruntime.dll`, `dbghelp.dll`, `rpcrt4.dll`, `kernel32.dll`). | Runtime `GetProcAddress` audit in Step 6. |
| FidelityFX (`ACCC`/`FSPX` + `gfx1030` ISA) & `XboxBvhBuilder` (`SM 6.5 DXIL`) | **Verified** | `llvm-mc -mcpu=gfx1030` disassembles `sec[2]+0x24`; `PSV0`/`RTS0`/`ISG1`/`OSG1` intact; `BC\xc0\xde` confirmed in BVH DLL. | Complete; `shaders.rpf` still blocked on Step 1. |
| Licensing & reuse matrix (`wine` `LGPL-2.1+`, `gamescope` `BSD-2`, `vkd3d-proton` `LGPL-2.1+`, `dxil-spirv`/`addrlib` `MIT`, `rspirv` `MIT`/`Apache-2.0`) | **Verified** | Verified upstream licenses; zero `GPL-2.0+` (`shadPS4`) or `LGPL-3.0` (`WinDurango`) code copied. | Complete. |
| `wine-11.20` + `/dev/ntsync` + `WINEDLLPATH` host | **Provisional** | Verified installed (`winewayland.so`, `VirtualAlloc2`, `MapViewOfFile3`, `/dev/ntsync`). | Steps 3 & 6: adapt if Wine memory/ABI blocks boot. |
| `gamescope` nested crash wall (`--display-mode=gamescope\|wayland`) | **Provisional** | Installed with WSI layer; NVIDIA/Hyprland sync behavior untested. | Step 3: benchmark vs direct `winewayland.so`. |
| Clean-room `vispot-rdna2` (`RDNA2 -> SPIR-V` + `PSV0`/`RTS0`) | **Provisional** | `FSPX` + `gfx1030` validated; semantic fidelity unverified. | Step 2: `spirv-val` + headless Vulkan compute parity. |
| Minimal-patch `vkd3d-proton` SPIR-V injection | **Provisional** | `dxil-spirv` + `VK_KHR_acceleration_structure` present; `RTS0` binding hook unprototyped. | Step 7 PoC: switch/wrap if upstream coupling is brittle. |
| `xmem` (`VirtualAlloc2`/`MapViewOfFile3`) & `xg_xs` (`Mesa addrlib`) | **Provisional** | Wine exports verified; scatter-aliasing & invoked `XG` tiling modes unknown. | Steps 5–6: swap to `memfd` Unixlib or skip `addrlib` if linear-only. |
| `shaders.rpf` (`RPF9`) in-archive shader container format | **Blocked** | `9FPR` header + parser offsets (`0x140fc15d9`, `0x141fb1a19`) located; payload encrypted/compressed. | Step 1: decode `RPF9` TOC & sample blobs in memory. |
| `d3d12_xs.dll` Xbox COM vtable delta (`CreatePipelineStateX`, etc.) | **Blocked** | Only 3 static IAT exports seen; COM surface unknown until trace/RE. | Step 6 boot trace & call-site RE. |

---

## 5. Observed Host Baseline, Acceptance Criteria & Reproducibility

- **Observed Host Baseline** *(informational only, never hardcoded in code)*: `13th Gen Intel Core i5-13450HX` (16 threads), `GPU0` Intel UHD (`0x8086:0xa78b`, Mesa `26.2.5`), `GPU1` NVIDIA RTX 3050 6GB Laptop (`0x10de:0x25ec`, driver `615.78.8.0`, Vulkan `1.4.351`), Hyprland (`WAYLAND_DISPLAY=wayland-1`), kernel `7.2.15-4-omarchy` (`/dev/ntsync`).
- **Acceptance Criteria**:
  1. **Correctness**: `cargo test` green; all translated shaders pass `spirv-val --target-env vulkan1.3` and headless Vulkan compute/graphics reference tests; zero silently dropped shaders.
  2. **Stability & Isolation**: Hyprland/Xwayland remain unaffected on synthetic `SIGSEGV`/`SIGKILL` of the game; zero outbound network sockets.
  3. **Playable Performance**: `1920x1080` configurable output targeting **`>= 60.0 FPS` desired (`<= 16.7 ms` median) and `>= 30.0 FPS` minimum (`<= 33.3 ms` median)** in **active in-world gameplay** (with full world streaming and all encountered shaders compiled), warm shader cache eliminating repeat compilation on revisited areas, and zero VRAM budget thrashing/OOM under `VK_EXT_memory_budget` (verified via `MangoHud` CSV telemetry).
- **Reproducible Builds**: Pinned `Cargo.lock` and exact commit SHAs for any external C/C++ submodules; all artifacts isolated inside `target/` and `.cache/`.

---

## 6. Foundation Approval Gate (v1.0)

Development starts **only** with explicit user approval against this v1.0 baseline:
1. Hard rules, offline guarantees, and read-only game access enforced across code and docs.
2. Clean Git baseline containing only project-owned files (`.vispot.local`, `target/`, `.cache/`, and game files excluded).
3. Frozen subsystem contracts (`ShaderTranslator`, `PhysicalMemoryBackend`, `D3D12Backend`, generic `XCRDAPI`) preventing architectural lock-in.
4. Front-loaded empirical gates (`RPF9`, `vispot-rdna2`, `gamescope`/`wine-11.20` smoke test, `vkd3d-proton` SPIR-V PoC) resolving blocked/provisional choices before full-scale integration.
