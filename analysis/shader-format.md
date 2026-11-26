# Shader Format Findings

## Summary

- **Primary Game & FidelityFX Shaders**: **Native AMD RDNA2 (Xbox Scarlett) GPU binaries**, **not** portable DXIL/DXBC IR.
- **Microsoft `XboxBvhBuilder.dll` (52 shaders)**: **SM 6.5 `DXIL`** with full LLVM bitcode (`BC\xc0\xde`), usable directly or bypassable via Vulkan `VK_KHR_acceleration_structure`.
- **Confidence**: **High** for `amd_fidelityfx_upscaler_xbox.dll`, `XboxBvhBuilder.dll`, and the embedded `DXBC` blobs inside `game_scarlett_master.exe`; **Medium-High** for `shaders.rpf` (pending `RPF9` decryption/decompression parser).

---

## Evidence Observed (Read-Only Small Samples)

### 1. `amd_fidelityfx_upscaler_xbox.dll` (768 KiB, scanned in memory)
- Contains **29 `DXBC` containers**.
- Every container has chunk FourCCs: `['SFI0', 'ISG1', 'OSG1', 'PSV0', 'RTS0', 'HASH', 'ACCC']`.
- **`ACCC`** (AMD Compiled Code Container) holds precompiled native AMD RDNA2 machine code.
- `DXIL` chunks: `0`, LLVM bitcode (`BC\xc0\xde`): `0`.

### 2. `game_scarlett_master.exe` (114.6 MiB, scanned in memory)
- Contains **10 embedded `DXBC` containers** (at file offsets `0x688cd3c..0x68901c2`, preceded by `9c_Wrapped` Scaleform strings).
- Every container has chunks: `['SFI0', 'ISG1', 'OSG1', 'PSV0', 'HASH', 'DXIL', 'PRIV']`.
- Inspecting the `DXIL` chunk payloads (428–484 bytes) shows Shader Model `6.6` headers followed by **`XDAT`** reflection metadata and **`NOBC`** ("No Bitcode" — LLVM IR explicitly stripped), paired with a 12-byte **`PRIV`** chunk (`dce20100...` / `dce20101...`).
- Disassembly at VA `0x140fa0a00` (file offset `0xf9fe00`) confirms the executable inspects `DXBC` headers for the `PRIV` (`0x56495250`) chunk starting with bytes `0xdc 0xe2` and indexes a shader/pipeline map at `0x1475e7760`.
- LLVM bitcode (`BC\xc0\xde`) count across the entire executable: `0`.

### 3. `XboxBvhBuilder.dll` (864 KiB, scanned in memory)
- Contains **52 `DXBC` containers** with chunks `['SFI0', 'ISG1', 'OSG1', 'PSV0', 'RTS0', 'STAT', 'ILDN', 'HASH', 'DXIL']`.
- Contains `104` occurrences of `BC\xc0\xde` (full SM 6.5 DXIL LLVM bitcode) and `0` `NOBC` / `0` `ACCC`.

### 4. `shaders.rpf` (`411,695,600` bytes / ~392.6 MiB)
- Magic header: `9FPR` (`0x52504639` = **`RPF9`**), also verified in `game_scarlett_master.exe` at file offsets `0xfc15d9`, `0x1fb1a19`, `0x1fb1a92`.
- Read-only 32 MiB prefix sample + 64 KiB probes at `0x1000`, `0x10000`, `0x100000`, `0x1000000` show encrypted/compressed RPF9 entry data with `0` raw `DXBC` or `DXIL` headers.
- Combined with `d3d12_xs.dll` (`D3D12XboxCreateDevice`), stripped `NOBC` metadata in the exe, and `ACCC` in FidelityFX, `shaders.rpf` almost certainly stores RAGE-packed precompiled Scarlett RDNA2 shader binaries (`ACCC` / Scarlett PSO blobs).

---

## Implications for VIspot Performance

To avoid 1–3 FPS bottlenecks:
1. **RDNA2 ISA -> SPIR-V AOT + Disk Cache**: Translate RDNA2 microcode (`ACCC` / Scarlett shader binaries) into Vulkan SPIR-V once per shader hash and cache compiled `VkPipeline` / SPIR-V blobs in `.cache/` (using Vulkan `VK_KHR_pipeline_library` / `VkPipelineCache`). Never interpret shaders on CPU.
2. **Wave32 / Subgroup Native Mapping**: Target Vulkan 1.3 subgroups (`VK_EXT_subgroup_size_control` / `wave32` semantics) and bindless descriptor indexing (`VK_EXT_descriptor_indexing`) to match Scarlett RDNA2 execution without CPU draw-call overhead.
3. **Middleware Bypass Option**: Replace `amd_fidelityfx_upscaler_xbox.dll` and `XboxBvhBuilder.dll` calls with native Vulkan FSR / `VK_KHR_acceleration_structure` when beneficial, bypassing Xbox-specific shader translations for middleware.
