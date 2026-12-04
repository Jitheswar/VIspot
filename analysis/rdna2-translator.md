# vispot-rdna2 — containers, gfx10.3 decoder, analysis (tranche 1), SPIR-V emission (tranche 2), in-title execution (tranche 3), title graphics shaders (tranche 4)
Crate: `crates/vispot-rdna2` (MIT OR Apache-2.0, edition 2024). Clean-room: the spec is AMD's public
*RDNA 2 ISA Reference Guide* plus empirical reading of the shipped binaries. No shadPS4 code was consulted.
`llvm-mc -mcpu=gfx1030` is used only as an offline test oracle; library code never links or runs it.
All game data is read-only, in memory, at test/report time. Nothing derived from game bytes is committed.

## 1. Containers
**Discovery.** `dxbc::scan_pe` walks raw PE section data in memory and keeps every `DXBC` hit that passes
structural checks: header, total size, chunk count ≤ 64, and in-bounds chunk offsets.
- FidelityFX DLL: 29 containers in `.rdata` (`SFI0 ISG1 OSG1 PSV0 RTS0 HASH ACCC`); exe: 10; `XboxBvhBuilder.dll`: 52.

REA/Ghidra shows how the DLL uses them. `FUN_18000c760` maps the pass flags through a small table at
`0x18006fb20` to a permutation index. That index selects a 0x130-byte record in `.data` starting at
`0x1800bc0d0`. Each record holds `{u32 size, blob ptr, reflection arrays}`. This is the FidelityFX SDK's
shader-blob accessor. The whole DXBC goes to D3D12 as bytecode, and the Xbox runtime consumes `ACCC`.

**ACCC = `FSPX` v1 package.** Every field below is asserted for all 29 shaders in `tests/game_data.rs`.

| Where | Field |
|---|---|
| +0x00 | `'FSPX'`, version 1, section count 4, total size (= chunk size) |
| +0x10 | section table, 16 B per entry `{kind, offset, size, 0}`: kind 0 HwState @0x50 (28 B), 1 ShaderId @0x70 (20 B), 6 Code @0x100 (n×64 B), 7 Bindings |
| HwState w0..2 | `0x4005cf00 0x6c090102 0` (constant; compiler/format id, meaning unknown) |
| HwState w3/w4 | threadgroup X \| Y<<16, Z \| flags<<16. Flag `0x10` = **wave32** (24 shaders); clear = wave64 (5) |
| HwState w5/w6 | `COMPUTE_PGM_RSRC1` / `RSRC2`: VGPR granule 8 (w32) / 4 (w64), FLOAT_MODE 0xc0, DX10_CLAMP, MEM_ORDERED, USER_SGPR 8 or 14, TGID_X/Y/Z_EN, LDS_SIZE (512 B units, up to 18 KiB), no scratch |
| ShaderId | 32-bit id, then the constant 3, then zeros |
| Code +0x00 | **hash prologue**: 3 × `v_nop_e64` + literal (9 dwords = 0x24). The 16-byte HASH digest sits in the unused vdst/abs/opsel/src fields and literals. The 3rd literal is always `0xac0` |
| Code +0x24 | program up to the last `s_endpgm`, then 10 × `s_code_end` |
| Code trailer | dword after the `s_code_end` run: `1 \| (program_end/4 + 5) << 9`, then 4 zero dwords and `s_code_end` padding |
| Bindings hdr | `0x403`, payload bytes (= size − 20), code dwords, 0, 0, `count<<15 \| 0x440` |
| record 0x41 | **HW binding** `{kind, table_dword_off, register, D3D12 dimension, dwords \| user_sgpr<<8 \| root_param<<16, −1, 0}`. Kinds: `0x300` SRV in table, `0x303` UAV in table, `0x102` root CBV (2-dword VA), `0x401` static sampler |
| record 0x42 | **HLSL declaration** `{0, count \| DXIL class<<8 \| DXIL kind<<16, register, …}` (Texture2D = 2, RawBuffer = 11); matches PSV0 |
| record 0x43 | 16-byte digest (= HASH chunk = prologue) |

Cross-checks that hold for every shader:
- The descriptor stride is 32 bytes: `table_dword_off = slot × 8`, and the slot comes from RTS0 (OFFSET_APPEND resolved).
- `dwords = 8` exactly when the descriptor is a TEXTURE2D T#. Buffer V# and sampler S# are 4 dwords.
- `root_param` is the RTS0 parameter index.
- User SGPR layout: s4 = UAV table pointer, s5 = SRV table pointer, s[6:7] = b0 VA, s[8:9] = b1 VA. TGID follows the user SGPRs.

**Other chunks.**
- `PSV0` (RuntimeInfo3, bind info v1): numthreads matches HwState; entry name, e.g. `fsr4_model_v07_fp8_no_scale_pass9`.
- `RTS0` v1.1: UAV table u0–12, SRV table t0–20, CBVs b0–b3, one static sampler. `fsr_rcas_pass` and `main` (#0, #1) are smaller variants.
- Exe `DXIL` chunks: SM 6.6 VS/PS, bitcode = `NOBC`. They carry an `XDAT` table
  `{id, offset, size}` × 3, with ids 0x12 (16-byte hash), 0x0d (`XBCH` v3, zlib, e.g. 0x158 → 0x4dd bytes)
  and 0x07 (tail ending in `NOBC`).
- `PRIV` (12 B) starts `dc e2` (byte 2 = 0/1 variant). Exe shader ISA therefore lives elsewhere (`shaders.rpf`/`XBCH`).

## 2. gfx10.3 decoder
`isa::Decoder` produces a typed `Instruction` with the encoding, opcode, mnemonic, dst/src operands,
per-source neg/abs/sext, and encoding-specific modifiers. It covers SOP1, SOP2, SOPK, SOPC, SOPP, SMEM,
VOP1, VOP2, VOPC, VOP3a/b, VOP3P, VINTRP, DPP16, DPP8, SDWA, literals, DS, MUBUF, MTBUF (unified
formats), MIMG (NSA, a16/d16/g16, BVH), FLAT, GLOBAL, SCRATCH and EXP. Operand widths come from the
opcode type signature. Lane-mask operands (VCC, VOPC/VOP3b sdst, cndmask selector) are sized by wave mode.
`Instruction::to_llvm()` renders llvm-mc syntax.

**Synthetic tests** (`tests/isa_vectors.rs`; committed vectors need no tools at test time):
- Each of wave32 and wave64 has 2,077 vectors. They come from one canonical encoding per opcode in every
  table plus ~330 hand-written lines covering modifiers, DPP/SDWA, NSA, hwreg/sendmsg/waitcnt/depctr,
  swizzle and exp.
- 1,611 vectors per mode are oracle-valid, and **all 1,611 match**.
- The rest are encodings the oracle rejects. Most have non-zero unused fields, which hardware ignores and
  this decoder also accepts.
- Regenerate: `python3 crates/vispot-rdna2/tests/vectors/gen_vectors.py`.

**Differential test on game data** (`tests/differential.rs`, `#[ignore]`, skipped without game files or llvm-mc):
- Every instruction of all 29 programs is fed to llvm-mc separated by `s_nop 0x3ff`, so each oracle chunk
  maps to exactly one of our instructions.
- Result: **46,373 instructions: 46,284 identical, 89 oracle-unrepresentable, 0 disagree** (5.9 s).
- The 89 are all `v_dot4_i32_i8` with VOP3P `op_sel` set on an inline constant, e.g. `op_sel:[0,1,0]`
  `op_sel_hi:[1,0,1]`. The compiler uses this to build a 32-bit constant such as `0x40000000` from inline
  `2.0` placed in the high half. LLVM's integer-dot definitions have no op_sel, so it rejects these
  encodings. Their neighbouring instructions all agree, which confirms the boundaries. We keep the bits;
  translation must honour them.
- A second LLVM quirk: it prints `v_fma_mix_f32` f16 literals truncated to 16 bits. The renderer matches
  that, but the IR keeps all 32 bits, because op_sel can select the high half.

## 3. Control flow (`cfg.rs`)
Every RDNA branch condition is wave-uniform (SCC, VCCZ, EXECZ, constant `s_setpc`), so the machine CFG is
a *uniform* CFG. Per-lane divergence lives only in EXEC: `v_cmpx`, `s_and_saveexec`, `s_andn2 exec`, and
`s_mov`/`s_or exec` restores. `s_cbranch_execz` only skips regions where no lane is active.

The module builds:
- basic blocks and edges, including resolved `s_getpc` + add + `s_setpc`;
- RPO, dominators and post-dominators (Cooper–Harvey–Kennedy);
- natural loops and a reducibility check;
- a structuring plan: an `OpSelectionMerge` target (the immediate post-dominator) for each conditional
  branch, and header/continue/merge for each loop, with a problem list for multi-exit, multi-latch or
  irreducible regions;
- an EXEC event classifier (Save, Narrow, Invert, Restore, Other).

**Corpus:** 298 blocks, 131 selections, 16 loops, 100 exec-skip branches. Every CFG is reducible, every
loop has a single exit, and **no structuring problems** were found. EXEC events: Narrow 95, Invert 59,
Restore 49, Save 36, Other 69.

**Mapping EXEC to SPIR-V.**
- SPIR-V control flow mirrors the uniform CFG exactly. Every SPIR-V branch is uniform, so selection
  constructs never diverge.
- EXEC becomes a per-invocation `active` bool. When EXEC is read as data it becomes
  `subgroupBallot(active)`. Writing a mask sets `active = bit(mask, lane)`.
- VGPR writes are `OpSelect(active, new, old)`. Stores and atomics are guarded with `if (active)` in a
  tiny selection construct.
- `s_cbranch_execz` becomes `subgroupAny(active) == false`, or is dropped as a pure optimisation.
- Cross-lane operations (readlane, DPP, permlane, ds_swizzle) run outside any divergent construct with
  all invocations present, which matches hardware reading inactive lanes.
- An optional later optimisation predicates whole regions with structured `if (active)` when a region
  contains no cross-lane or EXEC-reading operations.

## 4. IR and SSA (`ir.rs`)
- **Lane model:** one lane = one invocation; wave size pinned via `VK_EXT_subgroup_size_control`
  (`requiredSubgroupSize` 32/64 + `FULL_SUBGROUPS`), `local_size` = HwState threads.
- **Values:** VGPRs are per-invocation `u32` SSA values, bit-cast at use sites (f32, f16x2, i8x4, pairs
  for 64-bit). SGPRs are uniform `u32`. SCC is a uniform bool. VCC and other lane masks are a
  per-invocation bool, plus a ballot when consumed as scalar data. EXEC is the `active` predicate.
- **Implemented:**
  - explicit and implicit `def_use`: SCC writers/readers, EXEC on every vector op, VCC for branches and
    `div_fmas`, M0, FMAC/dot accumulators, SDWA preserve;
  - block liveness;
  - pruned SSA φ placement from iterated dominance frontiers ∩ live-in. Corpus total: 337 φ = 262 VGPR,
    19 SGPR, 56 EXEC;
  - `lane_class` (corpus counts): PerLane 35,892, Uniform 7,978, Control 1,271, Memory 485,
    ExecWrite 272, CrossLane 164, Ballot 162, LDS 149.
- **Subgroup ops:**
  - `v_readlane` / `v_readfirstlane` → `subgroupShuffle` / `subgroupBroadcastFirst`;
  - `v_writelane` → `select(lane == k)`;
  - `v_mbcnt` → `subgroupBallotExclusiveBitCount`;
  - DPP quad_perm → `subgroupQuadShuffle`; row_* and dpp8 → `subgroupShuffle` with computed lane ids,
    honouring bound_ctrl/fi and row/bank masks;
  - `v_permlanex16` → `subgroupShuffle`;
  - VOPC → `subgroupBallot`.

## 5. Resource analysis (`resources.rs`)
Abstract interpretation over the uniform CFG, with SGPR provenance values: `User(n)`, `Ptr{n+off}`,
`Desc{table n, byte, patched}`, `DynDesc`, `CbData`, `Const`, `TgId`. It also tracks SGPRs spilled to
VGPR lanes (`v_writelane` → `v_readlane`) and folds constants for S# immediates (`s_bfm`, `s_and`, …).

**Result: 1,884 descriptor uses, 1,884 resolved** (`tests/game_data.rs` asserts 100%).

| Pattern | Uses |
|---|---|
| `s_buffer_load*` from a V# fetched out of the SRV table (raw buffer, network weights) | 1,345 |
| `s_buffer_load*` through an inline V# built from a root CBV VA (`s_mov_b64` + `-1` + `0x31016fac`) | 44 |
| buffer load/store/atomic on UAV raw buffers (V# patched by ALU) | 328 |
| image load/store/atomic on UAV/SRV Texture2D T# | 147 |
| `image_sample_lz` with T# from the SRV table + **immediate static-sampler S#** (`0x3092 0x00fff000 0x18500000 0`) | 10 + 10 |

328 V#s are patched before use: `s_and_b32`/`s_or_b32` on word 3 (OOB_SELECT), and
`s_bfe_u32`/`s_mul_i32` (stride × num_records). Emission therefore needs explicit robust-buffer bounds
semantics, not just "the descriptor at slot N". Table fetches use only constant offsets: there is no
dynamic indexing in this corpus.

The Vulkan binding contract built on this analysis is in §7.

## 6. Opcode histogram (29 shaders, counts only; 177 distinct mnemonics)
- **By encoding:** VOP2 30,888 · SOP1 4,008 · SOP2 2,578 · VOP3 2,567 · VOP3P 1,803 · SMEM 1,481 ·
  SOPP 1,271 · VOP1 866 · MUBUF 328 · VOPC 170 · MIMG 157 · DS 149 · SOPC 65 · SOPK 42.
  There is no MTBUF, FLAT, EXP or VINTRP.
- **Top mnemonics:** v_dot4c_i32_i8 25,813 · s_mov_b32 2,629 · v_add_f32 1,662 · s_add_u32 1,554 ·
  v_dot4_i32_i8 1,547 · v_cvt_pk_u8_f32 1,404 · s_mov_b64 1,325 · s_buffer_load_dwordx16 1,168 ·
  s_waitcnt 848 · v_add_nc_u32 668 · v_mul_f32 599 · v_min_f32 504 · v_fmac_f32 338 · v_lshlrev_b32 278 ·
  v_xor_b32 263 · v_cndmask_b32 256 · v_fma_f32 256 · v_mov_b32 221 · s_lshl_b32 195 · s_or_b32 189 ·
  v_exp_f32 187 · v_med3_f32 186 · s_clause 173 · buffer_load_dwordx4 161 · v_log_f32 157 · image_load 115.
- **Takeaway:** FSR4 is an int8 dot-product network (59% of instructions are `v_dot4*`). Weights stream
  through `s_buffer_load_dwordx16` into SGPRs, and activations pack through `v_cvt_pk_u8_f32` and SDWA.
  Emission should target `SPV_KHR_integer_dot_product` (`OpSDotAccSat`, packed 4×8-bit), with a
  bit-exact fallback.

## 7. Tranche 2: SPIR-V emission (`spirv.rs`) and validation
**Emitter.** `rspirv` builds a SPIR-V 1.6 / Vulkan 1.3 GLCompute module.
- **Registers** are `Function` variables: 128 SGPRs + SCC (uniform), and VGPRs per lane half. Drivers
  promote them to SSA.
- **Control flow** is the uniform machine CFG inside one structured dispatch loop:
  `loop { switch (pc) { case B: …; pc = next } } while (pc != EXIT)`. It is always valid structured
  SPIR-V, and every branch condition (SCC, VCCZ, EXECZ) is wave-uniform. Replacing it with
  selection/loop merges is a later optimisation (the §3 plan already finds every merge).
- **EXEC** is SGPRs 126/127. Every lane write is predicated on the lane's bit: `OpSelect` for VGPRs, a
  structured `if` for memory. VOPC/VOP3b/`v_cmpx` lane masks are `subgroupBallot(cond && active)`.
- **Cross-lane:** readlane/readfirstlane use `GroupNonUniformBroadcast`. DPP16/DPP8 (quad_perm,
  row_shl/shr/ror/mirror/share/xmask, bound_ctrl, fi, row/bank masks) and `v_permlanex16` use
  `GroupNonUniformShuffle`, run with all invocations present. A subgroup barrier follows each LDS or
  global write, because lanes are not lock-stepped in SPIR-V.
- **Waves:** wave32 runs on a 32-wide subgroup (`requiredSubgroupSize` 32 + `REQUIRE_FULL_SUBGROUPS`;
  native on NVIDIA). **wave64 is emulated with two lanes per invocation** (`L`, `L+32`, so `LocalSize` =
  threads/2). DPP rows, `permlanex16` and quad ops never cross a 32-lane half, so they stay intra-subgroup.
  Ballots, readlane and mbcnt combine both halves explicitly. Thread id = `SubgroupId·W + lane`.
- **Arithmetic:**
  - f32 ops carry `NoContraction`; only the ISA's fused ops use `Fma`.
  - fp32 denormal flushing (`FLOAT_MODE` 0xc0) emits `DenormFlushToZero` when the device supports it.
    The RTX 3050 does not, so the CPU reference follows the device.
  - f16 and packed-f16 maths is computed in f32 and rounded to nearest-even by `PackHalf2x16`.
  - `v_dot4*` is bit-exact (VOP3P `op_sel` on inline constants honoured; 16-bit inline constants).
  - `cvt_pk_u8` and f→i conversions use explicit saturating rules.
- **Memory:**
  - MUBUF and `s_buffer_load` decode the V# at run time (48-bit base, stride, num_records, OOB_SELECT
    0–3) and access `PhysicalStorageBuffer64` pointers with hardware bounds rules: OOB loads return 0,
    OOB stores are dropped.
  - LDS is a `Workgroup` array of LDS_SIZE bytes, bounds-checked.
  - Images: 2D `image_load`, `image_store` (x/xy/xyz/xyzw dmask, d16, a16, NSA), `image_atomic_add`
    (R32_UINT), and `image_sample_lz` with the immediate static sampler. They use bindless arrays with
    `OpImageQuerySize` bounds checks.
- **Coverage:** all 29 corpus shaders emit; `spirv-val --target-env vulkan1.3` passes **29/29**
  (`tests/spirv_emit.rs`). Opcodes outside the corpus set return `EmitError::Unsupported` (never skipped).

**Binding contract (`abi.rs`, ABI v1) for `d3d12_xs` / vkd3d-proton.**
- **Push constants (80 B):** `user_sgpr[16]`, `table_window` (u64), and a reserved `va_map` (u64).
- **Descriptor tables:** a table pointer is the byte offset of the table in the shader-visible shadow
  heap (`gpu_handle − heap_gpu_start`). SMEM fetches proven by §5 to use a 32-bit table pointer read
  `table_window + ptr + offset`, where `table_window` is the BDA of a GPU copy of the 32-byte shadow slots.
- **Image slots:** index `(ptr + byte_offset)/32`, the same as the vkd3d-proton bindless index. Set 0
  binding 0 is `texture2D[]`, 1 is `image2D[]` (format-less), 2 is `uimage2D[]` (r32ui), 3 is `sampler[]`
  (static samplers in `Emitted::samplers` order).
- **Buffer slots** hold an AMD V# written by the host at view-creation time: **base = Vulkan device
  address** (CPU-side rewrite of the title VA through `mem_translate_va`), num_records = size,
  `OOB_SELECT=3` (`abi::raw_vsharp`).
- **Root CBV/SRV/UAV VAs** in user SGPRs are translated by the host before the push. So no per-access
  translation runs in the shader. VAs the shader would read from title memory are the reserved `va_map`
  hook (a sorted range table); none occur in the corpus.

**CPU reference interpreter (`interp.rs`).**
- Independent of the emitter, written from ISA semantics.
- Real 32/64-lane waves with 64-bit EXEC/VCC.
- Round-robin waves per workgroup with `s_barrier`, LDS, and the same memory/image ABI.
- An instruction budget and coverage statistics.

**GPU harness (`tests/gpu.rs`, ash, headless).**
- Picks the device dynamically: discrete first, `VISPOT_GPU` overrides.
- Feature requirements: BDA, subgroup-size control + full subgroups, descriptor indexing (partially
  bound), format-less storage images, `shaderInt64`.
- Per shader:
  - 32 MiB random SRV/UAV buffers in the shadow heap;
  - 64×64 RGBA32F (or R32_UINT) images;
  - constant buffers of small values (two fills; three for `main`);
  - 2 workgroups.
- Every output dword of every buffer and image is compared CPU vs GPU: exact, approx (≤2e-3 relative or
  one u8/f16 step: transcendental and bilinear-filter rounding), or mismatch.
- **Result on the RTX 3050: 59/59 runs pass (29/29 shaders, wave32 and wave64), 0 mismatches.**
  - 48,055 dwords were written by the shaders; about 747 M dwords were compared in total.
  - 60 dwords are approx, all in the bilinear-sampling prepass (#27) and the transcendental-heavy
    postpass (#15).
  - Cross-check: the llvm-mc decoder differential is unchanged (46,284 / 46,373 agree, 89
    oracle-unrepresentable, 0 disagree).

**Cache (`cache.rs`).** `.cache/shaders/<HASH>-abi<N>-v<crate>-ftz<b>.{spv,meta}`, written with
write-then-rename, plus an FNV checksum. Torn, stale or ABI-mismatched entries are misses.
`Rdna2Translator { opts, cache_dir }` implements `ShaderTranslator` end to end.

## 8. Tranche 3: in-title execution (`shims/d3d12_xs/vkexec.c`)

**Build.** `crates/vispot-rdna2-capi` is a C ABI cdylib (`vr2_translate/info/words/binding/sampler/free`,
`vr2_abi_version`, thread-local `vr2_last_error`). `crates/vispot-rdna2-capi/build-win.sh` builds it as
`target/win64-dlls/vispot_rdna2.dll`. It uses a repo-local rustup/cargo home
(`target/rustup`, `target/cargo-home`) with the `x86_64-pc-windows-gnu` target and
`x86_64-w64-mingw32-gcc`. `shims/build.sh d3d12_xs` calls it, and exposes the system Vulkan headers to
mingw through `target/vk-include`.

**Interop.** On the backend device, `d3d12_xs` queries vkd3d-proton's `ID3D12DXVKInteropDevice1`
`{902d8115-…}`. The slots used are:

| Slot | Method |
|---|---|
| 6 | `GetDeviceFeatures` |
| 7 | `GetVulkanHandles` |
| 9 | `GetVulkanImageLayout` |
| 13 | `GetVulkanResourceInfo1` |
| 16 | `BeginVkCommandBufferInterop` |
| 17 | `EndVkCommandBufferInterop` |

vkd3d-proton's interop IDL is LGPL-2.1, so only the IIDs and the vtable order are restated; no header
is included. Vulkan is called through `vulkan-1.dll` (winevulkan) on vkd3d's own `VkDevice`.

**Pipelines.** `CreateComputePipelineStateX` (+0x1f0) tries the backend first (DXIL; off by default),
then `vr2_translate`. Translation is cache-first: the cache is `.cache/shaders`, the sibling of
`VKD3D_SHADER_CACHE_PATH`, reached via `Z:`, or `VISPOT_SHADER_CACHE`. A translated PSO becomes a
`VkPipeline` on one shared ABI v1 layout:

- set 0 holds `texture2D[]`, `image2D[]` and `uimage2D[]`, sized from the device's
  update-after-bind limits (capped at the 1 M shader-visible heap size), plus `sampler[1]`;
- an 80 B push-constant range;
- required subgroup size and full subgroups, when vkd3d enabled them.

A PSO stays a counted UNTRANSLATED placeholder in each of these cases (the reason is logged):

- the container is not ACCC;
- translation is unsupported;
- the code uses immediate samplers (FFX #27 only);
- there are more than 16 user SGPRs;
- pipeline creation fails.

**Descriptors.** `descriptors.c` reports each CBV/SRV/UAV view by id. Each view is encoded once:

- buffers become a raw V# (base = `GetGPUVirtualAddress` + offset, size in bytes);
- `TEXTURE2D` SRVs become a sampled `VkImageView`, from `GetVulkanResourceInfo1` and the view format.
  The layout comes from `GetVulkanImageLayout(NON_PIXEL_SHADER_RESOURCE)`;
- `TEXTURE2D` UAVs become a storage view in `GENERAL` layout; `R32_UINT`/`SINT` views go to binding 2;
- other dimensions are logged and left zero.

Each shader-visible CBV/SRV/UAV shadow heap has a per-slot view-id table. On the first translated
dispatch that uses the heap, it is materialised: an UPLOAD-heap mirror buffer (32 B/slot, persistently
mapped) plus a descriptor set, after which `shadow_update` keeps both current. vkd3d-proton GPU VAs are
Vulkan BDAs; this is checked at the first materialisation (`… -> identical` on the RTX 3050).

**Dispatch.** Wrapped lists record `SetComputeRootDescriptorTable` (slot 31) and
`SetComputeRootConstantBufferView` (slot 37) in a per-list side table, then forward. The root CBV VA is
translated with `mem_translate_va` for the backend too. `Dispatch` with a translated PSO builds the push
constants:

- table bindings get `(handle − heap_start)/increment × 32`;
- root CBVs get the VA lo/hi;
- `table_window` gets the mirror BDA.

It then records into the backend list's command buffer inside `Begin/EndVkCommandBufferInterop`:
barrier, bind pipeline, bind set 0, push constants, `vkCmdDispatch`, barrier.

**State interplay with vkd3d-proton.**
- `Begin` hands over the list's current command buffer (outside a render pass). `End` makes vkd3d
  re-emit its pipeline, descriptor and root state before its next command. vkd3d therefore never sees
  our bindings, and we never depend on its state.
- Title `ResourceBarrier`s keep going to vkd3d. The two full memory barriers (`ALL_COMMANDS` →
  `COMPUTE` → `ALL_COMMANDS`) order the foreign dispatch against vkd3d work. In the e2e test (upload
  copy → title barrier → interop dispatch → barrier → readback copy, all in one list), every result is
  correct. Image layout transitions that vkd3d defers are not yet exercised (buffers only).
- A translated PSO is never passed to vkd3d. `SetPipelineState` with one marks the list. Draws and
  `ExecuteIndirect` while it is bound are skipped and counted, like untranslated work. Setting any other
  PSO clears the mark.

**End-to-end test** (`shims/d3d12_xs/tests/run.sh`). `examples/vkexec_e2e.rs prepare` reads the FFX DLL
at test time and checks that each ACCC table slot equals the RTS0 range slot. It writes these into
`target/tmp`, which is deleted afterwards:

- synthetic inputs (32 MiB buffers, small-valued CB);
- the container offset;
- the CPU-interpreter outputs.

`vkexec_e2e.exe` then reads the container from `G:` (read-only, memory only) and drives `d3d12_xs` as a
title would:

1. Xbox device and +0x1f0 PSO;
2. a title heap with RAW buffer UAV/SRV views;
3. root tables and CBVs;
4. `Dispatch` and readback.

`compare` checks every dword. **Result on the RTX 3050:**

| Shader | Wave | Dwords written | Dwords compared | Exact | Mismatch |
|---|---|---|---|---|---|
| #2 `pass5_post` | 32 | 224 | 8.4 M | 8.4 M | 0 |
| #6 `pass9` | 64 | 4,100 | 16.8 M | 16.8 M | 0 |

**Title run** (`scripts/run.sh --timeout 180`):

- 53 `CreateComputePipelineStateX` calls. All are real DXIL containers
  (`SFI0,ISG1,OSG1,PSV0,RTS0,STAT,ILDN,HASH,DXIL`, XboxBvhBuilder-style) and correctly stay placeholders.
- 0 ACCC PSOs reached the executor, 0 translated, 0 dispatches; the boot does not reach FidelityFX or
  title compute yet.

## 9. Open problems
- Executor: immediate (static) samplers are unsupported. The planned fix is a per-pipeline set 1,
  which needs an ABI bump.
- Executor: root constants and root SRV/UAV bindings are not mapped; no ACCC binding kind for them
  has been seen yet.
- Executor: there are no `VkPipelineCache` persistence, no view GC and no `ImageView` destruction.
  Uint images used without atomics (binding 1 with a UINT view) are undefined. Non-2D views are
  unmirrored.
- Executor: placeholders and translated PSOs passed to `Reset`/`CreateCommandList` as the initial PSO
  would reach vkd3d. This is pre-existing for placeholders.
- Executor: whether Xbox lists use the desktop root-setter slots 31/37 is unverified in-title; no
  title dispatch has run yet.
- Unexplained but recorded: HwState w0/w1, ShaderId word, trailer "+5"; binding kind/`count` bytes inferred.
- Title shaders: resolved in §10. The code is in `XBCH` (`FSSM`), not behind a `PRIV` lookup.
- Integer-dot `op_sel`, `cvt_pk_u8` rounding, gfx10 zeroing of the f16 high half, d16 store channels
  and `v_cmp` ordering are interpretations. CPU and GPU agree with each other, but only real RDNA2
  hardware (or vendor documentation) can confirm them.
- Coverage is input-limited. `main` (#1) reaches 29–53% of its instructions and writes 1 dword under
  synthetic constant buffers. Realistic CB contents from boot traces are needed to drive every path.
- The dispatch-loop CFG costs performance (compute and graphics). The next step is structured
  emission from the §3 merge plan plus `SPV_KHR_integer_dot_product`.
- wave64 on subgroup-64 hardware (AMD) could run natively; for now the emulation is used everywhere.
- MTBUF, EXP and VINTRP are now exercised by title shaders (§10); FLAT is still verified only by synthetic vectors.


## 10. Tranche 4: title graphics shaders (`title.rs`, `fssm.rs`, `sig.rs`, `spirv_gfx.rs`, `spirv_img.rs`)

### Where the native code lives
`shaders.rpf` stores RAGE effect files. Each shader blob is a packed record found by in-memory scanning
(`title.rs`); nothing is extracted. The record is `u16 0xdce7, u16 13, u32 packed, u32 unpacked`
followed by raw deflate, and it inflates to one DXBC container with
`SFI0 ISG1 OSG1 PSV0 HASH DXIL PRIV`. 26,503 containers inflate without error:

| DXIL kind | Count |
|---|---|
| PS | 12,101 |
| mesh (stream tag 0x18) | 9,282 |
| CS | 2,689 |
| VS | 2,236 (195 run on the ES stage, feeding a GS) |
| GS | 195 |

The `DXIL` chunk is stripped (`NOBC`). Its `XDAT` entry `0x0d` is `XBCH`
(`u32 3, u64 packed, u64 unpacked`, then zlib), which holds the native package `FSSM`. The containers
the title passes to device slot 86 are these same containers. The code travels inside them, so the
translator needs no external lookup. `PRIV` (`dc e2 <ver 0..5> <0|1>`, high-entropy, not deflate) is
the title's own compact root-signature description, consumed at `0x140fa09f0` to build the root
signature it gives to device slot 16. FSSM binding records point at that root signature's parameters
(`root_param`).

### FSSM layout
The layout below is checked over the whole archive by `tests/title_corpus.rs`. Offsets are relative to
the package.

- `+0` holds `'FSSM'`, `u16 1, u16 1` and the size.
- `+0x10` holds `u64 6`; `+0x18` holds six `u64` body offsets (+0x10) for the hardware stages LS, HS,
  ES, GS, VS, PS. `0xdeadbeefdeadbeef` marks an absent stage. Mesh and CS packages use other slots
  (not decoded yet).
- Stage record fields:
  - `+0x0/+0x8`: code offset and size.
  - `+0x14` flags: bit 5 = wave32 (927 PS; all others wave64), bit 2 = fetch shader at `s[4:5]`,
    bits [23:16] = user-SGPR count.
  - `+0x30/+0x3c`: binding records (5 dwords each). They use the ACCC `HwBinding` layout
    `{kind, table dword offset, register, dimension, dwords | sgpr<<8 | root<<16}`:

    | Kind | Meaning |
    |---|---|
    | `0x300` | SRV in table |
    | `0x302` | CBV in table |
    | `0x303` | UAV in table |
    | `0x401` | static sampler |
    | `0x2`, `0x100` | root CBV / SRV with a 4-dword V# in user SGPRs |

- VS records:
  - `+0x78`: fetch records, 5 bytes each: `{6, ISG1 register, mask, first VGPR, ncomp-1}`.
    `+0x118` holds their count, which equals the ISG1 attributes with `rw_mask != 0` in all 2,041 VS.
  - `+0x11c`: param records, 6 bytes each: `{6 generic | 7 clip | 8 cull, OSG1 register, param}`.
    `+0x1dc` holds their count. A VS without params still exports a dummy `param0`.
  - `+0x1e0`: `SPI_SHADER_PGM_RSRC2_VS`.
- PS records:
  - `+0x78`: interpolant records, 8 bytes each: `{6, ISG1 register, mask, attribute slot}{flags}`;
    `+0x178` holds their count.
  - `+0x17c`: `SPI_SHADER_PGM_RSRC2_PS`. The prim mask arrives in `s[user_sgprs]`.
  - `+0x188`: `SPI_PS_INPUT_ENA`. VGPRs are packed in ENA order, which matches the live-in registers.
  - `+0x18c`: `DB_SHADER_CONTROL`; `+0x190`: `CB_SHADER_MASK`.
  - `+0x1a0`: eight MRT blocks of 404 bytes. Each is a patch dword offset (`0xffffffff` = unused) plus
    10 variants in `SPI_SHADER_COL_FORMAT` order (ZERO, 32_R, 32_GR, 32_AR, FP16, UNORM16, SNORM16,
    UINT16, SINT16, 32_ABGR). A variant is 10 dwords: 4 ALU (`v_cvt_pk*`/`s_nop`), `exp`, padding. The
    stored code holds one variant at each site. The translator patches 32_ABGR, a lossless 4×32-bit
    export, and lets Vulkan convert to the attachment format.
- The code starts with a 2-`v_nop_e64` hash prologue (0x18 bytes) and may carry inline constant data
  after the last `s_endpgm`. The program end is found by following branches.

### Scarlett ISA delta
Title code uses the gfx10.1 `v_mac_f32`, `v_madmk_f32`, `v_madak_f32` (VOP2 0x1f–0x21) and `v_mad_f32`
(VOP3 0x141). They were removed on gfx1030, and `llvm-mc -mcpu=gfx1010` decodes them identically.
They are unfused multiply-adds (the product is rounded first). `s_setreg` writes to MODE rounding bits
(around f16 packing) and to the gfx1030-named `FLAT_SCR_LO/HI` (20/21) are treated as no-ops.

### Stage semantics (`spirv_gfx.rs`)
**Waves.** "Narrow wave64": wave64 code runs one lane per invocation on a 32-wide subgroup.
`EXEC_HI`/`VCC_HI` read as 0 and lane masks have zero high halves. One invocation is one vertex or
pixel, as fragment shaders require. `EXEC` at entry is `ballot(true)`.

**VS inputs.** `v0` = VertexIndex, `v3` = InstanceIndex − BaseInstance (D3D `SV_InstanceID`). The
fetch-shader call `s_swappc_b64 s[4:5], s[4:5]` becomes `x_vertex_fetch`, which writes each fetch
record's VGPRs from a vertex input at `Location = ISG1 register`. Formats and strides come from the
pipeline's input layout.

**VS outputs.**
- `exp pos0` → Position.
- `pos1`/`pos2` → ClipDistance/CullDistance, in OSG1 order with clip first.
- `exp paramN` → one scalar output per component at `Location = OSG1 register of param N`,
  `Component = c`. Params sharing a register share variables.

**Vertex pulling.** Typed `tbuffer_load_format_*` loads are implemented for the gfx10 unified formats
used (8888, 1616, 2101010, 16x4, 32xN; unorm/snorm/uint/sint/float), in both the emitter and the
interpreter.

**PS inputs.**
- The ENA layout fills `POS_X/Y/Z` (FragCoord), `POS_W` (1/FragCoord.w = clip w), `FRONT_FACE`
  (1/0) and `SAMPLE_COVERAGE`.
- `v_interp_p1/p2/mov` (and the f16 forms) read a scalar input per (slot, channel). The interpolation
  decoration comes from the I/J VGPR pair used: center, centroid or sample, perspective or
  noperspective; `mov` is flat, and integer inputs are flat.
- Linkage is by **semantic**. Given the VS output signature (`GraphicsStage::link`), each PS component
  takes the Location/Component of the matching VS output element. Without it, `Location = register`.
  Channels read beyond an element's mask map through that register's element.

**PS outputs.**
- `exp mrtN` → `vec4`/`uvec4`/`ivec4` at `Location N`. The type follows `EmitOptions::rt_uint` and
  `rt_sint`, taken from the RT formats.
- `mrtz.x` → FragDepth (DepthReplacing). Stencil and coverage exports are rejected.
- The final `exp … done vm` demotes lanes outside EXEC: discard via `OpDemoteToHelperInvocation`.
- `s_wqm` is quad-OR on the mask, and `ds_swizzle` maps to subgroup shuffles.

### Graphics ABI (extends ABI v1; compute unchanged)
- **Push constants**, one block for both stages (`abi::GFX_*`): `u64 table_window @0, u64 va_map @8,
  u32 user[48] @16`. VS user SGPRs are `user[0..24]`, PS `user[24..48]`; 208 bytes in all.
- **User SGPRs from binding records**, as in compute:
  - table kinds (`0x300/0x302/0x303`): `user[sgpr] = (table GPU handle − heap start)`, the byte
    offset into the descriptor-table window;
  - `0x2`/`0x100`: `user[sgpr..+4]` = V# of the root CBV/SRV (base = buffer device address, size,
    `RAW_VSHARP_WORD3`);
  - the fetch-shader address `s[4:5]` is ignored.
- **Descriptor window slots.** Buffer views hold a raw V#. Image and sampler-heap slots hold
  `{dword0 = bindless index, dword1 = numeric class (0 float, 1 uint, 2 sint)}`. This is a new
  host-side requirement. It lets table, bindless (dynamic-offset, 75% of the old PS gap) and copied
  descriptors work: the shader reads the words it loaded.
- **Bindless arrays.** All of them are chosen only by `abi::image_binding` / `abi::sampler_heap_binding`
  (the pluggable binding model, to be replaced by the vkd3d-proton root-signature mapping):
  - set 0 bindings 0–2 as in compute;
  - 4: sampler heap;
  - 8 + 3·dim + class: sampled image arrays for dims 1D, 1D-array, 2D, 2D-array, 3D, Cube;
  - 32 + dim: shadow arrays;
  - 40 + 2·dim (+1 for r32ui): storage arrays.
- **Static samplers** (immediate S# in code) go to set 1 binding 0 `sampler[]`, in
  `Emitted::samplers` order; compute keeps set 0 binding 3.
- **Image operations.** Sample, `_lz/_l/_b/_d/_c/_cl` and gather4 are implemented, plus get_lod,
  get_resinfo, load/load_mip, store, and atomics (add, or, and, xor, umin/umax, swap). Loads are
  bounds-checked to match AMD's zero-for-OOB, and the view class is selected at run time. Cube
  coordinates (s, t, face) are turned back into a direction.

### Entry points
- `translator::translate_graphics_stage(dxbc, vs_dxbc, opts, cache_dir)` returns SPIR-V, the stage,
  interface variables (`Emitted::io`), static samplers, binding records, the user-SGPR count and the
  fetch flag. It is cache-first; the key is HASH + options + VS link signature.
- The C ABI is `vr2_translate_graphics(dxbc, len, vs_dxbc, vs_len, ftz32, rt_uint_mask, rt_sint_mask,
  cache_dir, &m)`, plus `vr2_stage`, `vr2_io`, `vr2_binding` with new kinds `VR2_BIND_CBV_TABLE`,
  `VR2_BIND_ROOT_VSHARP`, `vr2_words` and `vr2_sampler`.

### What d3d12_xs passes / builds (slot 86 stream → Vulkan pipeline)
1. Per stage, the VS/MS and PS DXBC from the stream (`+0x18/+0x20`, `+0x30/+0x38`), the VS container as
   `vs_dxbc` for the PS, and RT-format integer masks from stream `+0x284` (UINT/SINT).
2. Vertex input: for each `io` entry of kind 0 (`location = ISG1 register`), the stream input-layout
   element with the same semantic gives the binding (InputSlot), format, offset and rate. The ISG1
   register of a semantic comes from the VS container.
3. Colour attachments come from `io` kind 3, depth from FragDepth. Topology, rasterizer, blend and
   depth come from the stream. Rect lists (`0x11`) still need expansion.
4. At bind/draw time:
   - fill VS/PS `user[]` from the current root arguments through each stage's binding records;
   - set `table_window` to the BDA of the AMD-slot mirror;
   - write mirror image/sampler slots as `{index, class}`;
   - bind the per-pipeline sampler set (set 1).

### Verification
- **Corpus** (`tests/title_corpus.rs`, `VISPOT_TITLE_ALL=1` for all; the default sample is 1/9):
  - FSSM layout checks pass for all 26,503 containers, with no exceptions.
  - PS: **11,563/12,101 (95.6%)** translate. VS: **1,953/2,236 (87.3%)**; 95.7% of the 2,041 VS-stage
    shaders, the rest being 195 ES-stage VS.
  - All **13,516** emitted modules pass `spirv-val --target-env vulkan1.3`.
  - Top remaining gaps: `s_getpc_b64` inline constant data, `v_fmac_f16`, clip/cull exports beyond the
    signature (misc-vector layout), MSAA image dims, sample offsets.
- **GPU** (`tests/gpu_graphics.rs`, ignored/local, RTX 3050): a title fullscreen VS plus 24 title PS
  (all wave64, i.e. narrow mode), picked at test time by fixed criteria, are rendered through a real
  graphics pipeline with a D3D-flipped viewport. Every pixel is compared with the CPU interpreter
  (`interp::run_graphics_wave`, the same PS on VS-interpolated inputs):
  - **24/24 pass**; 75,776 components: 72,931 exact, 2,845 within tolerance, 0 mismatches.
  - Filtered taps carry NVIDIA's 8-bit bilinear-weight precision.
  - Test-data limits: synthetic constant buffers hold normal floats only, because integer dwords would
    be fp32 denormals with device-defined handling. Shaders that convert CB dwords from integer are
    therefore excluded.
  - A title fetch-shader VS draws a triangle from a real vertex buffer. Coverage and colour match the
    CPU raster on all 272 pixels.
- The compute regression (`tests/gpu.rs`) still matches on 59/59 runs.

### Mesh shaders (`MeshEXT`, VK_EXT_mesh_shader)
Facts first taken from the clean-room notes ([victory-reference.md](victory-reference.md) §C), then
checked over the whole archive (`tests/title_corpus.rs`, liveness over all programs):

- **Record.** Mesh containers (DXIL kind 13) have stage-table entry 8 (`+0x58`). The record has the
  usual code, flags and binding fields, LDS bytes at `r+0x4c`, output records in the VS param layout
  (`r+0x11c`, count `r+0x1dc`), and the launch block at `r+0x49c`: u16 lanes, u16 max vertices,
  u16 max primitives, u8 user SGPRs, u8 topology. All 9,282 programs are wave64 with 128 lanes,
  128/128 maxima and triangles. None has a per-primitive output (bit 7 of the param byte) or a
  `PSG1` chunk; output kinds are 6 (generic) and 7 (clip, via `pos1`).
- **Entry ABI** (merged NGG layout). Binding-record SGPR numbers count from `s8`; `s0..s7` are system
  SGPRs. Live at entry over the corpus: only `s3` (merged wave info, wave index in bits 24–27),
  `s16..s24` (user data) and `v5` (group id × lanes). Other VGPRs are dead at entry.
- **Protocol.** Lane n exports vertex n (`exp pos0/pos1/param*`) and primitive n (`exp prim`: three
  9-bit indices at bits 0/10/20, bit 31 = culled). One lane of wave 0 sends `s_sendmsg GS_ALLOC_REQ`
  with `m0 = vertices | primitives << 12`. Programs cull primitives that reference vertices past the
  count themselves.

**Translation** (`fssm::MeshProgram`, `translator::Stage::Mesh`, `spirv_gfx.rs` `mesh_setup` /
`mesh_export`):
- The workgroup runs like compute: wave64 as two lanes per invocation (64 invocations per 128-lane
  group, 32-wide subgroups), LDS as `Workgroup` memory, `SubgroupId` = console wave index.
- Entry writes `s3 = wave << 24` and `v5 = WorkgroupId.x × lanes`. Push-constant user word k is
  `s(8 + k)`. Bindings are rebased by 8 for the resource analysis and handed back to the host with
  the stored numbers, so the VS user slots (24 words) cover the 17 user SGPRs some programs use.
- `SetMeshOutputsEXT(max vertices, max primitives)` runs once at entry (it must dominate every output
  write, so the GS_ALLOC_REQ counts are not used), then each lane culls its own primitive slot and
  zeroes its indices. A slot no lane exports therefore never rasterises. `GS_ALLOC_REQ` is a no-op.
- Exports write `Position[tid]`, `ClipDistance/CullDistance[tid][k]`, per-vertex scalar arrays at
  `Location = OSG1 register`, `PrimitiveTriangleIndicesEXT[tid]` and `CullPrimitiveEXT[tid]`, where
  `tid` is wave × 64 + lane. The PS links to the MS output signature as it does to a VS.
- `s_barrier` inside a region that some waves skip (between `s_cbranch_execz` and its target, e.g.
  wave 0 around GS_ALLOC_REQ) is dropped; a Vulkan workgroup barrier must be reached by every
  invocation. Whole-group barriers stay.
- vkd3d-proton's VSPV import accepts the mesh stage (`MeshEXT`, `EMITS_TRIANGLES`, preferred
  subgroup size 32); d3d12_xs builds the pipeline through a pipeline-state stream (MS + PS). Mesh
  draws come from `DispatchMesh` (list slot 129) and single-argument `DISPATCH_MESH` signatures.

**Verification:**
- Corpus: **9,014/9,282 (97.1%)** mesh programs translate and all 9,014 pass
  `spirv-val --target-env vulkan1.3`. All 268 failures are `s_getpc_b64` inline constants.
- GPU (`tests/gpu_mesh.rs`, RTX 3050): a synthetic wave64 NGG program (assembled offline with
  `llvm-mc`) draws two quads from primitives exported by wave 0 half 0, wave 0 half 1 and wave 1,
  next to a bit-31-culled primitive and unexported slots. **1,024/1,024 pixels exact.** Every 97th
  title mesh program (92) builds a real mesh pipeline on the driver. Title programs are not executed
  there: they build unbounded V#s from root addresses and need real data.

- Title (boot `mw3`, 2026-11-28; menus driven by `VISPOT_INPUT_SCRIPT` through the legal terms):
  during world loading the title created **2,048+ slot-86 mesh PSOs** (MS + PS, 0/2/6 render
  targets) through this path and vkd3d-proton, with **no creation failure**. Loading did not finish
  within 20 minutes, so no `DispatchMesh` or mesh `ExecuteIndirect` was issued and mesh draws are not
  yet verified in the title. The title creates one `DISPATCH_MESH` signature with stride 12; the
  32-byte record spacing reported by the references matters only for `MaxCommandCount > 1`, and
  d3d12_xs logs that count on each mesh `ExecuteIndirect`.
- Slot-57 native PSOs whose VS block holds a mesh program are flagged as mesh (DXIL kind 13), and the
  digest index now covers mesh records (25,321 digests).

### Open (graphics)
- Mesh draws in the world (blocked on world loading); the `ExecuteIndirect` record stride for mesh
  signatures with more than one command.
- ES/GS pipelines are not translated yet. FSSM compute: 1,268/2,689 (47.2%, see §11); mesh
  programs: all 4,756 (§11).
- Not handled yet:
  - the misc-vector position export (RT index, viewport, point size);
  - stencil/coverage `mrtz`;
  - MSAA dims and sample offsets.
- Two interpretations stay unverified: the MODE round bits are approximated by round-to-nearest, and
  helper lanes count as active in `ballot(true)` at PS entry.
- Graphics descriptors need the host to write `{index, class}` words into image and sampler slots;
  `vkexec.c` writes zeros for images today.
- Xbox-native PSOs (device +0x218 compute, +0x1c8 graphics): see [native-pso.md](native-pso.md).

## 11. Title-compute ops, code-image tables, reachability decoding (2026-11-30)

**Why.** The Xid 109 hunt (story-loading.md §9) found title compute bound as placeholders; the
untranslated-instruction histogram of in-game runs was led by `s_bfm_b64`, `s_getpc_b64`,
`s_bitreplicate_b64_b32`, `v_permlane16_b32`, SDWA f16 ops and `global_load_dword`, plus a
translator panic and decode failures.

**Decode failures (fixed).** `Accc::from_parts` (in-game native PSOs) ended the program at the
*last* `s_endpgm` word of the code section; in 1,009 of the 2,689 title CS programs that word lies in
inline constant data after the program, so the data was decoded as code ("unknown VOP2 opcode").
Both front ends now decode by **reachability** (`fssm::reachable_insts`): runs from the entry,
following branches and `s_getpc_b64`-resolved long branches (`s_setpc_b64`), skipping data before,
between and after code runs. `from_parts` and graphics programs end at the reachable end.

**Panic (fixed).** `ds()` indexed `i.src[0]` for DS ops with no address operand (`ds_append`,
`ds_consume`): "index out of bounds", reported by the capi as "panic in translator" (16 per run).
Those two are implemented; other address-less DS ops are reported as unsupported.

**`s_getpc_b64`.** Two uses in title code: long branches (`s_getpc; s_sub_u32; s_subb_u32;
s_setpc`, resolved statically by the CFG, now emitted as no-ops) and **constant tables embedded in
the code** (`s_getpc; s_add_u32 K; s_addc_u32 0` -> `s_load`, MUBUF V# base, GLOBAL saddr).
`s_getpc_b64` returns `abi::CODE_VA_BASE (0xc0de_0000_0000) + code-image offset + 4`. A module
using it embeds its whole code image (FSSM code after the prologue, or the native code section) as
`Private` u32 constant arrays (chunks of 60,000 words: one SPIR-V instruction holds < 65,536).
Every memory load (`psb_load`) whose address lies in the 4 GiB window above `CODE_VA_BASE` reads
the image (0 past its end), never memory; other addresses load as before. Graphics programs keep
their trailing data (`translation_code` no longer cuts at the reachable end). The interpreter maps
the image at the same address and follows `s_setpc_b64` targets.

**New ops** (emitter `spirv.rs` and interpreter `interp.rs`, written independently from the ISA):
- SALU: `s_bfm_b64` (`((1 << S0[5:0]) - 1) << S1[5:0]`, 64-bit), `s_bitreplicate_b64_b32`,
  `s_absdiff_i32` (SCC = result != 0), `s_cmovk_i32`, `s_sext_i32_i8/i16`,
  `s_flbit_i32_b64/i64`, `s_flbit_i32`.
- `v_permlane16_b32` (same row) beside `v_permlanex16_b32` (other row): lane j reads nibble j of
  {S2,S1}; `op_sel[0]` = FI, `op_sel[1]` = BOUND_CTRL (inactive source -> 0 instead of no write).
  Rows never cross a 32-lane half, so wave64 emulation stays one subgroup shuffle per half.
- SDWA f16: the f16 binary ops take SDWA (source word selects, dst_sel / dst_unused through the
  existing SDWA helpers, omod and clamp); f16 unary maths `v_exp/log/sin/cos/floor/ceil/trunc/
  rndne/fract_f16`, `v_cvt_u16/i16_f16` (truncate, saturate, NaN -> 0), `v_cvt_f16_u16/i16`,
  `v_med3/min3/max3_f16`, in VOP1/VOP3/SDWA forms.
- GLOBAL/FLAT (FLAT treated as global): dword..x4, ubyte/sbyte/ushort/sshort loads, dword..x4,
  byte, short stores, 32-bit atomics incl. cmpswap; saddr + vaddr32 or vaddr64 addressing.
- `v_movrels/movreld/movrelsd_b32` (M0-relative VGPR index; outside the register file reads 0 /
  drops the write), `v_sub_co_u32`, `v_subrev_co_u32`, `v_pk_lshrrev/lshlrev_b16`,
  `v_pk_ashrrev_i16`, 16-bit integer compares (`v_cmp_*_i16/u16`).
- `ds_append`/`ds_consume` (one LDS atomic per wave at `M0[15:0] + offset` by the active-lane
  count, old value to every active lane), `ds_wrxchg_rtn_b32`, `ds_cmpst_rtn_b32` (DATA0 = compare,
  DATA1 = new), `buffer_atomic_cmpswap` (DATA0 = new, DATA1 = compare). The interpreter gained the
  LDS atomics the emitter already had.
- `EMITTER_REVISION` 2 (cached SPIR-V from revision 1 is a miss).

**Tests.** `tests/gpu_ops.rs`: 16 snippet cases assembled at test time by `llvm-mc -mcpu=gfx1030`
(+ `llvm-objcopy`), run in wave32 and wave64 with three seeds; checked against a Rust reference
from the ISA text (24,164 dwords), the interpreter vs the GPU (36,864 dwords, RTX 3050), and
`spirv-val`. Covers code tables via `s_load`, MUBUF and GLOBAL, a backward `s_setpc` loop,
permlane with partial EXEC and every FI/BC combination, SDWA preserve/pad/sext, and LDS atomics
under partial EXEC. Transcendental f16 results compare within 1 ulp (or both below 2^-12).

**Coverage (offline, `shaders.rpf` in memory; before -> after).**

| Corpus | Before | After |
|---|---|---|
| CS (FSSM, 2,689) | 1,073 (39.9%) | 1,268 (47.2%) |
| MS containers (3,094) | 3,005 (97.1%) | 3,094 (100%) |
| MS distinct programs (`mesh_audit`, 4,756) | 4,498 | 4,756 |
| PS (1,345) | 1,329 (98.8%) | 1,340 (99.6%) |
| VS (266) | 237 (89.1%) | 241 (90.6%) |
| CS decodable as the in-game native path | 1,680 | 2,689 |

All emitted modules pass `spirv-val --target-env vulkan1.3`. Remaining CS failures are dominated
by non-immediate samplers (~1,100), non-2D compute image ops (3D, `image_load_mip`,
`image_sample_c_lz`, `image_get_resinfo`) and `image_bvh_intersect_ray`.

## 12. Dynamic samplers, non-2D compute image ops (ABI 4, 2026-11-30)

**Why.** 1,421 of the 2,689 title CS programs were untranslated (placeholders: the first cutscene's
world stayed black). 90.5% of them read a non-immediate S#, 85.1% contain a non-2D image op, 4.5%
contain BVH intersection (counts over any position, `examples/title_cs_report.rs`).

**Where the S# comes from (title CS).** The programs have 12 user SGPRs; `s10` and `s11` carry **no
binding record**: `s10` is the bindless resource heap (32-byte slots, dynamic offsets; the host already
leaves it 0 = heap mirror base) and `s11` the **bindless sampler heap**, read with
`s_load_dwordx4 S#, s[k:k+1], 0x400 + 16·n` (S# 16 bytes apart, the console sampler stride; heap
slots 64…84 in practice). 993 programs fetch at a constant offset, 131 at a run-time one (incl. two
constant slots joined by a branch). The remaining "Unknown" S# (1,219 programs) were immediates built
with `s_brev_b32` (`0x92, 0xc00000, brev(40) = 0x1400_0000, 0`), which the resource analysis did not
fold.

**Analysis.** `resources.rs` folds `s_brev_b32`/`s_not_b32` of constants; joining descriptors fetched
from the same table at different offsets gives a run-time slot of that table (`DynDesc`) instead of
`Unknown`. `Report::sampler_tables()` = the table SGPRs of every table-origin S# (error if such a
table also feeds a T#/V#, or a non-sampler binding record names it).

**Binding model (ABI 4, compute; `abi.rs`).**
- A sampler-table SGPR holds a byte offset into the **sampler window**: push constants
  `sampler_window` (u64 @80) and its size (u32 @88); `PC_SIZE` 96. Slots are 16 bytes, dword 0 = slot
  index. The bindless heap SGPR gets 0; a `0x301` table gets `slot × 16`.
- S# fetches whose base is a sampler table read the window, bounded by its size (0 past the end).
- Sampling uses `sampler[S# dword 0]` (clamped to 2047, `NonUniform`) at **set 2 binding 0**
  (`sampler[2048]`), one VkSampler per heap slot. Immediate S# stay static samplers (set 1).
- The capi reports the heap SGPR as binding kind `VR2_BIND_SAMPLER_HEAP` (8, `root_param` ~0);
  `0x301` tables are `VR2_BIND_SAMPLER_TABLE` (7).

**Host (`vkexec.c`).** Sampler views get a VkSampler from their `D3D12_SAMPLER_DESC` (shared by
identical descs; filters, address modes, anisotropy, comparison, min/max reduction, LOD range,
nearest standard border colour). The shader-visible sampler heap is materialised on first use: a
16 B/slot upload mirror (static contents) and a set-2 descriptor set (update-after-bind, partially
bound; empty slots hold a default point/clamp sampler) kept current by `vkx_heap_slot`. Dispatch takes
the list's bound sampler heap (`SetDescriptorHeaps`), fills the sampler SGPRs and window, binds set 2.
Pipelines with a sampler heap use `{set 0, empty or static set 1, set 2}`. Pipelines without one are
unchanged apart from the 96-byte push-constant range.

**Non-2D compute image ops.** Compute sampling/gathers/queries the compute paths did not cover
(cube, 1D array, depth compare, gradients, bias, gather4, `image_get_resinfo`, `image_load_mip` on a
sampled view) go through the graphics image path (`mimg_gfx`): compute slots already hold
`{slot index, class}` (ABI 3), and samplers come from the compute model. Implicit-LOD sampling in
compute samples level 0 (no derivatives), as in vertex shaders. `image_get_resinfo` of a resolved UAV
queries the storage view (1 level). Compute 2D image atomics gained sub/or/and/xor/umin/umax/smin/
smax/swap.

**Tests.** Unit tests: the S# patterns above (heap join, `s_brev` immediate, cube, depth compare,
resinfo) in wave32/wave64 with `spirv-val`, and the shared-table rejection. `tests/gpu_sampler_heap.rs`:
a title-layout CS picks its S# per branch from heap slot 1 (point) or 2 (linear) through the sampler
window and samples a 2×1 texture on the GPU (RTX 3050: point → texel 1, linear → 0.30/0.70).

**Coverage (offline, `shaders.rpf` in memory, every container; before → after).**

| Corpus | Before | After |
|---|---|---|
| CS (FSSM, 2,689) | 1,268 (47.2%) | 2,599 (96.7%) |
| PS (12,101) | 12,057 (99.6%) | 12,057 (99.6%) |
| VS (2,236) | 2,041 (91.3%) | 2,041 (91.3%) |
| MS (9,282) | 9,282 (100%) | 9,282 (100%) |

All emitted modules pass `spirv-val --target-env vulkan1.3`. Of the 90 CS left: 64 (71.1%) contain
`image_bvh(64)_intersect_ray` (55 fail on it first; 53 have no other known blocker), 9 are partial
waves, the rest are single ops (`ds_bpermute_b32`, `v_add_f64`, `v_xnor_b32`, `v_add_nc_u16`,
non-2D image atomics) and one S# from an untracked source.

**Open.** The Wine e2e (`shims/d3d12_xs/tests/run.sh`) was not rerun for ABI 4 (the GPU was in use
by a title run). The CPU interpreter now models the compute descriptor-fetch ABI: sampler-window
fetches and the `PC_TABLE_BYTES` bound, covered CPU-only by `tests/gpu_sampler_heap.rs`
`sampler_heap_selects_samplers_on_the_cpu` and `tests/gpu_table_window.rs`
`table_window_fetches_past_the_window_read_zero_on_the_cpu`. Sampling follows `spirv.rs`
`compute_sampler`: only a compute S# with a `Table`/`DynamicTable` origin while the sampler window is
in use indexes the host's sampler heap (`host_default_sampler` for an empty slot); every other
non-immediate origin, including graphics ones, is `Unsupported` (`unresolved_sampler_is_unsupported_on_the_cpu`).
Graphics stages keep reading the table window (the tagged hybrid base is not modelled yet). Graphics sampler tables use 32-byte slot offsets in
the hybrid mirror while title ISA steps S# by 16 bytes; check whether graphics `0x301` tables need the
same 16-byte window (yes: section 13).

## 13. Raw-table copy extents and graphics samplers (ABI 5, 2026-11-30)

Two host-side descriptor bugs in `vkexec.c` graphics (VS/PS/MS), found while chasing an NVIDIA
hang (Xid 109).

**Raw descriptor tables were copied 256 bytes deep.** `raw_table` (and `cs_raw_table` for compute)
translated 8 × 32-byte slots of a title raw table into the mirror ring, and shaders read whatever
followed in the ring past that (stale V#/T# words, i.e. wrong addresses and loop counts). Title CS
55ab169b915b1436 fetches at +0x180 and 4e7588021fe867a8 a T# at +0x1e0. How far the code reaches,
per table user SGPR, over the whole corpus (`examples/table_extent_report.rs`: max of `byte offset
+ 4 * dwords` over every `s_load_dword*` from a table pointer; `Report::table_extents`):

| Stage | Programs | Recorded resource tables | > 256 B | > 1 KiB | Max | Dynamic offsets |
|---|---|---|---|---|---|---|
| VS | 2,041 | 3,551 | 1,541 | 1,100 | 0x1f10 | 0 |
| PS | 12,101 | 26,255 | 12,534 | 8,483 | 0x2090 | 0 |
| MS | 9,282 | 22,494 | 10,834 | 7,100 | 0x2070 | 0 |
| CS | 2,689 | 4,573 | 3,428 | 1,786 | 0x2030 | 0 |

So a fixed 1 KiB window would still be short for about a third of the tables. The translator
now reports the extent per SGPR (`GraphicsTranslation::table_extents`; C API `vr2_table_bytes`: 0
= no fetch, `UINT32_MAX` = run-time offset). The host keeps a per-root-parameter copy size (max over
the pipeline's stages; `pso_stream.h raw_table_slots`: 8..512 slots, run-time offset → 512, not
known → 32). It copies that many slots, as many as are readable (the longest readable prefix of at
least 8 slots, `raw_cpu_prefix`), and zero-fills the rest. Ring reservations are contiguous
(`at % (RING - 512)`). The rings grew from 2 MiB to 32 MiB per heap mirror (graphics and compute
each; ~9,000 copies at the corpus mean of ~3.6 KiB of recorded tables per program), and each wrap
logs the time since the previous one (`raw-table ring wrapped ... ms`). A wrap within a frame or
two would mean the GPU can still read overwritten copies.

**Graphics S# are 16 bytes apart and mostly come from an unrecorded bindless sampler heap.** The
corpus has no `0x301` (sampler table) binding records in any stage. Every table-sourced S# is read
from a user SGPR with no binding record (VS s19, PS s16, MS s24, CS s11: the bindless sampler
heap; 121 / 6,785 / 1,372 / 993 tables with constant offsets up to 0x440 / 0x530 / 0x440 / 0x550),
at 16-byte steps (179,114 sampler uses from tables: 124,159 at offset ≡ 16 mod 32, the rest ≡ 0).
Before this change the host left those SGPRs 0, so graphics read the S# dword 0 (the sampler-heap
index) from the *resource* mirror: a view's slot index or a V# address taken as a sampler index.
ABI 5:

- graphics modules report the sampler-heap SGPR as `VR2_BIND_SAMPLER_HEAP`; the host writes
  `0x8000_0000` (the tagged graphics sampler-window base);
- the graphics sampler mirror has 16-byte slots (dword 0 = slot index, as the compute window), and
  a `0x301` sampler table is `0x8000_0000 | slot * 16`; the window size push constant is `n * 16`.

No SPIR-V changes: the hybrid emitter already reads tagged tables through the sampler window. No
table in the corpus holds both S# and T#/V#.

**Tests.** `resources::table_extents_cover_the_furthest_fetch`; capi `reports_table_extents`
(native CS fetching a V# at +0x180 → 0x190); `tests/title_corpus.rs
title_graphics_sampler_heaps_and_table_extents` (24 VS/PS/MS each with a sampler heap: hybrid
translation reports the heap SGPR in host numbering, extents cover every consumed table
descriptor, `spirv-val` passes).

**Open.** Not run in the title (the GPU was in use by another run). Watch the log for `raw table
... slots readable` (copies cut short by unreadable title memory) and for ring wraps. Unrecorded
tables read only at run-time offsets and not as S# (PS s15, MS s23, VS s18, CS s10) still read the
resource window from base 0. That is right only if they index the bound shader-visible heap.

## 14. Sampler-heap compute and the story-loading corruption (ABI 6, 2026-11-30)

**Question.** With the sampler-heap compute programs enabled (ABI 4, section 12), title CPU data
was corrupted during story loading. Commit aeb5fc2 therefore keeps them as placeholders
(`VISPOT_CS_SAMPLER_HEAP=1` enables them). Can these programs make the GPU write where it must
not? Method: offline corpus analysis (`examples/sampler_heap_writes.rs`), the run logs in
`.cache/logs`, and GPU unit tests. The title was not run.

**What the 993 sampler-heap programs write.** Counts are per translated CS: 993 with a sampler
heap or sampler table, 1,606 without.
- **Every write goes through a recorded descriptor table at a constant offset.** 4,842 writes go
  through `s5` (root param 1) and 52 through `s4` (root param 0). The ops are
  `buffer_store_format_xyzw` (2,906), `image_store` (1,328), `buffer_atomic_add` (338),
  `buffer_atomic_umin` (312) and `buffer_store_dword` (10). Every buffer write uses `idxen`.
- **No other write path exists.** No write goes through `s10`/`s11`, through any unrecorded
  table, or through a root VA. None of the programs has a FLAT, global, scratch or scalar store.
  981 of them carry only the `FLAT_SCR` setup `s_setreg`s, which the emitter drops.
- **Every write is bounded by the V# it uses.** The emitter's range rule matches GFX10. Raw
  (`OOB_SELECT` 3) checks only the offset, not `index*stride`. Mesa's radv chooses STRUCTURED
  whenever the stride is non-zero for that reason (`radv_cmd_buffer.c`, "OOB_SELECT chooses the
  out-of-bounds check: 1 index >= NUM_RECORDS, 3 offset >= NUM_RECORDS").
- **Conclusion:** a sampler-heap program can only write outside the intended memory if the V# or
  T# in its `s4`/`s5` table is wrong. That table is filled by the same host paths every other
  program uses: heap mirror view V#s, and raw-table copies through `cs_raw_table`.

**Register layout of the heaps (ISA).**
- **12 user SGPRs:** the programs copy `s11` (the sampler heap) and then set `s11 = 0`, so
  `s[10:11]` = `{s10, 0}`. Both heaps are 32-bit pointers.
- **10 user SGPRs:** the heaps are `s8`/`s9`.
- **14 user SGPRs:** the heaps are `s12`/`s13`.
- **Index form:** bindless offsets are `index << 5` (`s_lshl_b32 s0, s7, 5`), with the index
  taken from `v_readfirstlane`. That matches the 32-byte mirror slots with `s10 = 0` (the mirror
  base).

**Defect A (fixed): a root V# fill overwrote the resource-heap SGPR.**
- The host writes a 4-dword root binding (kind 0x2/0x100, `dwords` 4, `VR2_BIND_ROOT_VSHARP`) as
  `pc[u..u+3] = {va lo, va hi, 0xffffffff, 0x31016fac}`.
- In 14 sampler-heap programs and 66 others, that span covers the unrecorded resource-heap SGPR.
  Example: title CS `0xc12c1a1` has 10 user SGPRs, a root binding at `s6` and the heap at `s8`.
- The host left `s8 = 0xffffffff`, so every bindless fetch read about 4 GiB past the compute
  mirror. That region holds other device allocations, including imported title memory, and the
  shader used those bytes as V#s and T#s.
- In 4 programs the span also covers the sampler heap. That case was already overwritten back to
  0, because the `VR2_BIND_SAMPLER_HEAP` record comes after the hardware records.
- None of these programs writes through a covered heap (0 writes), so this defect gives wrong
  reads and possible MMU faults, not stray writes.
- Open question: these programs use `s6`/`s7` as 32-bit values (a bit mask in `0xc12c1a1`, a
  multiplier in `0xc529792`), not as V# words. What the console loads for a 4-dword kind-2 root
  binding is still unverified.

**Defect B (fixed): compute table-window fetches had no bound.**
- The title's shader-visible CBV/SRV/UAV heap has 1,245,184 descriptors. Its backend shadow (and
  therefore the mirror) is capped at 1,000,000 (`SHADER_VISIBLE_MAX`).
- A bindless index at or above 1,000,000 read the raw-table ring after the heap slots, or memory
  past the mirror, as descriptors.

**ABI 6.**
- **Bounded window:** `PC_TABLE_BYTES` (u32 at byte 92) is the compute table window's size.
  Table-window fetches that would end past it read 0; a value of 0 means unbounded, as hosts
  before ABI 6 behave. `vkexec.c` writes `(n + RAW_RING_SLOTS) * 32`.
- **Resource-heap binding:** an unrecorded user SGPR that is the base of run-time-offset fetches,
  and is not a sampler table, is reported as `VR2_BIND_RESOURCE_HEAP` (9) after every other
  binding (`Report::resource_heaps`). The host writes 0 there, so the heap base wins over any
  root V# span that covers it.
- **Record limit unchanged:** 30 translated programs would cross the host's 32-record limit with
  that extra record. The host therefore keeps the 32-record limit for hardware and sampler
  records and allows up to 8 resource-heap records on top. The set of translated programs does
  not change.
- **CB-peek fix:** the `VISPOT_CB_PEEK` diagnostic no longer indexes `s->table[]` with a heap
  record's `root_param` (`~0`).
- **Tests:**
  - capi `reports_resource_heap_after_root_vsharp`: the `0xc12c1a1` layout reports
    `[(ROOT_VSHARP, s6), (RESOURCE_HEAP, s8)]`.
  - GPU `table_window_fetches_are_bounded`: a 10-SGPR title-layout CS reads its V# through `s8`.
    The heap base gives the value, a missing bound gives the old behaviour, and `s8 = 0xffffffff`,
    an offset past the window, or a V# straddling the window end each read 0.

**Run logs (`.cache/logs`, same title, translator ABI from each log).** "Sampler-heap CS ran" means
the log has a `sampler mirror for heap` line.

| Run | ABI | Sampler-heap CS ran | Device lost | First CPU fault |
|---|---|---|---|---|
| pt1 | 3 | no (not yet translated) | no | `0x144DBD74D`, no-slot context index (crash 2, story-loading.md §11) |
| bis1, allm1 | 3 | no | allm1 yes | none |
| all3 | 5 | yes | yes | none |
| all6, all7, all8 | 5 | yes | no | title data: write 0 / read -1 / crash 2 |
| str1 | 5 | yes | no | read -1 at `game+0x4a9d16` (`rax=0x7fffffff7fffffff`; objects in the onion heap and at `0x7ff0…`, xmem physical) |
| bis2 | 4 | yes | yes | ntdll heap code under `xmem.dll`, after the device loss |
| bis3, all9 | 4 / 5 | no (disabled) | yes | title hang watchdog (`game+0x23cf683`, write 0) |

- **Correlation:** the corruption crashes correlate with the sampler-heap programs running.
- **Not unique:** pt1, which ran before ABI 4, had the same crash-2 signature without them.
- **Device losses:** these happen with and without the programs.

The sampler-heap programs add about 4,900 write instructions (into title-placed UAVs) to what runs. That
points at the memory model, not at the translation: the story-loading.md §11 candidates (stale
chunk placements after `XMemMapPhysicalPagesScatter`, `XCRDAPI` captured page frames). Any extra
GPU writer makes those failures more likely.

**Also seen (open).**
- An older trace (`raw slot … V#0 0x3f800000 -> bda …`) shows `cs_raw_table` / `raw_table`
  treating float data in a raw table (`0x3f800000` = 1.0f, `0x33fe0000`) as V# bases.
- They import the title onion-heap memory at those "addresses" (`translate_any_alias` →
  `mem_resource_at`) and rewrite the data words that the shader then reads as constants.

**Status.** The root cause of the CPU-side corruption is **not** found in the translator or the
compute binding. Defects A and B are fixed, but neither can cause a stray write. The sampler-heap
programs therefore stay placeholders by default (`VISPOT_CS_SAMPLER_HEAP=1` enables them).

**Next checks (title run):**
- run with `VISPOT_CS_SAMPLER_HEAP=1` on ABI 6 together with 2c53a55 (xmem keeps mapped pages);
- add `VISPOT_XMEM_ALIAS_LOG=1`, to see whether the crashes follow the physical-page reuse rather
  than the programs;
- log the V#s that `cs_raw_table` translates for root params 0 and 1 of these programs.

## 15. Xid 109 victims: statistics, dispatch times, unbounded table-window fetches (ABI 6, 2026-11-30)

**Question.** Xid 109 (`CTX SWITCH TIMEOUT`) at the first story cutscene lands on a different
translated compute program each run. Hypothesis under test: the victims run very long and/or carry
large per-thread local memory, so the context cannot be switched out when another context (the
compositor) needs the GPU. Offline only (RTX 3050 6 GB Laptop, driver 615.78.08, run lock held);
victims are the `VISPOT_PSO_DUMP` prefixes in `.cache/pso-dump/` (`890dc...` was never dumped and
is not covered).

**Tools.** `examples/pipeline_stats.rs` (VK_KHR_pipeline_executable_properties per module) and
`examples/dispatch_time.rs` (one dispatch at the in-game group count, GPU timestamps, synthetic
bindings: every table-window slot a raw V# of a 64 MiB zero-filled buffer, root CBVs at that
buffer, `--fill` / `--cb` for other inputs, every bindless image a null descriptor). The emitter
gained a diagnostic hook, `spirv::with_cs_trip_bound`, so a program is timed under several small
dispatch-loop bounds: a loop that ends by itself takes the same time under every bound, a runaway
takes time proportional to it. No dispatch ever gets near a watchdog.

### 14.1 Driver statistics

NVIDIA reports `Local Memory Size` as UINT64 with a constant `0x10` in the high 32 bits; the low 32
bits are bytes per thread (synthetic modules: a dynamically indexed `uint[512]` reads
`0x10_0000_0800` = 2048 B, `uint[4096]` 16384 B, `uint[64]` 0 (promoted to registers), an empty
shader `0x10_0000_0000`). The earlier `68719476736` for every module was that high word.

| Module | Role | Registers | Local B | Shared B | ISA loops | Shape |
|---|---|---|---|---|---|---|
| 57a131cef0ee524b | victim (FSR) | 254 | 0 | 0 | 1 (grid-stride clear) | wave32, 16 KB straight-line block |
| 4e7588021fe867a8 | victim | 128 | 0 | 5248 | 1 | wave64, 4x4x4 |
| 4690a632f47c5160 | victim | 119 | 0 | 0 | **none** | wave32 |
| 55ab169b915b1436 | victim | 108 | 0 | 512 | 4 | wave64, 64 threads |
| ac4edcf842cc35be | victim | 64 | 0 | 0 | 5 | wave64, 1024 threads |
| fdbf54283659a0bd | victim | 64 | 0 | 0 | **none** | wave64, 64 threads |
| 19b0f29ba700f7d9 | non-victim | 48 | 0 | 0 | none | |
| f85cd3a737249606 | non-victim (FSR) | 42 | 0 | 0 | none | |

400 random current (`abi5-e4`) title compute modules from `.cache/shaders` (of 1,537): registers
median 85, p75 141, p90 210; 34 % use >= 128, 10 % >= 200, 6 % (22) >= 250. Local memory is
non-zero in 3 of 400 (32, 32, 80 B). **No victim uses local memory, and their register counts are
ordinary.** The Function-storage register file (median 179 `OpVariable`s), the pc-switch dispatch
loop and the wave64 halves are all promoted to registers by the driver; they cost registers, not
local memory.

### 14.2 Dispatch times at in-game sizes

Zero-filled inputs, median of 5, bounds 64 .. 16384 trips per invocation:

| Module | Groups | GPU time | Bound-dependent? |
|---|---|---|---|
| fdbf54283659a0bd | 8x1x1 | 0.003 ms | no |
| 4690a632f47c5160 | 44x1x1 | 0.006 ms | no |
| ac4edcf842cc35be | 1x1x1 | 0.006 ms | no |
| 55ab169b915b1436 | 1x1x1 | 0.006 ms | no |
| 4e7588021fe867a8 | 16x16x8 | 0.060 ms | no |
| f85cd3a737249606 | 47x1x1 | 0.005 ms | no |
| 19b0f29ba700f7d9 | 16x16x8 | 0.010 ms | no |
| 57a131cef0ee524b, CB `[0x50]=480, [0x54]=270` | 15x270x1 | 0.724 ms (also at the title's 2^26 bound) | no |
| 57a131cef0ee524b, CB zero | 15x270x1 | 0.245 ms @64 ... 52.7 ms @16384 | **yes, linear**: ~216 s at 2^26 |

With sane inputs every victim finishes in microseconds (57a131 in 0.7 ms). Only 57a131 with the
zero root CBV of story-loading.md §9-10 runs away (zero grid stride).

**Garbage inputs** (`--fill` of the whole data buffer, i.e. CBs and buffer contents): with `1` all
stay fast. With `0x3f800000` (1.0f), `0xffff` or `0xffffffff` some loops run to the bound: 55ab
(~2.7-3.6 ms @16384, ~11-15 s extrapolated to 2^26), ac4edc (3.9 ms @16384, ~16 s), and, after the
fix below, 4e7588 (185 ms @16384, ~12.6 min). Before the fix, 4e7588 and **4690a (loop-free)**
with 1.0f inputs never completed: the 20 s fence wait timed out, the GPU stayed at 100 % for 9
minutes, and killing the process recovered it without an Xid (no other context wanted the GPU).

### 14.3 Long dispatches are preemptible

57a131 with a zero CB under bound 2^20 is one 3.65 s dispatch. Run alone and next to a second
process submitting tiny dispatches back to back: no Xid, no device loss, and the second process's
submit-to-fence time peaked at 142 ms (1.6 ms baseline). The driver time-slices a long-running,
progressing compute dispatch. A load from an unmapped device address is different: it never
completes, the context cannot be saved, and NVRM reports Xid 109 as soon as another context needs
the GPU (story-loading.md §9; here: 9 min of a wedged GPU with nothing else to schedule).

### 14.4 Conclusion

The hypothesis does not hold as stated: no victim has local memory, register use is typical, the
victims run in microseconds with sane data, and a multi-second compute dispatch is preempted
without Xid 109. What does produce Xid 109 is GPU work that **never completes**: a load from an
unmapped address. The victims are victims of their *inputs*: with zero or garbage data (a CB not
yet written, a stale table entry, an offset read from the wrong memory) they either loop until the
2^26-trip bound (seconds to minutes; preemptible, but a title-level stall) or, through a run-time
descriptor offset, read far outside the descriptor window and wedge the GPU.

**Cause in the emitted SPIR-V.** Compute descriptor fetches (`s_load_dword*` from a 32-bit table
pointer, `Origin::Table`/`DynamicTable`) read `table_window + table_ptr + offset` **with no
bound** (`spirv.rs` `smem`, non-hybrid path). Sampler-window and graphics (hybrid) fetches were
already bounded. 4e7588 and 4690a fetch from user SGPR 6 at a run-time offset; any garbage offset
above the mirror (heap slots + 32 MiB raw ring) is an unmapped address.

### 14.5 Fix: bounded compute table window (ABI 6)

- `abi.rs`: `TRANSLATOR_ABI` 6; compute push constant `PC_TABLE_BYTES` (u32 at byte 92, which was
  padding) = table-window size in bytes.
- `spirv.rs`: compute modules load it and bound every descriptor-table fetch the way the sampler
  window does: a dword whose end is past the window reads 0, in 64-bit arithmetic (a 32-bit
  table pointer plus offset cannot wrap back into range). In-range fetches are unchanged (lossless).
- `vkexec.c`: writes `(heap->n + RAW_RING_SLOTS) * SLOT`, the size of the compute mirror it binds
  (heap slots plus the raw-table ring). `VR2_ABI` 6, so a stale `vispot_rdna2.dll` is refused.
- Test: `tests/gpu_table_window.rs` (a title-layout program fetching two dwords at a run-time
  SGPR offset from a 64-byte window: in range, straddling the end, `0x3f800000`, `0xfffffffc` →
  window words, `[last, 0]`, zeros, zeros). `tests/gpu.rs` and `gpu_sampler_heap.rs` hosts pass
  the size.

After the fix, the same 1.0f inputs: 4690a 0.013 ms (was: never completed), 4e7588 completes (and
shows its data-dependent loop instead).

### 14.6 Recommendations

1. **Run the title with ABI 6** (rebuild `vispot_rdna2.dll` + `d3d12_xs.dll`) and `VISPOT_GPU_CRUMBS=1`.
   If Xid 109 persists, the remaining never-completing loads are the other unbounded address
   sources in compute: 64-bit pointers in SGPR pairs that are not descriptor tables (root
   VAs, pointers loaded from memory), `global_*` VGPR addresses, and V# whose base comes from a
   stale but in-window slot. Only the host can validate those (root VA translation, zeroed
   unwritten slots: a null V# has `num_records` 0 and reads 0).
2. **Runaway loops are a symptom of bad inputs**, not of slow shaders. 57a131's zero CB is the
   known case (story-loading.md §10). The 2^26-trip compute bound keeps them finite but lets one
   dispatch run seconds to minutes (57a131: ~216 s; 4e7588 with garbage: ~12.6 min). A tighter
   bound is not lossless in general; keep it, and treat a dispatch that reaches it as an input bug
   (a GPU-side "bound reached" crumb would name the program).
3. Register pressure (22/400 modules at >= 250 registers) is a performance topic, not a hang cause:
   the Function-variable register file is fully promoted (0 local memory) and no victim spills.

## 16. Typed and sub-dword buffer accesses (ABI 7, 2026-12-01)

`buffer_*_format_*` now convert per the V# FORMAT and DST_SEL. Sub-dword MUBUF ops (`ubyte`,
`sshort`, `*_d16*`, `store_byte/short`) access exactly their bytes at any address. Hosts write
typed buffer views as console V#s (stride, element count, format). Before this, all of these were
raw dword accesses with stride 0: garbage loop counts and the Xid 109 hangs at the first story
cutscene. Root-cause analysis, runs and tests: story-loading.md §12.

Typed load and store bodies are SPIR-V helper functions, one per module and called once per
access. Inlined, two title programs exceeded the 4,194,303 id bound (title_corpus spirv-val).

**Loop diagnostics** (`abi::PC_DIAG`, emitter revision 7). The compute push-constant `va_map` u64
(reserved since ABI 1) is now an optional record address. The first invocation that reaches 2^16
dispatch-loop trips writes its block, trip count and s0..s103. This named the 4e7588 bound
(`s26` = 705.0f) in one run (story-loading.md §12.4).

## 17. ISA conformance: census and spec-driven tests (emitter revision 8, 2026-12-01)

Section 16's typed-buffer bug stayed hidden because the per-opcode tests covered only instruction
patterns already seen in title shaders. This tranche adds tests derived from the ISA reference,
so that semantic gaps fail a test before they hang the GPU.

**Files.**
- `tests/isa_census.rs` (no tools, no game data): every opcode in the decoder tables, taken from
  the synthetic vectors (plus canonical DS encodings built in the test), run alone through
  `spirv::emit` and `interp::run`. It fails on a panic, or when the emitter accepts an
  instruction that the interpreter rejects (or the reverse). Such an instruction cannot be
  checked three ways. `VISPOT_CENSUS_OUT=<file>` writes the per-mnemonic table.
- `tests/isa_conformance.rs`: 64 cases, wave32 and wave64, 3 seeds, edge-value pools. Each
  reference is written from the ISA text in the test, not from crate code. Each case is checked
  reference vs interpreter, and interpreter vs translated SPIR-V on the GPU.
  - Where the ISA leaves a result open, the reference is `None` and only the interpreter and
    the GPU are compared.
  - Driver-defined GPU differences are counted per case (`gpu_known`), not failed.
- `tests/ops_harness/mod.rs`: the `gpu_ops.rs` harness, shared. It adds the `F32{ulps, abs}`
  check, value pools, interpreter FTZ, `WAVESIZE`, `VISPOT_OPS_CPU_ONLY` and
  `VISPOT_OPS_MAX_FAILURES`.
- `examples/conformance_usage.rs`: how many title programs use each corrected form (counts only).

**Census** (gfx1030; the same in wave32 and wave64). 1,097 mnemonics: 638 accepted by both sides,
14 refused by the front end (branches and PC writes out of context), 24 without a vector (image
atomics and `*_pck`, and gfx10.3's absent `v_mad/mac_f32`). Accepted by both, per encoding:

| SOP1 | SOP2 | SOPK | SOPC | SOPP | SMEM | VOP1 | VOP2 | VOP3 | VOP3P | VOPC | DS | MUBUF | MTBUF | FLAT/GLOBAL |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 32/65 | 48/51 | 23/27 | 18/18 | 14/36 | 10/16 | 51/79 | 39/44 | 74/122 | 14/29 | 144/186 | 54/123 | 51/74 | 16/16 | 50/132 |

Rejected by both sides (fail closed; the census lists every one):
- f64 ALU and compares;
- `v_div_scale/fmas/fixup`, `v_frexp_*`, the `v_sad_u8/msad/qsad` family, 16-bit `v_*_i16/u16`
  min/max/mad;
- `s_bfe_*64`, `s_mul_hi_i32`, `s_cmov_b32`, `s_ff0`, `s_bcnt0`, `s_quadmask`, `s_movrel*`, the
  `nand/nor/xnor/orn*/andn1` saveexec forms;
- 64-bit and float LDS/buffer/global atomics, `ds_permute/bpermute`, `addtid` ops, scratch.

MIMG shows 0/75 only because the census context has no image or sampler binding. Images are
covered by `gpu.rs` and `gpu_graphics.rs`; the interpreter models table-resolved 2D images only.

**Coverage** (`isa_conformance.rs` + `gpu_ops.rs`). ✓ = checked against an ISA reference, on
the CPU and on the GPU; – = not applicable.

| Instructions | Edge values | Modifiers | SCC/VCC/carry | EXEC, inactive lanes | Range/OOB | Formats |
|---|---|---|---|---|---|---|
| SOP2 add/sub/addc/subb/absdiff/mul/min/max/lshlN_add | ✓ signed/unsigned overflow | – | ✓ SCC in and out | – | – | – |
| SOP2/SOP1 bitwise, shifts (amount ≥ 32/64), bfe/bfm, pack, bitset, not/brev/bcnt/ff1/flbit/sext/abs/wqm | ✓ | – | ✓ | – | – | – |
| SOPC/SOPK compares, bitcmp b32/b64, cmp u64; cmpk imm zero/sign extension; movk/addk/mulk/cmovk | ✓ | – | ✓ | – | – | – |
| saveexec/wrexec (and, andn2, xor, andn2_wrexec) | ✓ | – | ✓ SCC | ✓ | – | – |
| VALU int add/sub/co/co_ci | ✓ | ✓ clamp | ✓ carry in/out | ✓ | – | – |
| VALU int mul (lo/hi, u24/i24, mad u16/i16 op_sel) | ✓ | ✓ op_sel | – | – | – | – |
| VALU shifts b16/b32/b64, bitfields, perm, align, bcnt/ffb*, min/max/med3, sad, pk sat | ✓ | – | – | – | – | – |
| VOPC int (i16/i32/u32/i64/u64, f/t) | ✓ | – | ✓ VCC/SGPR mask | ✓ inactive bits 0, cmpx | – | – |
| VALU f32 add/sub/mul/fma/fmac/fmaak/fmamk/mul_legacy/min/max/min3/max3/med3/ldexp | ✓ NaN/Inf/±0/denormal (FTZ) | ✓ abs/neg/clamp/omod | – | – | – | – |
| VALU f32 floor/ceil/trunc/rndne/fract, rcp/rsq/sqrt/exp/log/sin/cos | ✓ | – | – | – | – | – |
| f32↔int/f16 conversions, pkrtz, pknorm, ubyte0-3 | ✓ saturation, NaN | – | – | – | – | – |
| VOPC f32 (all 14 predicates), class | ✓ NaN, ±0, FTZ | – | ✓ | – | – | – |
| f16 add/mul/fma/max, pk_add/pk_mul (op_sel), cvt f16↔f32 (SDWA) | ✓ denormals kept | ✓ clamp, op_sel, SDWA | – | – | – | – |
| DPP16 (shl/shr/ror/mirror/quad_perm), permlane16/x16 | – | ✓ bound_ctrl, fi, row/bank mask | – | ✓ | – | – |
| readlane/readfirstlane/writelane, mbcnt, cndmask | – | – | ✓ | ✓ | – | – |
| Branches: execz/vccz/scc loops, if/else, s_cmp_eq_u64 on lane masks | – | – | ✓ | ✓ wave64 upper lanes | – | – |
| MUBUF dword/x2/x3/x4, ubyte | – | ✓ offen/idxen/soffset/imm | – | – | ✓ OOB_SELECT 0/1/2/3, per dword, stores dropped | – |
| MUBUF/MTBUF typed and sub-dword (§16) | – | ✓ DST_SEL, d16/d16_hi | – | – | ✓ | ✓ 8/16/32, SNORM/USCALED/SSCALED/SINT/FLOAT, 10_10_10_2, defaults |
| SMEM s_buffer_load | – | ✓ imm/stride | – | – | ✓ range, stride | – |
| GLOBAL loads/stores (x3), saddr/vaddr/negative offset, atomics | – | ✓ | – | – | – | – |
| DS read/write/read2/write2/b128, add_rtn, cmpst | – | ✓ offsets, units | – | – | ✓ past LDS_SIZE: 0 / dropped | – |

**Findings and fixes** (each covered by a conformance case; corpus counts are over 26,503 title
programs from `conformance_usage`):

| # | Finding | Side | Title impact | Fix |
|---|---|---|---|---|
| 1 | `s_cmp_eq_u64`/`s_cmp_lg_u64` compared only the low dword | emitter + interpreter | **220 programs, 1,202 instructions**, all wave64 `s_cmp_eq_u64 s[..], 0` (is a lane mask empty?). A mask with active lanes only in 32..63 counted as empty, so the branch went the wrong way for those lanes. | both dwords |
| 2 | VOP3 `clamp` on unsigned integer add/sub ignored (ISA: saturate) | both | 0 programs | saturate |
| 3 | `v_cvt_pkrtz_f16_f32` rounded to nearest (ISA: toward zero). Finite values ≥ 65520 gave +Inf, not 65504. A first fix by f16 round trip was folded away by the NVIDIA driver, so the emitter now truncates in integer arithmetic. | both | 10,500 programs, 53,914 instructions: results differ by ≤ 1 ulp toward zero, and HDR overflow no longer becomes Inf | integer RTZ |
| 4 | DPP16 `bank_mask` bank = lane & 3 (ISA: bank k = lanes 4k..4k+3 of a row) | both | 0 programs (4,296 use DPP16, all masks 0xf) | lane bits 3:2 |
| 5 | `v_cvt_pknorm_i16_f32(NaN)` = 0x8001 (NClamp gives -1; ISA: 0) | emitter | not counted | NaN → 0 |
| 6 | 10 instructions panicked instead of returning `Unsupported`: `s_dcache_inv`, `s_gl1_inv`, `s_memtime`, `s_memrealtime`, `s_atc_probe*`, `buffer_gl0/gl1_inv`, `ds_write_addtid_b32`, `s_version` | both | none (a panic would abort translation) | `Unsupported`; `s_version` is a no-op |
| 7 | The interpreter rejected ops the emitter translates: `s_lshl/lshr/ashr_64`, `s_pack_*`, `s_bitcmp*` (used by 4e7588, story-loading §12.4), SOPK `s_waitcnt_*`, `s_endpgm_saved`, `v_mad_u32_u16/i32_i16`. The emitter rejected f16 `f/o/u/tru` compares that the interpreter accepted. | interpreter, emitter | interpreter checks were impossible | implemented from the ISA |
| 8 | Interpreter only: `v_ldexp_f32` gave NaN for Inf or 0 with a huge exponent; clamp passed NaN (the emitter and title DX10_CLAMP give 0) and -0; `v_cmp_class_f64` tested the low dword as f32 | interpreter | – | fixed; class_f64 rejected |

Emitted SPIR-V changes for #1, #3, #4 and #5, so `EMITTER_REVISION` is 8 (cache keys change).
The translator ABI is unchanged.

**Ambiguous** (not specified by the ISA text used here; only interpreter vs GPU is compared, or
the lane is skipped):
- `s_bfe` widths ≥ 32; `v_bfe` with offset + width > 32;
- SCC of `s_lshlN_add_u32` when bits shift out;
- sign of zero results: min/max of ±0, `v_mul_legacy` 0·x, `v_fract`;
- `v_fract` of tiny negative inputs: 1.0, or 0x3f7fffff on hardware?
- omod applied to a denormal intermediate;
- `v_med3_f32` with NaN;
- normalized-pack ties;
- f16-op upper halves (only the low half is checked);
- DPP8 with inactive sources;
- raw buffers with `idxen` and stride (OOB_SELECT 3);
- untyped access through a V# whose FORMAT is INVALID (0).

AMD buffer format names list fields from the MSB: `2_10_10_10` is DXGI R10G10B10A2, and in
`10_10_10_2` x is the 2-bit field at bit 0 (Mesa ac_formats agrees). The `abi.rs` table follows
that convention.

**Known GPU divergence (not fixed).** The emitter implements FLOAT_MODE fp32 flush with the
`DenormFlushToZero` execution mode. On the RTX 3050 the driver flushes the inputs of arithmetic
and compares, but not the inputs of floor/ceil/trunc/rndne/fract, min/max/min3/max3/med3,
float→int conversions or ldexp. For example, `v_floor_f32(-denormal)` is -1 on the GPU and -0 on
RDNA2. 152 of 147,456 compared dwords. The fix would be an explicit input flush (3 integer ops
per source) on those ops in every title program. That is a large emitted-code change for
denormal inputs only, so it is left open.

**Not covered yet.** Image ops by property class, VINTRP and exports (`gpu_graphics.rs`), DS
atomics other than add/cmpst, f16 transcendentals, SDWA integer forms, `s_setreg` mode effects
(rounding/denorm modes are fixed at the title's 0xc0), and wave64 programs that use both halves'
VCC from VOP3b in one instruction.

**Results.** `isa_conformance`: 384 runs, 146,186 dwords match the references, and 147,456
dwords match CPU vs GPU (RTX 3050, wave32 and wave64), with 152 known divergences.
`gpu_ops`: unchanged, passing.

### Handoff (2026-12-01, branch `t3/isa-conformance`)

- **Covered by spec-driven tests** (`tests/isa_conformance.rs`, 64 cases; plus `gpu_ops.rs`):
  - SALU: SOP1, SOP2, SOPC, SOPK, saveexec/wrexec, 64-bit ops;
  - VALU int: add/sub/carry/clamp, mul, shifts, bitfields, min/max/med3, VOPC;
  - VALU f32: arithmetic, modifiers, rounding, transcendentals, conversions, compares/class;
  - f16 and packed f16;
  - DPP16, lane ops, EXEC-driven control flow;
  - MUBUF raw/structured OOB, MTBUF formats, SMEM ranges, GLOBAL, LDS.
  - Census of all opcodes: `tests/isa_census.rs`. Coverage table and findings: §17 above.
- **Passing on the GPU** (RTX 3050, wave32 and wave64):
  - `isa_conformance::isa_conformance_reference_interpreter_gpu`, with 152 known FTZ divergences;
  - `gpu_ops::new_ops_match_reference_interpreter_and_gpu`;
  - `gpu_ops::loop_diagnostic_record_on_gpu`.
  - `isa_census`, lib tests, clippy and fmt also pass.
  - **Unverified:** the full `cargo test --workspace -- --include-ignored` run (title corpus,
    graphics, mesh, differential) was still running at handoff.
- **Translator bugs found** (§17 table), all **fixed** in emitter revision 8:
  - `s_cmp_eq/lg_u64` compared only the low dword (220 wave64 title programs);
  - VOP3 integer `clamp` was ignored;
  - `v_cvt_pkrtz` rounded to nearest, not toward zero (10,500 programs);
  - DPP `bank_mask` used the wrong lanes;
  - `pknorm_i16(NaN)` gave -32767, not 0;
  - 10 instructions panicked instead of returning `Unsupported`;
  - interpreter gaps and errors (see §17).
  - **Not fixed (open):** the GPU does not flush denormal inputs of floor/ceil/fract/min/max/
    med3/float→int/ldexp under `DenormFlushToZero`.
- **Next steps:**
  1. Run `flock -w 3600 .cache/run/run.lock cargo test --workspace -- --include-ignored`,
     confirm it passes (title_corpus spirv-val with revision 8), then drop "WIP" from the
     commit notes.
  2. Rebuild `vispot_rdna2.dll` and re-run the story cutscene. The `s_cmp_eq_u64` fix changes
     branch direction in 220 wave64 programs: check whether eb53b2 or other Xid 109 victims are
     among them (`examples/conformance_usage.rs`, extended to print program ids).
  3. Extend the conformance suite to images (sample/load/store per dim and format), DS atomics
     beyond add/cmpst, SDWA integer forms and DPP8 with inactive lanes. Decide on an explicit
     denormal input flush for the FTZ-divergent ops (§17).

## Handoff: access classes (2026-12-01, branch `t3/hang-guards`)

**State.** No code was written. The branch is `origin/t3/aa2a-bound` (e5d126e: ABI 8, emitter rev
12, the root-descriptor bound for inline V#s) plus this note. The plan changed mid-task: the
masking guards (raw-address table, per-dispatch loop budget) were **dropped**, by owner decision.
No sweep has run, so there is **no class table yet**.

**Decisions.**
- Fix each class of unbounded access correctly in the translator, with the right base and the
  real size. Do not mask the access.
- An address check exists only as a detector (`VISPOT_ADDR_CHECK=1`, a diagnostic run). It logs
  shader id, instruction offset and address. Any masking is an explicit opt-in, default OFF.
- No general loop-abort budget. Loop stalls come from garbage inputs.
- Base on t3/aa2a-bound and reuse its `Report::root_bounds` (`RootBound`).

**What the code survey found.** This is where the sweep has to mirror the emitter.
- **One funnel.** Every device access in the emitter goes through `spirv.rs` `psb_load` /
  `psb_load_raw` / `psb_store`, or an inline `ConvertUToPtr` for atomics: typed-store
  AND/OR, FLAT atomics, MUBUF atomics, the loop-diag record. A detector belongs there, keyed by
  instruction offset.
- **Bounded today (no fix needed):**
  - SMEM `s_load` in `fe.resources.fetches` (`window_fetch`: table window, `PC_TABLE_BYTES`);
  - `sampler_fetch`;
  - FLAT loads in `window_fetch` (`flat_table_load`);
  - MUBUF / `s_buffer_load` listed in `root_bounds` (root size in user word u+2);
  - code-image reads (`code_table`).
- **Candidate unbounded classes, by emitter path:**
  1. SMEM `s_load` from a raw SGPR pair (not a fetch). The hybrid path only checks
     base != 0.
  2. FLAT/GLOBAL load, store or atomic through a raw VGPR/`saddr` pair.
  3. MUBUF/MTBUF/`s_buffer_load` whose V# is `Origin::Unknown`, or is `Table` with
     num_records patched (`modified`; `origin_of` has no per-word info).
  4. A `RootVa` V# without a 4-SGPR root binding (2-dword root CBV: the inline
     `s_mov -1` num_records).
  5. The vkd3d-lowering path (`spirv_vkd3d.rs`): word 2 of a raw root parameter is a constant
     (65536 / u32::MAX), so its V#s stay unbounded (story-loading 12.14).
- **Provenance a per-access sweep needs, not in `Report` today:**
  - the `Sv` of each of the four V# words (to tell a patched num_records from a patched
    stride/OOB);
  - for raw pairs, what wrote the address: user root VA, table + index, loaded from
    (SMEM / buffer / FLAT load of which class), constant, inline-built.
  - `examples/smem_pointer_report.rs` approximates writers by the last writer in program order
    (no CFG). It is a starting point, not a classifier.
- **07e8dcfdd420edb4** (frame 9,534 stall, story-loading 12.14) had **no** loop-diag record, so
  no dispatch loop reached 2^16 trips. That does not fit "long loop" (class B) alone. Check it
  for class A first: `VISPOT_PSO_DUMP=07e8dcfdd420edb4`, then `examples/cs_dump.rs` and the sweep.

**Next 3 steps.**
1. Add `examples/access_classes.rs` (or a `resources::unbounded_accesses(fe)` library function
   plus a thin example). It covers every memory instruction of every stage in `shaders.rpf`
   (in memory), `.cache/pso-dump` and the FFX DLL. It marks each access bounded or unbounded
   using the rules above, and classifies the unbounded ones by provenance. Output: counts,
   program counts and 2-3 example sites per class (small text). Push the class table here before
   any fix.
2. Fix the largest class first in resources.rs + spirv.rs + interp.rs with the real size
   (host-provided where needed; bump ABI / `EMITTER_REVISION`). Add one GPU test per class in
   the style of `tests/gpu_root_bound.rs`.
3. Add the `VISPOT_ADDR_CHECK=1` detector at the `psb_*` funnel, backed by a host range table
   from memory.c. Then run the differential corpus test (GPU vs `interp.rs`, synthetic inputs,
   time limit) to find classes the sweep misses.

## 18. Device-memory access class sweep (2026-12-01, branch `t3/access-classes`)

**Tooling.** `vispot_rdna2::access::unbounded_accesses` (re-exported as
`resources::unbounded_accesses`) runs a CFG-aware provenance pass over SGPRs, VGPRs and
`v_writelane`/`v_readlane` spills, mirroring every device-memory path in `spirv.rs` (`s_load`,
`s_buffer_load`, `buffer_*`, `tbuffer_*`, `flat_*`, `global_*`).
`examples/access_classes.rs` sweeps `shaders.rpf` (read-only, in memory), `.cache/pso-dump/`
and `amd_fidelityfx_upscaler_xbox.dll` across all stages (VS, PS, MS, CS).

**Corpus totals** (`cargo run --release -p vispot-rdna2 --example access_classes`):
- **26,166 programs scanned** (195 `rpf-VS` failed `graphics_frontend`: non-VS hardware stage):
  `FFX=29`, `dump-CS=20`, `dump-PS=2`, `dump-VS/MS=2`, `rpf-CS=2,689`, `rpf-MS=9,282`,
  `rpf-PS=12,101`, `rpf-VS=2,041`.
- **3,399,897 device-memory accesses**: **3,390,095 bounded** (99.71%), **9,802 flagged/unbounded**.
  - Bounded breakdown (hybrid/compute paths): `TableVsharp = 1,985,551`,
    `TableWindowFetch = 1,265,065`, `RootDescriptor = 133,189`, `CodeImage = 6,290`.
  - Zero unbounded accesses in VS, PS, or MS under the default hybrid path.

**Class table** (sorted by access count; all residual `flat.other`, `smem.other`,
`vsharp.table_patched_oob`, and `vsharp.root_unbound` are 0):

| Class | Accesses | Programs | Stages | Example sites | Disposition |
|---|---:|---:|---|---|---|
| `flat.bvh_traversal` | 6,378 | 64 | rpf-CS: 6,378 | `rpf@0xc075377(rpf-CS)+0x414 global_load_dword`; `rpf@0xd167250(rpf-CS)+0x1fd0 global_load_dword`; `rpf@0xd167250(rpf-CS)+0x1fd8 global_load_dword` | Inline raytracing BVH node loads (`(bvh_v# >> 8) << 8 \| off`) in `image_bvh_intersect_ray` shaders (currently rejected by translator; zero non-BVH raw FLAT/GLOBAL accesses exist in the corpus). |
| `smem.bvh_traversal` | 2,454 | 40 | rpf-CS: 2,454 | `rpf@0xc075377(rpf-CS)+0xac s_load_dword`; `rpf@0xc075377(rpf-CS)+0x228 s_load_dwordx4`; `rpf@0xd167250(rpf-CS)+0x1c40 s_load_dword` | Inline raytracing BVH header loads in the same `image_bvh_intersect_ray` shaders (currently rejected by translator; zero non-BVH raw `s_load` accesses exist in the corpus). |
| `vsharp.table_forced_raw` | 881 | 43 | FFX: 328, dump-CS: 553 | `ffx:main+0x590 buffer_load_dword`; `07e8dcfdd420edb4-cs+0x1dc buffer_load_dwordx4`; `e24ef9a85ad032b4-cs+0xc0 buffer_load_dword` | Compiler "force raw" idiom on a table V# (`w1 &= 0xc000ffff`, `w2 *= max(stride, 1)`, `w3 = (w3 & 0xcfffffff) \| 0x30000000`). Preserves total byte size when host V# has accurate `stride` and `num_records`; safe on valid host V#s. (Note: `07e8`/`e24ef` bindless/raw-table V# liveness and sizing are coordinated with the parallel `07e8/e24ef` investigation.) |
| `vsharp.root_cbv2` | 46 | 30 | FFX: 44, dump-CS: 2 | `ffx:fsr_rcas_pass+0x178 s_buffer_load_dword`; `57a131cef0ee524b-cs+0x14 s_buffer_load_dwordx4`; `f85cd3a737249606-cs+0x14 s_buffer_load_dwordx4` | **Real unbounded class (to fix).** 2-dword root CBV (`kind 0x102`, `dwords=2`): inline V# `{s(u), s(u+1), 0xffffffff, 0x31016fac}` has no `user[u+2]` size slot. |
| `vsharp.root_srv_uav2` | 40 | 4 | dump-CS: 40 | `99abb051a1854245-cs+0x118 s_buffer_load_dword`; `99abb051a1854245-cs+0x180 tbuffer_load_format_xyz`; `cc050647cf82d7b6-cs+0x180 tbuffer_load_format_xyz` | **Real wrong-base + unbounded class (to fix).** 2-dword root SRV (`kind 0x100`, `dwords=2`; 4 title CS: `99abb051`, `cc050647`, `d5f6b047`, `fc9d5c3f`). Two bugs: (1) `capi` mapped `kind 0x100 dwords=2` to `VR2_BIND_OTHER`, so `vkx_dispatch` treated it as a descriptor table instead of a 64-bit root VA; (2) inline V# sets `num_records = -1` with dynamic `offen` `tbuffer_load_format_*`/`buffer_load_*` and no size bound. |
| `vsharp.unknown_other` | 3 | 1 | rpf-CS: 3 | `rpf@0xd48077b(rpf-CS)+0x6db0 buffer_load_format_x`; `+0x6e20 buffer_atomic_add`; `+0x6e88 buffer_atomic_umax` | Control-flow-correlated join only: `6cf4: s_load_dwordx4 s[32:35], s[76:77], 0x80` (`u5+0x80`, bounded `TableVsharp`) is hoisted inside `s_and_saveexec_b32 s40, s80; s_cbranch_execz +46`; not an unbounded access. |

**Non-default `vkd3d-lowering` path (`VISPOT_GFX_BACKEND=1`, `spirv_vkd3d.rs`).**
`vkd3d_user_word` returns constant `65536` (`kind 0x2`) or `u32::MAX` (`kind 0x100`) for word 2
of a 4-dword `RootData::Address` binding, leaving all 132,545 graphics `RootDescriptor` accesses
(119,668 MS in 9,178 programs, 12,877 VS in 1,026 programs) unbounded on that opt-in path.

**Coordination note (07e8 / e24ef).** The static sweep confirms neither `07e8dcfdd420edb4` nor
`e24ef9a85ad032b4` has raw SMEM/FLAT pointers, unknown V#s, or unbounded root descriptors; every
buffer access in both is a `TableVsharp` or `vsharp.table_forced_raw`. Any unmapped access in
those two programs therefore comes from host-side V# content (freed/remapped bindless slot or
unsized `raw_vsharp`, story-loading.md §12.14), which the parallel delegate is fixing and which
`VISPOT_ADDR_CHECK=1` will report live.

### 18.1 Access-class fixes, `VISPOT_ADDR_CHECK=1`, and verification (2026-12-02, ABI 9, emitter rev 13)

**Fixes implemented (rebased onto master `f2c68cb` including `9c345c7` submit-time raw tables).**
1. **`vsharp.root_cbv2` (46 -> 0) and `vsharp.root_srv_uav2` (40 -> 0) — ABI 9, emitter rev 13:**
   - `crates/vispot-rdna2-capi`: maps 2-dword root SRV/UAV (`kind` `0x100`/`0x103`, `dwords == 2`)
     to `VR2_BIND_ROOT_CBV` instead of `VR2_BIND_OTHER`, so `vkx_dispatch` supplies the 64-bit
     root VA rather than treating it as a descriptor table.
   - `abi.rs` / `vkexec.c`: extends compute push constants (`PC_SIZE` 96 -> 128) with
     `PC_ROOT_SIZES` (`u32[8]` at bytes `96..128`), where slot `user_sgpr / 2` carries the
     backing byte size from `mem_backing_bytes(cbv_title[root_param])` (`u / 2` is injective for
     non-overlapping 2-register spans in `s0..s15`).
   - `resources.rs` / `spirv.rs` / `interp.rs`: classifies `HwBinding::is_root_va2()` inline V#s
     with `RootSizeSource::RootSizeSlot` and checks `rel + access_bytes + byte_offset <= size`
     (skipped when `size == 0` or `u32::MAX`).
2. **Host-side buffer view & raw V# bounds (`shims/d3d12_xs/vkexec.c`):**
   - `vkx_view_created`: clamps buffer SRV/UAV V# byte sizes (and typed `NumElements`) to the
     underlying `ID3D12Resource` `Width - offset` (0 when `offset >= Width`), preventing views
     whose `NumElements * stride + extra` exceeds their backing resource from overshooting.
   - `raw_vsharp`: queries `mem_backing_bytes(base)` before falling back to `raw_cpu_of(base, 1)`,
     matching `translate_any_alias()` lookup precedence.
3. **Opt-in `VISPOT_ADDR_CHECK=1` out-of-range device-address detector (default OFF, zero masking):**
   - `spirv.rs`: funnels `psb_load_raw`, `psb_store`, and `psb_atomic_ptr` through a
     `FunctionControl::DONT_INLINE` helper that binary-searches the host's sorted `[lo, hi)`
     mapped-GPU-VA table and records `{shader_id, inst_offset, kind, addr}` into a ring before
     executing the access unchanged.
   - `memory.c` / `vkexec.c`: maintains a generation-stamped snapshot of live GPU ranges (placed,
     implicit, committed buffers, heap mirrors, crumbs/diag buffers) and refreshes it on dispatch,
     draw, and `vkx_list_submit` (covering submit-time raw-table imports from `9c345c7`).

**Post-fix sweep (`examples/access_classes`):** 26,167 programs scanned (195 non-VS `rpf-VS`
rejected), 3,400,116 accesses, 3,390,328 bounded (`TableVsharp=1,985,660`,
`TableWindowFetch=1,265,103`, `RootDescriptor=133,275`, `CodeImage=6,290`). Every translatable
real unbounded class is now **0**; only rejected `image_bvh_intersect_ray` shaders
(`flat.bvh_traversal=6,378`, `smem.bvh_traversal=2,454`), the byte-size-preserving
`vsharp.table_forced_raw` (953 across 44 FFX/dump-CS programs), and the single control-flow-joined
`TableVsharp` in `rpf@0xd48077b` (`vsharp.unknown_other=3`) remain in the table.

**Verification.**
- `cargo fmt --check`, `cargo clippy --workspace --all-targets -- -D warnings`, `shims/build.sh`
  (`-Werror`): all pass.
- `cargo test --release --workspace -- --include-ignored`: **112 passed, 0 failed** (including
  `gpu_root_bound` 2/2, `gpu_addr_check` 1/1, `gpu_differential_hang` 1/1 with 0 `spirv-val`
  errors / 0 GPU hangs / 0 `VISPOT_ADDR_CHECK` hits across all 21 `.cache/pso-dump/` CS + 10
  stratified `shaders.rpf` CS [and 50/50 in the extended 30-rpf run], `title_corpus` 6/6,
  `spirv_emit` 1/1, `gpu_mesh` 16/16, `gpu_graphics` 3/3, `isa_conformance` 1/1).
- `tests/win/run.sh`: **29/29 passed** (including `d3d12_late_descriptors` and `d3d12_present`).
- **Title runs (`VISPOT_GPU_CRUMBS=1`, ABI 9 / emitter rev 13):**
  - `ac1` (cold rev 13 cache, 900 s): warmed `.cache/shaders/` (~250 s compiles during loading,
    reaching present ~14,871 before cutscene entry; `raw tables at submit`: 15 changed; `XDspActivate`
    x2), then stalled on `draw86 id 7b3c6d17fa0e01c0 (4, 4029, 0)` with **0 kernel Xids** (title
    30 s watchdog fired `AV write 0 at game+0x23cf683`).
  - `ac2` (warm rev 13 cache, 900 s, `grim -T` shots every 60 s): rendered cleanly at 33.3 ms
    (30 FPS) through Legal Notices (`target/q-ac2_120.png` crisp full-color) and story loading
    (`180/240/300 s` `#20202c` + spinner), 0 skipped draws/dispatches (`slot57 86,087/0`,
    `slot86 28,276/0`, `rdna2 8,435/0`), entered the cutscene (`XDspActivate` x2, `raw tables at
    submit`: 11 changed) with **0 GPU hangs and 0 Xid 109**; ended at ~368 s (frame ~6,800) on the
    pre-existing §11 CPU-side fault (`AV read 0x78 at game+0x4efca01`, `rcx=0`) under host memory
    pressure (`sys_avail_mib=638`, `NV_ERR_NO_MEMORY` in `vkd3d_import_host_memory`).
## 18. Handoff: sampler coverage (emitter revision 9, 2026-12-01)

**Branch:** `t3/sampler-coverage-2` (based on `origin/x109-title-va` `834ab6d`, with GitHub PR #1 `nevasaris/rdna2-compute-descriptors` merged preserving attribution in `0254007`; PR #1 was NOT merged on GitHub).

### Verified changes & PR #1 review
1. **PR #1 (`0254007`) review findings:**
   - **Confirmed bug (fixed in separate commit `c0cc616`):** `interp.rs::sample_bilinear` always clamped coordinates and ignored `SamplerDesc::address`. Implemented per-axis `SQ_TEX_CLAMP` modes (`0` WRAP, `1` MIRROR, `2` CLAMP_LAST_TEXEL, `3` MIRROR_ONCE_LAST_TEXEL; border modes `4..=7` return `Unsupported`), verified by `sampler_address_modes_on_the_cpu` (including 2×1 point sample at `u=1.25` under WRAP → texel 0).
   - **Wrap-around fix (in `9760bad`):** compute `sampler_fetch` in `spirv.rs` and `interp.rs` now computes `lo as u64 + off as u64` (64-bit, matching `PC_TABLE_BYTES`) so 32-bit overflow (`0xffff_fff0 + 0x20`) cannot wrap back inside `PC_SAMPLER_BYTES`.
   - **Minor open discrepancy:** `interp.rs::sampler_fetch_sites` uses `sampler_tables().unwrap_or_default()`, whereas `spirv.rs` rejects shared sampler/resource tables (`Err(sgpr)`).
2. **Dynamic/untracked compute sampler fixes (`9760bad`, `EMITTER_REVISION = 9`):**
   - Folded 64-bit scalar bitwise/shift/bitfield-mask ops in `resources.rs` (`s_bfm_b64`, `s_and/or/andn2/orn2/nand/nor/xnor/lshl/lshr/not/brev_b64`, 64-bit `s_mov_b64` constant widening) + extra 32-bit folds, resolving ~798 immediate static samplers built with `s_bfm_b64` + `s_mov_b64`.
   - Added sound intra-block XOR-swap tracking (`s_xor_b32`/`s_xor_b64`, cleared at every CFG edge) so LLVM's 3-op temp-free SGPR swap preserves sampler-heap pointer (`s11`) and S# provenance even across `Unknown` operands (~284 shaders).
   - Joined VGPR spill lanes in `State::join` via `join()` instead of exact equality, and added `s_cselect_b32`/`b64` joins.
   - Added unit tests and CPU-vs-GPU headless Vulkan tests (`gpu_sampler_heap.rs`: `bfm_b64_immediate_sampler_matches_cpu_and_gpu`, `xor_swapped_sampler_heap_matches_cpu_and_gpu`).
3. **Sampler-heap compute default (`vkexec.c`, rebuilt, confirming default-config title run pending):**
   - Flipped `VISPOT_CS_SAMPLER_HEAP` in `shims/d3d12_xs/vkexec.c` to enabled by default (`=0` disables, fixing the presence-only trap) based on zero CPU corruption crashes and zero sampler-heap Xids in both `q-sheap` and `q-sampler-sh1`.

### Verified test & title-run results
- `cargo fmt --check`, `cargo clippy --workspace --all-targets -- -D warnings`, `cargo test --workspace` (all unit + GPU tests including `gpu_sampler_heap` 7/7, `gpu_table_window` 3/3, `title_corpus` 6/6): **PASS**.
- `shims/build.sh` + `tests/win/run.sh` (all 27 Windows shim tests on `9760bad`): **PASS**.
- Full title run `q-sampler-sh1` (`VISPOT_GPU_CRUMBS=1 VISPOT_CS_SAMPLER_HEAP=1`, `.cache/logs/q-sampler-sh1.log`, 660 s, 0 NVRM OOM):

| Metric (2,728 total compute PSOs) | `q-e8b` (baseline) | `q-sheap` (master + SH) | `q-sampler-sh1` (ours + SH) |
|---|---|---|---|
| Translated compute PSOs | 1,220 | 1,303 | **1,466 (+246)** |
| Untranslated compute PSOs | 1,508 | 1,425 | **1,262 (-246)** |
| `non-immediate sampler Unknown` | 1,082 | 1,082 | **8 (-1,074 / -99.3%)** |
| `sampler-heap compute disabled` | 262 | 0 | **0 (-262)** |
| Exposed: `non-prefix image store dmask` | 10 | 10 | **699 (+689)** |
| Exposed: `too many binding records` | 31 | 210 | **413 (+382)** |
| `native PSO slot 67 dispatch skipped` | >512 | ~32 | **~32** |
| Furthest frame (crumbs) | 7,967 (44,389 crumbs) | 9,354 (133,008 crumbs) | **14,197 (146,736 crumbs)** |
| CPU corruption crashes | 0 | 0 | **0** |

- **Xid 109:** `q-sampler-sh1` hit Xid 109 at frame 14,195 on pre-existing non-sampler-heap compute `79dd6fcaf1200e1f (803, 1, 1)` (the exact same shader as `q-e8b` at frame 7,966; `71a0ed0b8583b7fa` and `b79a15dc3e31a051` queued behind it were also already translated in `q-e8b`), followed by the title hang watchdog (`game+0x23cf683`). Newly translated compute shader `45219dfb48541b86` ran and completed (`start 1 done 1`).
- **Remaining 8 `non-immediate sampler Unknown`:** only 2 distinct shaders (6 variants of ~91 KB shader at `+0x5ad8`, 2 variants of ~128 KB 1D-image shader at `+0x9c7c`).

### Next 3 steps (on resume)
1. Finish/re-verify `tests/win/run.sh` with the `vkexec.c` default-on change and update `analysis/env-switches.md` row for `CS_SAMPLER_HEAP`.
2. Run a confirming default-config title run (`VISPOT_GPU_CRUMBS=1 scripts/quality-run.sh sampler-def 1200 120`, without `VISPOT_CS_SAMPLER_HEAP=1`) to verify default-on sampler-heap compute end-to-end and check `journalctl -k | grep Xid`.
3. Optionally inspect the 2 remaining `non-immediate sampler Unknown` shaders (`+0x5ad8`, `+0x9c7c`), then coordinate with `t3/binding-coverage` (413 `too many binding records`) and next blocker `non-prefix image store dmask` (699 PSOs) before final push to `t3/sampler-coverage`.
## 19. Handoff: binding coverage (`t3/binding-coverage-2`)

**State (commit `d403ea7`, EMITTER_REVISION bumped `8 -> 9`, ABI stays `7`)**:
All in-scope code changes and Rust unit + headless GPU tests are implemented on `t3/binding-coverage-2` (diverged from `origin/x109-title-va` at `834ab6d`):
- **Unknown user-SGPR binding kind (32 in `q-e8b.log`)**: All 32 are 2-dword Root SRV (`kind=0x100`, `s[7:8]`/`s[6:7]`, same 64-bit GPU VA ABI as Root CBV `0x102`). Mapped `0x100`/`0x103` (2 dw -> `VR2_BIND_ROOT_CBV`, 4 dw -> `VR2_BIND_ROOT_VSHARP`) in `crates/vispot-rdna2-capi/src/lib.rs` and `crates/vispot-rdna2/src/resources.rs`, with VA upper-bit bounds checks in `shims/d3d12_xs/vkexec.c`.
- **Too many binding records (31 in `q-e8b.log`, max 109 in `shaders.rpf` CS)**: Removed fixed `MAX_BINDINGS` (32) / `MAX_HEAP_BINDINGS` (8) in `shims/d3d12_xs/vkexec.c`; dynamically sized `vpso.b[]` from device `maxPerStageUpdateAfterBindResources` / `maxPerStageResources` (and static samplers from device sampler limits) and deduplicated repeated table-root writes per `(user_sgpr, root_param)`.
- **`image_sample_d_cl` (4 power-of-2 logged mesh/PS in `q-e8b.log`, 248 Cube PS in `shaders.rpf`)**: Fixed `deriv_count(Cube) = 2` (`ds/dh, dt/dh, ds/dv, dt/dv`, 8 address dwords for Cube `image_sample_d_cl`), added exact `cube_grad(ds, dt, face)` Jacobian, and separated `g16` (16-bit packed gradients) from `a16` in `crates/vispot-rdna2/src/spirv_img.rs`.
- **Tail categories from `q-e8b.log`**: Implemented non-prefix `image_store` dmasks (`0x9`, `0xd`, `0x2`, `0x4`), non-2D compute image atomics + `image_atomic_cmpswap` (including binding-2 `R32_UINT` views for non-2D dims in `vkexec.c`), multi-wave partial groups (`LocalSize` padded to whole waves + `subgroupBallot(tid < group_threads)` entry `EXEC`), `ds_bpermute_b32`, `s_brev_b64`, `v_add_nc_u16`/`v_sub_nc_u16`/`v_mul_lo_u16`, and `v_xnor_b32` in `spirv.rs`, `spirv_img.rs`, `resources.rs`, and `interp.rs`.

**Verified**:
- `cargo fmt --all` and `cargo clippy --workspace --all-targets -- -D warnings`: pass (0 warnings).
- `cargo test --workspace -- --nocapture` (under GPU lock on RTX 3050): all passed — 61 unit tests (incl. new Root SRV/UAV, `image_sample_d_cl`, non-prefix store/3D atomics, partial-wave tests), `gpu_ops` (138 runs, 40,292 dwords vs ref, 52,992 dwords CPU vs GPU + `[9,9,1]` multi-wave partial-group barrier+LDS wave32/wave64), `gpu_sampler_heap`, `gpu_table_window`, `spirv_emit` (29/29), and `title_corpus` (CS `2619/2689` = 97.4%, MS `3094/3094` = 100.0%, PS `1344/1345` = 99.9%, 0 `spirv-val` failures).
- Offline corpus: `title_cs_report` = `2619/2689` (97.4%; remaining 70 = 64 BVH, 1 unknown sampler, 5 `v_add_f64`); `title_report` = PS `12086/12101` (99.9%, all 248 Cube `image_sample_d_cl` fixed), `--val --every 10` = `1417 ok, 0 failed`.
- `shims/build.sh` and `tests/win/build.sh`: both pass cleanly (zero mingw warnings).

**Unverified (WIP)**:
- `tests/win/run.sh` (cancelled mid-run on priority preemption).
- Title quality run (`VISPOT_GPU_CRUMBS=1 scripts/quality-run.sh <name> 1200 120`), before/after runtime `not translated` comparison vs `.cache/logs/q-e8b.log`, and `journalctl -k | grep -i Xid`.
- Rebase/merge onto latest `origin/x109-title-va` (note: `origin/x109-title-va` has advanced 29 commits ahead of `834ab6d`).

**Next 3 steps**:
1. Rebase or merge `t3/binding-coverage-2` onto current `origin/x109-title-va` (resolve any `cache.rs` `EMITTER_REVISION` / `vkexec.c` / `spirv.rs` merge deltas cleanly), re-run `cargo clippy`, `cargo test` (GPU-locked), and `shims/build.sh`.
2. Run `tests/win/build.sh && tests/win/run.sh` to completion.
3. Run `VISPOT_GPU_CRUMBS=1 scripts/quality-run.sh bindcov 1200 120`, compare `not translated` counts (compute + graphics/mesh) against `.cache/logs/q-e8b.log`, check `journalctl -k | grep -i Xid`, update `analysis/rdna2-translator.md`, and finalize/push.

## 20. Coverage: BVH intersection and the exec-copy sampler (`t3/coverage-rt-1`, 2026-12-04)

**Sampler (c8215d7).** Eight title compute programs (974803cae3b6270a, c4ea0c876960004d,
43abd778ab7895a0, 6f76c62e0642f9fd, 154deb08a0d6915a, e3d79701c83e9d1f, c805184ed315152e,
0e58d1cee606580d) build their `image_sample_lz` S# through `s_mov_b32 s73, exec_lo`, then
`s84 = s73`, then an LLVM 3-XOR swap of `s[76:77]` with `s[84:85]`. `exec_lo` and `m0` are
outside the tracked SGPRs, so the copies had no `DefId`. The swap cancels only between
identified slots, so the sampler came out `Unknown`. Now a copy from an unidentified source
gets an identity at the copy instruction (`resources.rs` `copied`). The regression test has a
negative control. No `EMITTER_REVISION` bump: it changes only programs that used to fail, and
the cache never stores failures.

**BVH (0a80d24).** `image_bvh_intersect_ray` and `image_bvh64_intersect_ray` (GDKX
`docs/features/graphics/newfeatures/raytracing/rt-hardware-design.md`) test one node, not a
whole tree. The title traverses in its own compute code: an LDS stack and raw `global_load` /
`s_load` reads of nodes and headers (§18 `flat.bvh_traversal`, `smem.bvh_traversal`).

- **`VK_KHR_ray_query` does not fit.** A ray query traverses an opaque
  `VkAccelerationStructureKHR`. It has no per-node entry point, and nothing can address the
  title's AMD-format nodes as an acceleration structure. Mapping the title's per-node loop onto
  a ray query would mean rebuilding every BLAS/TLAS ourselves from the title's geometry and
  instance data. It would also mean replacing whole traversal programs, not one instruction,
  and those programs read node memory directly as well. This needs a VIspot-side BVH build
  for each title structure. Not done.
- **Chosen: exact per-node emulation.** `src/bvh.rs` is the reference semantics:
  - T#: base bits 39:0 in 256-byte units, box-growth ULPs bits 62:55, sort bit 63,
    `last_node` bits 105:64, triangle return mode bit 120.
  - Nodes: pointer bits 2:0 give the type, and the node address is base + (ptr >> 3) << 6.
    Box nodes are fp16 (type 4) or fp32 (type 5, 112 bytes). Types 0–3 are triangles.
  - Box test: slab test with ULP growth, then a nearest-first sorting network.
  - Triangle test: the numerator/denominator form, mode 0 (t, denominator, id, hit) or mode 1
    (t, denominator, I/J barycentric picks).
  - The interpreter and emitter follow the reference op for op, unfused, and match it bit for
    bit. Only active lanes with a valid pointer read memory; reserved types and nodes past
    `last_node` miss without a read.
- **Tests.**
  - `tests/gpu_bvh.rs`: reference vs interpreter vs GPU over generated nodes. It covers five
    T# variants, relative and absolute (title-style, base 0) pointers, wave32/64 and a partial
    EXEC: 60 runs and 1334 lane hits, all exact on the RTX 3050. A sorting-network mutation
    fails it.
  - Corpus: all 64 BVH and 8 sampler records translate, and all pass
    `spirv-val --target-env vulkan1.3` (80K–1.85M words).
  - `title_cs_report`: CS 2619 → **2683/2689**. Left: 5 `v_add_f64` and 1 control-flow-joined
    Unknown sampler.
  - `vispot precompile`: 70 new compute pipelines, 0 failed. Driver compile mean is 20 s,
    max 132 s.
- **Off by default (`VISPOT_RDNA2_BVH=1` opts in, capi `finish`, checked before the cache).**
  - The title's BVH is not built here. The XboxBvhBuilder dispatches are skipped
    (`UNIMPL DispatchX USE_THREAD_DIMENSIONS`), and static BVHs stream dehydrated from
    `core_bvh4.rpf`.
  - On by default, the traversal programs would follow garbage node pointers through the raw,
    unbounded loads above: the unmapped-address hang class (Xid 109, §18).
  - VIctory's notes (victory-reference D6) add a second hazard: a partly working builder
    corrupts title memory. Run the builder only when all of its pipelines exist.
  - **Turn the switch on once the builder runs** (DispatchX thread dimensions plus the
    DXIL builder PSOs, roadmap #9). Bounded node loads are a further step.
- **What 7d5f72971c898c6e does (static reading).**
  - It reads 2D screen inputs (`image_load` at pixel coordinates) and makes 15 `image_bvh64`
    calls.
  - At hits it samples bindless material textures (`image_sample_l` through a dynamic table)
    and uses `image_gather4_lz`.
  - Outputs are RGBA `image_store` (dmask 0xf) and half4 typed-buffer stores.
  - So it shades hits: most likely RT reflections or GI, not a 1-channel shadow or AO mask.
    Runtime evidence is pending.
  - Title runs bind the BVH programs only in-world, from about 6,300 presents (q-ih5).
- **Title check (q-gv-bvh1, 696e39b + this branch, BVH on).** Xid 109 at 79 s and about
  1,200 presents, then the title's 30 s watchdog (`+0x23cf683`). This is before any of the 72
  programs is bound. The integration-1 run just before it (q-int1l, 6fab823, without this
  branch) hit the same Xid at 78 s, and crumbs there point at a `draw86`. So the run says
  nothing about BVH in-title.

## 21. XboxBvhBuilder DXIL: what translating it takes (assessment, 2026-12-04)

**What the "six untranslated computes" are.**
- Every title run logs six `UNTRANSLATED compute(+0x1f0)` lines (fnv df815fa6…, da432102…,
  9f9a634a…, 7541d830…, 9b1af43d…, e65bae3b…). These are the power-of-two log samples (#1, 2, 4,
  8, 16, 32) of the 53 `CreateComputePipelineStateX` calls XboxBvhBuilder makes at boot. The DLL
  holds 52 containers; one, 5,700 B, is created twice.
- All of them are portable DXIL: `SFI0 ISG1 OSG1 PSV0 RTS0 STAT ILDN HASH DXIL`, SM 6.5 cs,
  `dxcxbox 2504.2509`.
- `dev_create_compute_pso_x` never tries the backend for them (`VISPOT_XPSO_BACKEND=1` does).
- The builder dispatches start in-world (frame 6,360 in ih4). They cannot feed draw c55a15fd
  (int1l Xid at frame 1,554) or 7b3c6d17.

**dxil-spirv, as pinned (vkd3d-proton v3.1), offline over all 52 containers.** Built natively in
`target/dxil-spirv-build`; the containers were read in memory from the DLL into temp files and
deleted afterwards.

| Result | Count | Cause |
|---|---|---|
| converts, `--validate` passes | 9 | no Xbox intrinsics |
| `Unhandled instruction` | 5 | LLVM function record 27, `INST_INSERTVAL`; the bitcode parser lacks it |
| segfault | 38 | calls to `xbox.*` intrinsics. `gather_function_dependencies` skips only `dx.op.*` and `llvm.*`, so it recurses into the body-less `xbox.*` declaration, and `getEntryBlock()` reads an empty block list |

**The Xbox DXIL extension intrinsics.** The first argument is an opcode id, like `dx.op`. Counts
are call sites over the 47 containers that parse.

| Group | Intrinsics (calls) |
|---|---|
| memory by raw 64-bit address | `global_load_dword/x2/x3/x4_with_cache` (785), `s_load_dword_with_cache` (32), `global_store_dwordx3_with_cache` (4), `global_atomic_add/sub` (8), `global_atomic_fmin/fmax` (102) |
| ALU | `Med3/Min3/Max3_F32` (249), `Med3/Min3/Max3_U32` (12), `V_ALIGNBYTE_B32` (150), `BFI` (47) |
| lanes | `V_CNDMASK_B32` with constant 64-bit lane masks (40), `LaneSwizzle.i32` (35, `ds_swizzle` bit-mode offsets 30/60/120/240/480), `Ballot64` (32), `ReadLane.i32` (5), `MakeUniform.i32/i64` (6), `GetLaneID` (3), `WaveMin_U32` (2) |
| typed buffer | `TypedLoad.i32` (4; returns 4 values + status) |

**What it takes, in order of difficulty.**
1. **dxil-spirv parser and converter patch** (vkd3d-proton patch, Xbox-extension class allowed
   by the architecture):
   - skip `xbox.*` declarations in dependency gathering;
   - parse `INST_INSERTVAL`;
   - lower each intrinsic exactly:
     - memory to `PhysicalStorageBuffer` access;
     - `Med3` as NMin/NMax per RDNA `v_med3_f32`;
     - `V_ALIGNBYTE` as `({a,b} >> 8*(s&3))`;
     - `BFI` as `(m&a)|(~m&b)`;
     - lane ops to subgroup shuffle, ballot and broadcast;
     - float atomics through `VK_EXT_shader_atomic_float2` min/max, or a CAS loop.
   - Each lowering gets a reference test, like `gpu_ops`.
2. **Title VAs inside shaders.** These addresses come from title memory (constants and the BVH
   itself), so they are title VAs, not Vulkan device addresses (memory-and-descriptors §1). The
   ABI 11 implements the native side of the `va_map` contract below.
   - Both the builder and the native traversal (§20, absolute node and BLAS pointers) need an
     in-shader title-VA → device-address lookup, fed by the host interval map.
   - Unmapped VAs must stay contained: the Xid 109 class.
   - ABI 11 implements the range-table contract for native traversal. The
     compute push constant at byte 144 gives the device address of a per-recording
     cell. At submission, the shim points the cell at an immutable snapshot
     of live title buffers, after refreshing xmem placements. A queue fence
     retires the snapshot, its cell reference, and any shim-owned replacement
     buffers it references. The title owns ordinary D3D12 resource lifetimes.
   - Snapshot records have increasing starts and ends. Nested aliases cannot
     cover more bytes than their enclosing ranges, so they are omitted. The
     shader binary-searches for the first exclusive end covering the entire
     access, then checks its start. On a miss, loads return zero, stores and
     atomics are dropped, and BVH intersections return a miss.
   - Root V#s supplied as four SGPRs retain their title addresses in traversal
     programs, including when supplied via root constants. Proven device
     addresses from two-SGPR roots and the descriptor mirror use the existing
     paths. The snapshot covers materialized buffer ranges. Joined or opaque
     pointer arithmetic without proven device-address provenance takes the
     title-VA path and can miss.
   - The builder remains gated. Its future DXIL lowering needs this protocol
     wired into its root layout and its raw memory intrinsics. Verify all
     builder pipelines and the resulting nodes together before testing
     native traversal in-world.
   - This is the shared prerequisite for any RT.
3. **Wave64 semantics on 32-wide NVIDIA subgroups.**
   - Most builder shaders are `numthreads(32)` (wave32, a native fit).
   - Shaders 30–34 (`numthreads` 512/256/64) combine scan halves with `ReadLane(x, 31)` plus
     `V_CNDMASK` mask `[0, -1]`, which selects lanes 32–63. Shader 28 uses `Ballot64` hi words.
     All of these assume 64-lane waves. NVIDIA cannot require subgroup size 64, so these need
     exact wave64 emulation (two subgroups through shared memory at those ops).
   - Consistent with this, title `DispatchX` flags differ: `0x20` alone, or `0x8020` with W32.
4. **`DispatchX USE_THREAD_DIMENSIONS` for DXIL PSOs.** 8081f8c masks tail lanes inside RDNA2
   modules. A DXIL PSO needs the equivalent: launch `ceil(n/group)` groups and give tail lanes a
   predicate the converter honours without breaking barriers.
5. **Root signature.** It carries Xbox flags `0x03000000` (stripped today) and a spilled
   user-data table with root UAVs and byte or 16-bit buffer access (victory-reference D6).
6. **All-or-nothing.** A partly working builder corrupts title memory (D6). Enable it only when
   every one of its pipelines translates and validates. Then enable the §20 traversal
   (`VISPOT_RDNA2_BVH=1`) on top.

**Alternative.** Replacing the builder with our own BVH build does not remove item 2. The
title's traversal reads AMD-format nodes through raw pointers, so our build would have to emit
the same node format at title VAs. Running the original builder shaders stays the exact route.

### Builder VA-map interface (shim and DXIL converter)

The shim appends a hidden compute-visible root SRV at `t0, space0x56535054`
and three thread-limit root constants at `b0, space0x56495350` to the
builder's desktop root signature. Existing parameter indices and
registers retain their order. The shim preserves the spilled user-data
buffer and its contents: embedded resource addresses stay in title space.
The compiler resolves the hidden SRV through vkd3d-proton's shader interface
as a raw root VA. Its Vulkan push-constant byte offset is assigned by the
backend root layout. The native RDNA2 offset (144) applies only to that
executor.

The hidden root SRV is a BDA to a control cell. Word 0 (`u64`, offset 0)
points to the ABI 11 submission range table. Word 1 (`u64`, offset 8)
optionally points to the debug record described below. A zero cell or
zero table pointer represents an empty map. Tables are immutable until the
queue fence. The converter lowers raw memory intrinsics through
`u64 translate_va(u64 cell_bda, u64 title_va, u32 access_bytes)`.
Search increasing exclusive ends for the first range whose end covers
the entire access, then check its start. Reject zero length and overflow.
A zero result suppresses any physical load, store or atomic. Loaded titles'
pointer values remain in title space. Access alignment is checked by the
caller according to the actual Vulkan instruction's alignment.

With VA diagnostics enabled, a failed active lookup can claim a record
with an atomic increment at debug offset 0 (`u32 miss_count`). The caller
that sees old count zero writes `u32 access_bytes` at offset 4 and
`u64 title_va` at offset 8. The shim reads the record after its queue
fence. An absent debug BDA incurs no writes. The shim requires the
`d3d12core.dll` export `UINT WINAPI VispotBvhBuilderAbi(void)` to return 1.
The root descriptor exposes the cell in native and DXIL modules under
translator ABI 12. Table records retain their ABI 11 layout.

The shim reads the group dimensions from compute PSV0, writes the requested
thread limits to the hidden constants and rounds up to groups for DispatchX.
Ordinary direct dispatches write zero limits. Indirect builder dispatch is
still unsupported. Builder enablement remains gated on the backend export,
wave-size correctness and validation of partial groups that use barriers.

`VISPOT_BVH_BUILDER=1` requests admission. The group admits dispatches only
after 53 successful creations covering 52 distinct DXIL blobs. A rejected
creation disables the group. `VISPOT_BVH_VA_CHECK=1` logs the miss count and
first address and width per completed recording with a miss.

## 22. dxil-spirv Xbox patch: XboxBvhBuilder DXIL converts (`t3/coverage-rt-1`, 2026-12-04)

**Patch.** `third_party/vkd3d-proton/dxil-spirv-xbox.patch`, applied to the pinned dxil-spirv
submodule (8b48f0e0) by `scripts/build-vkd3d.sh` unless `--stock`. dxil-spirv is MIT; the new
code (`opcodes/opcodes_xbox.{hpp,cpp}`) is ours, MIT. Upstream files change only at hook points:
- the bitcode parser reads `INST_INSERTVAL` (`InsertValueInst`, lowered to `OpCompositeInsert`);
- dependency gathering skips body-less `xbox.*` declarations (the 38 segfaults);
- `xbox.*` calls go to `emit_xbox_instruction`; `llvm.copysign.f32` (HLSL `sign()`) is lowered;
  any other value-returning `llvm.*` call now fails conversion instead of leaving an undefined id;
- `TypedLoad` reuses the raw-buffer paths (BDA, NV raw access chain, SSBO/texel alias);
- compute main gets the thread-limit guard below;
- `dxil_spirv_c.h` defines `DXIL_SPV_VISPOT_XBOX_ABI 1` for the backend handshake.

Every `xbox.*` call the 52 containers make is lowered exactly (opcode ids checked; an unknown
name or id fails conversion loudly). The DLL also names non-`_with_cache` loads; no container
calls them and they are not lowered.

| Intrinsic | Lowering |
|---|---|
| `global_load/store_dword{,x2,x3,x4}`, `s_load_dword{,x2,x4}` | `translate_va`, then guarded per-dword physical access (`vispot_xbox_load/store[_volatile]`); GLC/SLC/DLC → `Volatile`; sign-extended immediate offset |
| `global_atomic_add/sub` | guarded `OpAtomicIAdd/ISub`, device scope, relaxed, returns the old value |
| `global_atomic_fmin/fmax` | guarded CAS loop on the bits: ordered compare, NaN never wins, -0 < +0, denormals exact |
| `Min3/Max3/Med3_F32`, `_U32` | NMin/NMax chains; f32 `med3` follows the RDNA ISA NaN rule |
| `BFI`, `V_ALIGNBYTE_B32`, `S_BCNT1_U64` | `(m&a)\|(~m&b)`, `({a,b} >> 8*(s&3))`, two `bitCount`s |
| `V_PK_MIN/MAX_F16` | NMin/NMax per half |
| `Ballot64`, `MBCNT64`, `V_CNDMASK_B32`, `GetLaneID` | subgroup ballot / lt-mask / lane-id (wave32; see wave64 below) |
| `LaneSwizzle` | `ds_swizzle` bit mode and quad mode via `OpGroupNonUniformShuffle` |
| `ReadLane`, `MakeUniform`, `WaveMin_U32` | Broadcast (constant lane) or Shuffle; BroadcastFirst; UMin reduce |
| `TypedLoad.i32` | 8/16/32-bit u/s element load from a raw buffer + 4-value/status struct |

**Raw addresses: the "Builder VA-map interface" above, exactly.** The converter asks the
backend's remap for the hidden root SRV `t0, space 0x56535054`. When it is a BDA root
descriptor, each raw access calls `u64 vispot_translate_va(u64 cell, u64 title_va, u32 bytes)`:
zero cell or table → 0; zero length or wrap → 0; first record whose exclusive end covers the
access, then its start; with a debug BDA the first miss claims the record. The caller then
zeroes a result that is not 4-byte aligned, and the guarded helpers skip the access on 0 (loads
read 0, stores and atomics are dropped). Without the hidden SRV the raw address is used as a
device address: that is the offline-test mode, and the shim must only create raw-address
pipelines with the SRV and a positive handshake.

**DispatchX thread dimensions (item 4), converter side.** The shim appends three root constants
at `b0, space 0x56495350` ("VISP") to the builder's root signature: total thread counts x, y, z,
0 = unbounded. When the remap makes them push constants, `main` becomes a guard that calls the
original body (`xbox_main`) only for `SV_DispatchThreadID < limit` in every limited dimension.
The shim records `Dispatch(ceil(x/nx), ceil(y/ny), ceil(z/nz))` with the PSO's `numthreads`
(PSV0) after `SetComputeRoot32BitConstants(param, 3, {x, y, z}, 0)`, and sets `{0, 0, 0}` for
ordinary `Dispatch` and `ExecuteIndirect`. No backend dispatch export is needed. Caveat: in a
partial group the early-returning invocations skip the body's `GroupMemoryBarrier`s, formally
undefined in Vulkan. 11 of the 52 shaders have barriers (03, 09, 10, 12, 13 at 1024 threads,
28–31 at 512, 32 at 256, 40 at 32). The guard test's barrier variant passes on the RTX 3050.

**Results (offline, no title run).**
- 52/52 convert and pass `spirv-val --target-env vulkan1.3 --scalar-block-layout` (vkd3d enables
  scalarBlockLayout) for: SSBO SRV/UAV; SSBO + VkMM + thread limit + VA-map SRV; SSBO + NV raw
  access chains + root descriptors; bindless + SSBO. Bindless without SSBOs fails in stock code
  ("Raw 64-bit load-store"), as vkd3d never uses that mode for 64-bit raw access.
- 30 of the 52 use raw-address intrinsics and get `vispot_translate_va`.
- GPU reference tests (`crates/vispot-rdna2/tests/gpu_dxil_xbox.rs`, our HLSL compiled by the
  GDKX dxc under wine; skipped without it):
  - `xbox_intrinsics_reference`: 30 cases × 3 seeds against CPU references (atomics checked by
    serialization). Float min/med/max accept the denormal-flushed result too: DXIL's default fp32
    denormal mode is "any", and NVIDIA flushes.
  - `xbox_thread_limit_guard`: six shapes incl. partial groups in x and y, unbounded, and the
    barrier variant.
  - `xbox_title_va_map`: three disjoint ranges with different deltas, straddling and gap loads,
    stores and atomics, and the miss record (count, bytes, VA).
- Not GPU-tested: the explicit offset/flags HLSL forms (this dxc does not expose them; the
  title passes undef), and `TypedLoad` through SSBO/texel aliases (spirv-val only; the BDA path
  is tested).

**Wave64: 9 containers, not 6.** The lane lowering is wave32. It is exact for every 32-thread
group whatever the dispatch's W32 flag (lanes 32–63 of a wave64 would be inactive), and for
groups that use no wave operations. These 9 have larger groups and use wave operations, so
without `D3D12XBOX_DISPATCH_FLAG_W32` (0x8000) their results depend on the 64-lane wave:

| Container | Group | Wave operations |
|---|---|---|
| 01, 02 | 64 | `WaveActiveCountBits`, `WaveActiveSum`, `WavePrefixSum`: packed offsets per wave |
| 28 | 512 | `Ballot64` (hi words) |
| 29 | 512 | `Ballot64`, `MBCNT64`, `ReadLane`, `LaneSwizzle`, `V_CNDMASK_B32` |
| 30, 31 | 512 | `ReadLane(x, 31)` + `V_CNDMASK` `[0, -1]` scan halves, `LaneSwizzle`, `GetLaneID` |
| 32 | 256 | as 30 |
| 33, 34 | 64 | as 30 |

§21's "6" missed 29 and the standard `dx.op.wave*` users 01 and 02. Plan:
1. Log the DispatchX flags per builder PSO (shim). A shader always dispatched with W32 is exact today.
2. Make the lane lowering wave-size generic: ballot `.y` for hi words, 64-bit lane masks,
   `ReadLane` lane `& 63`. On 32-wide subgroups this is unchanged.
3. Hosts that can require subgroup size 64 (AMD, `VK_EXT_subgroup_size_control`): the converter
   reports wave size 64 for these 9 and vkd3d pins it. Exact.
4. 32-wide hosts (NVIDIA): exact wave64 emulation. Pair subgroups 2k and 2k+1 as one wave
   (`requiredSubgroupSize` 32, full subgroups) and exchange each wave operation through
   groupshared scratch with a group barrier. Check offline that every such call site is in
   group-uniform control flow, and fail conversion where it is not.
5. Until then, the shim keeps the builder disabled when any of the 9 is dispatched without W32
   (all-or-nothing, §21 item 6).

The `bvh-wave` title probe kept all builder pipelines disabled. It observed
PSO 48 with W32 and PSOs 50 and 51 with the W32 flag clear. The PSO numbers
reflect runtime creation order, including duplicates, and cannot be used as
the container indices in the table. Record the PSV0 group dimensions with
each observed mode to separate single-subgroup shaders from candidates for
wave64 validation.

## 23. Native Vulkan ray tracing feasibility on the RTX 3050

**Recommendation: accelerate later.** Keep the exact builder and per-node
emulator as the reference. A hardware path can replace proved whole traversal
loops, while unproved loops and other consumers of console nodes need the
software path. The evidence does not establish a drop-in replacement.

- **Recovering geometry.** Intercept the builder's build, update and
  rehydration requests. A low-level dispatch may expose only a spill pointer,
  intermediate scratch or GPU-produced records. Resolve the spill through the
  VA map and trace it to vertex/index formats, counts, geometry flags,
  transforms and BLAS references. Decode packed vertices or meshlet indices
  when necessary. Static dehydrated structures require reconstructing their
  geometry or retaining a fallback. Build a Vulkan BLAS per resource
  generation and a TLAS with title masks, transforms and ID remaps. Preserve
  post-build size queries and keep referenced BLAS allocations alive through
  every TLAS use. VIctory demonstrates that this boundary is recoverable on a
  related build. VIspot still needs to verify its input layouts.
  [VIctory builder report](https://git.gtahub.st/github/trustno1-coder--VIctory-NVIDIA/pulls/3706)
  [Vulkan acceleration structures](https://docs.vulkan.org/spec/latest/chapters/accelstructures.html)
- **Traversal equivalence.** Our corpus has 64 native BVH compute programs,
  40 using 32-bit node pointers and 24 using 64-bit pointers. The count of
  distinct loop algorithms after normalization is unmeasured. VIctory reported
  50 of 64 programs completely lifted, six partly lifted, seven unlifted and
  one untranslated in an offline cache. Ray queries supply hit distance,
  barycentrics and IDs once geometry ordering and ID remaps match. Retain
  alpha sampling, culling and accept/terminate rules for non-opaque candidates.
  Hardware can visit candidates in another order and round edge hits
  differently. Equal-distance ties, packed hit encodings and observable
  intermediate node values require reference checks.
  [VIctory coverage report](https://git.gtahub.st/github/trustno1-coder--VIctory-NVIDIA/pulls/3706)
  [Vulkan ray traversal](https://docs.vulkan.org/spec/latest/chapters/raytraversal.html)
- **RTX 3050 performance and risk.** Fixed-function intersection should save
  GPU time in ray-heavy passes by reducing stack work and node memory reads.
  Whole-frame gain is unmeasured on the RTX 3050. A VIctory RTX 5070 Ti test
  reported 47.9 ms median frame time with hardware RT versus 52.7 ms with
  software RT. That Windows result is workload-specific. On the 6 GB RTX 3050,
  geometry decoding, synchronization, scratch and duplicate structures may
  erase gains or exceed the memory budget. Measure matched frames, build and
  traversal time, and peak VRAM before expanding coverage.
  [VIctory hardware/software comparison](https://git.gtahub.st/github/trustno1-coder--VIctory-NVIDIA/pulls/4338)
- **Darner/VIctory.** Darner's optional DXR 1.1 path replaces builder requests
  with host BLAS/TLAS builds and lifts supported loops to inline ray queries.
  It reports 14 ray-query shaders and exposes toggles for refit, static
  rehydration and TLAS instance generation. Its release notes flag an
  interior-shadow issue from candidate ordering. The GPL fork was used as a
  read-only reference.
  [Darner README](https://git.gtahub.st/TrustNo1/Darner)
  [Darner release notes](https://git.gtahub.st/github/codefloe.com--TrustNo1--Darner/releases/tag/v2026.12.02.02)
