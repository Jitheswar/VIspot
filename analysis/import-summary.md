# VIspot Binary & Import Analysis Summary

## 1. Package & Executable Metadata

From `MicrosoftGame.Config` and `appxmanifest.xml`:

| Field | Value |
| --- | --- |
| Title | Grand Theft Auto VI (`Rockstar Games`) |
| Identity | `RockstarGamesInc.28872443D20A7` (`v1.0.2.1`) |
| TitleId / MSAAppId / StoreId | `7952987A` / `000000004060F900` / `9NL3WWNZLZZN` |
| Main Executable | `game_scarlett_master.exe` (`Id="GTAO"`, `TargetDeviceFamily="Scarlett"`) |
| AppX EntryPoint | `GamingProxyApp.Application.EntryPoint` |
| OS Package Dependency | `Microsoft.GameOs` (`10.0.18362.0`) |
| Protocol | `ms-xbl-7952987a` |
| Persistent Local Storage | `2048 MB` |
| VM Hints | `SMTEnabled=true`, `XboxLockhartTitleMemory=Advanced`, `XboxAnacondaTitleMemory=Advanced` |
| Compiler / SDK (`.xbld`) | `GXDK` (`April 2026 GXDK Update 5`, `10.0.26100.7901`, `sdktype=260405`), `clang.19.1.7_rsg-llvm (RSG-LLVM 0.0.105)`, `clientbldtype=profile` |

### PE32+ Verification (`game_scarlett_master.exe`)

- **Format**: PE32+ (`Magic = 0x020b`)
- **Architecture**: x86-64 / AMD64 (`Machine = 0x8664`)
- **ImageBase**: `0x0000000140000000`
- **EntryPoint RVA**: `0x056a1ec8` (VA `0x00000001456a1ec8`)
- **SizeOfImage**: `0x0b06d000` (`176.43 MiB`)
- **Subsystem**: `2` (Windows GUI), `DllCharacteristics = 0x8160` (ASLR / High-Entropy VA / NX / TerminalServerAware)
- **Sections (10)**: `.text`, `.rdata`, `.data`, `.pdata` (x64 unwind table, 3.42 MiB), `.retplne`, `.tls` (0x1481 bytes), `.voltbl`, `.xbld` (x2), `.reloc`
- **Exports**: 1 symbol (`__XMemAllocationHooks__`)
- **Delay-load imports**: None (`0`)
- **Standard imports**: **68 DLLs**, **587 functions** (see [imports.txt](file:///home/jitheswar/Projects/VIspot/analysis/imports.txt))

### Other Binaries in the Game Directory

- **Runtime / System Image**: `gameos.xvd` (`348,069,888` bytes)
- **MSVC Runtime DLLs shipped in dump (10 files)**: `concrt140.dll`, `msvcp140.dll`, `msvcp140_1.dll`, `msvcp140_2.dll`, `msvcp140_atomic_wait.dll`, `msvcp140_codecvt_ids.dll`, `vccorlib140.dll`, `vcomp140.dll`, `vcruntime140.dll`, `vcruntime140_1.dll`
- **Third-Party / GDK Middleware DLLs shipped in dump (6 files)**: `amd_fidelityfx_loader_xbox.dll`, `amd_fidelityfx_upscaler_xbox.dll`, `Bink2Scarlett.dll`, `libHttpClient.GDK.dll`, `XboxBvhBuilder.dll`, `XCurl.dll`

---

## 2. Imported DLL Groups (`game_scarlett_master.exe`)

### Group 1: Standard MSVC / UCRT Runtime (13 DLLs, 299 imports)

- **MSVC C++ / VC Runtime shipping directly in dump (3 DLLs, 137 imports)**:
  - `MSVCP140.dll` (113)
  - `VCRUNTIME140.dll` (23)
  - `VCRUNTIME140_1.dll` (1)
- **UCRT API-set forwarders (10 DLLs, 162 imports)**:
  - `api-ms-win-crt-math-l1-1-0.dll` (41)
  - `api-ms-win-crt-string-l1-1-0.dll` (31)
  - `api-ms-win-crt-stdio-l1-1-0.dll` (29)
  - `api-ms-win-crt-runtime-l1-1-0.dll` (25)
  - `api-ms-win-crt-convert-l1-1-0.dll` (12)
  - `api-ms-win-crt-time-l1-1-0.dll` (9)
  - `api-ms-win-crt-heap-l1-1-0.dll` (5)
  - `api-ms-win-crt-filesystem-l1-1-0.dll` (4)
  - `api-ms-win-crt-utility-l1-1-0.dll` (4)
  - `api-ms-win-crt-locale-l1-1-0.dll` (2)

> **Note**: `ucrtbase.dll` and the `api-ms-win-crt-*` forwarders do not sit loose in the dump root (on Xbox they come from `gameos.xvd`). VIspot can either map `api-ms-win-crt-*` directly to thin `extern "win64"` wrappers over glibc/Rust or load a compatible UCRT alongside the shipped `msvcp140.dll` / `vcruntime140*.dll`.

### Group 2: Third-Party / Middleware DLLs Shipping in the Dump (4 imported by exe, 72 imports; 6 total files in dump)

| DLL | Exe Imports | Transitive Dependencies (checked via PE IAT) | Notes for VIspot |
| --- | ---: | --- | --- |
| `libHttpClient.GDK.dll` | 38 | `MSVCP140`, `VCRUNTIME140*`, `api-ms-win-crt-*`, `KERNEL32`, `ADVAPI32`, `WINHTTP`, `CRYPT32` | **Stub offline** (single-player only; never contact servers). |
| `Bink2Scarlett.dll` | 23 | `VCRUNTIME140`, `api-ms-win-crt-runtime`, `xmem`, `XAudio2_9`, `api-ms-win-core-*` | Can load native DLL once `xmem` + `XAudio2_9` + core Win32 shims exist, or hook Bink decoding. |
| `XboxBvhBuilder.dll` | 7 | `d3d12_xs`, `xmem`, `MSVCP140`, `VCRUNTIME140*`, `api-ms-win-crt-*`, `api-ms-win-core-*` | Builds raytracing BLAS/TLAS via `d3d12_xs`; or intercept and route directly to `VK_KHR_acceleration_structure`. |
| `amd_fidelityfx_loader_xbox.dll` | 4 | `VCRUNTIME140`, `api-ms-win-crt-*`, `api-ms-win-core-*` | Dynamically loads `amd_fidelityfx_upscaler_xbox.dll` (which imports `d3d12_xs.dll` & `xmem.dll` and embeds `ACCC` RDNA2 shaders). Can either run through `d3d12_xs` shim or bridge to native FidelityFX/FSR on Vulkan. |
| `amd_fidelityfx_upscaler_xbox.dll` | 0 (dynamic) | `d3d12_xs`, `xmem`, `MSVCP140`, `VCRUNTIME140*`, `api-ms-win-crt-*`, `api-ms-win-core-*` | Loaded at runtime by `amd_fidelityfx_loader_xbox.dll`. |
| `XCurl.dll` | 0 (dynamic/unused) | `WINHTTP`, `CRYPT32`, `api-ms-win-crt-*`, `api-ms-win-core-*`, `api-ms-win-eventing-*` | Stub offline if loaded dynamically. |

### Group 3: Xbox & Windows System DLLs NOT in the Dump That VIspot Must Implement (51 DLLs, 216 imports)

#### 3a. Xbox Scarlett / GDK System APIs (9 DLLs in exe IAT + 1 transitive)
- `xmem.dll` (12): `XMemAlloc`, `XMemFree`, `XMemAllocatePhysicalPages`, `XMemFreePhysicalPages`, `XMemMapPhysicalPages`, `XMemMapPhysicalPagesScatter`, `XMemVirtualAlloc`, `XMemTransferMemory`, `XMemGetWorkingSetStatistics`, `XMemIsToolsMemAvailable`, `XMemAllocDefault`, `XMemFreeDefault`
- `AcpHal.dll` (9): `AcpHalCreate`, `AcpHalAllocateShapeContexts`, `AcpHalReleaseShapeContexts`, `ApuAlloc`, `ApuCreateHeap`, `ApuFree`, `ApuIsVirtualAddressValid`, `ApuMapApuAddress`, `ApuMapVirtualAddress`
- `chad.dll` (5): `XDspActivate`, `XDspDeactivate`, `XDspConnectWithMaximumStreamLimit`, `XDspDisconnect`, `XDspSubmitCommand`
- `xapu.dll` (5): `XApuConnect`, `XApuDisconnect`, `XApuEnqueueCommand`, `XApuDequeueResult`, `XApuGetResultCount`
- `d3d12_xs.dll` (3): `D3D12XboxCreateDevice`, `D3D12ConfigureVirtualMemoryX`, `D3D12SerializeVersionedRootSignature` (plus full COM vtable surface!)
- `xg_xs.dll` (2): `XGCreateTextureComputer`, `XGSuggestSwizzleMode`
- `XCRDAPI.dll` (1): `DStorageGetFactory` (DirectStorage)
- `GameInput.dll` (1): `Ordinal#1` (`GameInputCreate`)
- *(Transitive from `Bink2Scarlett.dll`)*: `XAudio2_9.dll`

#### 3b. Win32 / NT / API-Set System DLLs (42 DLLs in exe IAT, 179 imports)
- **Networking (stub offline for single-player)**: `WS2_32.dll` (25, mostly ordinals + `getaddrinfo`/`freeaddrinfo`), `WINHTTP.dll` (15)
- **File I/O & Pipes**: `api-ms-win-core-file-l1-1-0.dll` (22), `api-ms-win-core-file-l2-1-0.dll` (1), `api-ms-win-core-namedpipe-l1-1-0.dll` (2), `api-ms-win-core-handle-l1-1-0.dll` (1)
- **Synchronization**: `api-ms-win-core-synch-l1-1-0.dll` (17), `api-ms-win-core-synch-l1-2-1.dll` (2), `api-ms-win-core-synch-l1-2-0.dll` (1)
- **Threads, Topology, Process & Loader**: `api-ms-win-core-processthreads-l1-1-0.dll` (12), `api-ms-win-core-processthreads-l1-1-1.dll` (2), `api-ms-win-core-processthreads-l1-1-2.dll` (1), `api-ms-win-core-processtopology-l1-1-0.dll` (2), `api-ms-win-core-libraryloader-l1-2-0.dll` (8), `api-ms-win-core-libraryloader-l1-2-1.dll` (1), `api-ms-win-core-processenvironment-l1-1-0.dll` (1)
- **Memory, SEH/RTL & Interlocked**: `api-ms-win-core-memory-l1-1-0.dll` (3), `api-ms-win-core-rtlsupport-l1-1-0.dll` (3), `api-ms-win-core-errorhandling-l1-1-0.dll` (3), `api-ms-win-core-heap-l2-1-0.dll` (1), `api-ms-win-core-interlocked-l1-1-0.dll` (1), `api-ms-win-core-debug-l1-1-0.dll` (2), `api-ms-win-core-windowserrorreporting-l1-1-0.dll` (1)
- **System Info, Time, Locale, Strings & Registry**: `api-ms-win-core-sysinfo-l1-1-0.dll` (6), `api-ms-win-core-sysinfo-l1-2-0.dll` (1), `api-ms-win-core-profile-l1-1-0.dll` (2), `api-ms-win-core-localization-l1-2-0.dll` (3), `api-ms-win-core-localization-l1-2-3.dll` (1), `api-ms-win-core-timezone-l1-1-0.dll` (2), `api-ms-win-core-datetime-l1-1-1.dll` (2), `api-ms-win-core-string-l1-1-0.dll` (2), `api-ms-win-core-string-obsolete-l1-1-0.dll` (1), `ADVAPI32.dll` (3), `bcrypt.dll` (3)
- **App Lifecycle (PSM)**: `api-ms-win-core-psm-appnotify-l1-1-0.dll` (2), `api-ms-win-core-psm-appnotify-l1-1-1.dll` (2)
- **Windowing & Messages (Map to Native Wayland/Hyprland, never raw Xwayland)**: `ext-ms-win-rtcore-ntuser-window-ansi-l1-1-0.dll` (3), `ext-ms-win-rtcore-ntuser-window-l1-1-0.dll` (1), `ext-ms-win-rtcore-ntuser-message-ansi-l1-1-0.dll` (2), `ext-ms-win-rtcore-ntuser-message-l1-1-0.dll` (1)
- **COM & Media Foundation**: `api-ms-win-core-com-l1-1-0.dll` (7), `MFPlat.DLL` (6), `MFReadWrite.dll` (1)

---

## 3. Shader Format & Proton-GE Assessment

- **Shaders**: Main game + FidelityFX shaders ship as **native RDNA2 GPU binaries (`ACCC` / stripped `DXBC` with `NOBC` / `RPF9`-packed shaders in `shaders.rpf`)**, not portable DXIL/DXBC bytecode. Only `XboxBvhBuilder.dll` embeds full SM 6.5 `DXIL` LLVM bitcode (`BC\xc0\xde`). See [shader-format.md](file:///home/jitheswar/Projects/VIspot/analysis/shader-format.md).
- **Proton-GE**: Proton-GE alone cannot execute `game_scarlett_master.exe` because Wine/VKD3D-Proton lack Xbox-exclusive Scarlett DLLs (`d3d12_xs.dll`, `xmem.dll`, `xg_xs.dll`, `XCRDAPI.dll`, `AcpHal.dll`, `chad.dll`, `xapu.dll`) and RDNA2 `ACCC`/native shader translation. However, `dxil-spirv` (from `vkd3d-proton`) can translate `XboxBvhBuilder.dll`'s SM 6.5 DXIL if needed, and Proton-GE's Wayland/Win32 behavior is a useful reference while VIspot builds a **zero-overhead native Rust + Vulkan + native Wayland** host runtime tailored to this hardware.
