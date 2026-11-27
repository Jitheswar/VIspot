# Xbox-native PSOs (device `+0x218` slot 67, `+0x1c8` slot 57)

The D3D12.X device has two methods that create pipelines from shader parts
that are **already resident in title GPU memory** (CPU-visible: the shim reads
them in place). They are not DXBC. Until tranche 6 both returned
placeholders, and all work using them was skipped.

Sources:
- REA/Ghidra decompilation of the two creating functions (`scripts/rea.sh decompile`
  on the return addresses logged by the probe).
- Runtime dumps from `VISPOT_NATIVE_PROBE=1`, which logs descriptors and
  metadata blocks but never code.

Decoder: `crates/vispot-rdna2/src/native.rs` (unit-tested). C entry point:
`vr2_native_compute_desc`.

## Callers

| slot | method | creating function | key | how it is used |
|---|---|---|---|---|
| 67 | `+0x218` | `FUN_142480050` | hash map node (`next, prev, key`), descriptor at node `+0x18`, `[0]` = root signature passed in | `SetPipelineState` from `0x14248C341` → `Dispatch`: **compute** |
| 57 | `+0x1c8` | `FUN_1424774c0` (worker, iterates a list, locked) | descriptor at list node `+0x40`; the result is stored `>> 1` in an `unordered_map` keyed by a hash of node words 3..7 | `SetPipelineState` from `0x1400327BC` → `DrawInstanced`/`DrawIndexedInstanced`: **graphics** |

Both pass the same IID (`0x1461e06b8`) and an `out` pointer.

## Slot 67 (compute): 9 u64

```text
[0] root signature   [1] HwState* [2] 0x1c   [3] ShaderId* [4] 0x14
[5] code VA (title GPU memory)   [6] code size (0x180..0x1900, multiple of 0x40)
[7] Bindings*        [8] 24 + 32n
```

These are exactly the four `FSPX` section bodies of an `ACCC` chunk, held
separately (`HwState` → `ShaderId` → `Bindings` are contiguous in memory):

- **HwState:** `ident 0x4005cf00 0x6c090102 0`, threads (u16 x, y, then u16 z
  with the wave32 flag in the high half), RSRC1, RSRC2.
  Observed RSRC2 `0xb8a`: 5 user SGPRs, TGID x/y/z, TIDIG_COMP_CNT 1 (8×8×1 groups).
- **Code:** 9-dword hash prologue, then ISA.
- **Bindings:** version `0x403`, typically:
  - `0x401` static sampler (root param 11);
  - `0x300` SRV, `0x303` UAVs and `0x302` CBV, all in one descriptor table (user SGPR 4, root param 0);
  - `0x2` root descriptors as a raw V# (kind 6) in some shaders.

Execution goes through `vkexec.c` (ABI 2):

1. `vkx_create_compute_pso_native` validates the descriptor, checks the
   memory is readable, and copies the four parts to a private heap buffer
   (never to disk).
2. `vr2_translate_parts` builds `Accc::from_parts` and translates it.
3. The SPIR-V cache digest is the code digest with the HwState and bindings folded in.

## Slot 57 (graphics): 13 u64 (not translated yet)

```text
[0] root signature
[1] register state* [2] 0x17c / 0x184
[3] interface*      [4] 0xbc
[5] VS code VA      [6] size        (0, 0 in some PSOs: PS-only pipeline)
[7] VS bindings*    [8] 16 + 32n    (header: version 2, payload, code dwords, packed count)
[9] PS code VA      [10] size
[11] PS bindings*   [12] 16 + 32n
```

What is known about the blocks:

- **Register state:** ident `0x4005d808`.
  - Per-stage `SPI_SHADER_PGM_RSRC1/2`-like words: `0x082c03xx` (VS), `0x022cc3xx` (PS).
  - 8 × `0xe5040504` (CB_BLEND*_CONTROL-like) and 16 × u16 per-MRT words.
  - Further raster/depth words that are not decoded.
- **Interface:** the stage interface / input layout, with `POSITION`, `COLOR` and
  `TEXCOORD` semantic strings at `+0x50` and later.
- **Binding records:** 32 bytes each, after a 16-byte header (the compute
  header is 24 bytes). Record tags are `0x41`/`0x42`/`0x43` as in ACCC.

Translating slot 57 needs:
- a `GraphicsProgram` built from these blocks (VS export / PS interpolant
  linkage, `SPI_PS_INPUT_ENA`, MRT export formats);
- D3D12 state (blend, raster, depth) decoded from the register block;
- pipeline creation deferred to draw time, because render-target formats are
  not in the descriptor.

## Title compute corpus

`shaders.rpf` holds 2,689 compute containers (DXIL kind 5). Their FSSM puts
the CS record at **stage-table entry 11** (`+0x70`), with all six graphics
stages absent. See `fssm.rs` (`Fssm::compute`) for the record fields: code,
flags, bindings, RSRC2 `+0x78`, threads `+0x7c/+0x80/+0x84`. The FSSM code
carries only the two digest triples of the prologue.

`tests/title_corpus.rs::title_cs_translate_and_validate` translates all of
them through `translator::title_compute_frontend` and runs `spirv-val` on
every module:
- **865/2689 (32.2%)** translate, all of them valid;
- the coverage floor is 30%.

The remaining gaps, in order:
1. Compute images other than 2D (1D, 2D-array, 3D, cube): the compute set 0
   has only 2D arrays.
2. Images loaded from a table at a dynamic offset (`DynamicTable`).
3. `s_getpc_b64`-relative data.
4. Non-immediate samplers.

## Tranche 6 translator changes

- **Multi-dimensional workgroups:** they run as a 1-D Vulkan group, with
  v0/v1/v2 rebuilt from the x-fastest linear index.
- **Partial waves:** a group smaller than one wave becomes one partial subgroup,
  with EXEC holding only the present lanes.
- **New instructions:** `v_mad_u32_u16` / `v_mad_i32_i16`, `s_bitcmp0/1_b32/b64`,
  `s_pack_{ll,lh,hh}_b32_b16`, `s_lshl/lshr_b64`, `s_ashr_i64`, LDS atomics
  (`ds_{add,sub,min,max,and,or,xor}` with and without `_rtn`), and
  `s_waitcnt_*cnt` (SOPK, no-op).
- **`v_cvt_pkrtz_f16_f32` fix:** it emitted invalid SPIR-V, which crashed the
  NVIDIA driver in `vkCreateComputePipelines`. It now rounds to nearest even;
  RTZ differs by at most 1 ulp.
- **ABI 2:** compute static samplers moved from set 0 binding 3 to a
  per-pipeline **set 1 binding 0** of immutable samplers built from the S#
  (`abi::SAMPLER_SET`). The executor also accepts table CBVs and root-V#
  bindings, and records compute root SRV/UAV VAs.
