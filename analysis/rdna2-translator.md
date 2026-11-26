# vispot-rdna2 — Tranche 1: containers, gfx10.3 decoder, CFG, IR and resource analysis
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

**Vulkan mapping for tranche 2:**
- Each RTS0 descriptor table becomes a bindless array (`VK_EXT_descriptor_indexing`), one set per root
  parameter, indexed by `table_byte_offset / 32`.
- Root CBVs, and buffers addressed through patched V#s, use `VK_KHR_buffer_device_address`
  (`PhysicalStorageBuffer` pointers plus an explicit `num_records` clamp). The shader already does raw
  64-bit VA arithmetic.
- The VA and table-pointer user SGPRs travel in push constants. This matches `d3d12_xs`'s root-argument
  model.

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

## 7. Tranche 2 plan: SPIR-V emission (compute first)
1. **Emitter.** Lower `Instruction` + `Frontend` into a typed SSA IR (the φ plan from §4), then to
   SPIR-V with `rspirv` (MIT/Apache).
   - Order of work: scalar ALU → VALU f32/i32 → VOP3P/f16x2 and int dot (exact `v_dot4c`
     accumulate/clamp semantics) → SMEM/MUBUF/MIMG through the §5 bindings → LDS
     (`Workgroup` array sized from LDS_SIZE) → cross-lane via `GroupNonUniform*`.
   - Denorm/IEEE behaviour from FLOAT_MODE/IEEE_MODE uses `SPV_KHR_float_controls`.
   - Exact transcendental behaviour (`v_exp`/`v_log`/`v_rcp`) is checked against reference tests.
2. **Validation gates:**
   - `spirv-val --target-env vulkan1.3` on all 29 shaders, run in CI as a game-gated test;
   - headless Vulkan compute reference tests. Each instruction family first runs synthetic micro-shaders,
     encoded with our own encoder from the vector set, whose expected lanes come from an independent
     scalar model of the ISA. Then each FidelityFX pass runs on seeded random inputs/weights, comparing
     against a CPU interpreter built on the same decoder (test-only) bit-exactly for integer paths and
     ULP-bounded for float paths;
   - `VkPipelineCache` warm hits recorded under `.cache/pipelines/`.
3. **Precompile hooks.** Content-addressed front end (HASH digest + translator ABI) for `.cache/shaders/`.

## 8. Open problems
- Unexplained but recorded: HwState w0/w1, ShaderId word, trailer "+5"; binding kind/`count` bytes inferred.
- Exe shaders: the Xbox code is not in the DXBC containers. Next steps are to inflate `XBCH` and follow
  the `PRIV` lookup (exe `0x140fa0a00`) into `shaders.rpf`.
- The oracle cannot check integer-dot `op_sel` (89 instructions). Its semantics must be confirmed by GPU
  reference tests in tranche 2.
- MTBUF/FLAT/EXP/VINTRP are verified only by synthetic vectors; `shaders.rpf` graphics shaders will exercise them.
