# Scarlett graphics PSO ABI

Preferred-image VAs refer to `game_scarlett_master.exe` unless prefixed with a DLL name. Offsets are hex and vtable slots are zero-based. **High** means an observed store, read, or call shape, or a matching desktop layout with corroborating field use. **Inferred** identifies a semantic assignment from that evidence. Scope is static REA analysis of the paths below. [Program creation](graphics-program-binding.md) · [Command-list ABI](d3d12x-command-list.md)

## Slot 86 — full graphics stream

At `0x142479a50`, `0x14086f090` builds a zero-initialized, 0x2b0-byte stream on the caller's stack. The call at `0x142479a87` passes `(device, &{u64 size = 0x2b0, void *stream}, &IID_ID3D12PipelineState, &out)` through `+0x2b0`. Return a referenced Xbox-layout PSO on success. The title checks the HRESULT at `0x142479acc` and publishes the pointer to `pipeline+0x38` with the ready bit at `pipeline+0x1d`. The stream and scratch storage are call-scoped. Translate within the call or take ownership of the data needed later, including the root-signature reference. [Desktop stream ABI](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_pipeline_state_stream_desc) · [Desktop types and tags](https://raw.githubusercontent.com/microsoft/DirectX-Headers/main/include/directx/d3d12.idl)

| Tag offset | Tag (u32) and meaning | Payload (absolute offsets in stream) | Layout / confidence |
|---:|---|---|---|
| `00` | `00` root signature | `08` pointer from `program+80` | Desktop shape, Xbox object. High |
| `10` | `01` VS or `18` MS | `18` pointer, `20` byte length, from `program+08` | Desktop bytecode pair. Xbox MS tag; desktop MS is `19`. Tags high, mesh meaning corroborated |
| `28` | `02` PS | `30` pointer, `38` byte length, from `program+10` | Desktop shape. High |
| `40` | `03` DS | `48` pointer, `50` byte length, from `program+20` | Desktop shape. High |
| `58` | `04` HS or `17` AS | `60` pointer, `68` byte length, from `program+28` | Desktop bytecode pair. Xbox AS tag; desktop AS is `18`. Tags high, mesh meaning corroborated |
| `70` | `05` GS | `78` pointer, `80` byte length, from `program+18` | Desktop shape. High |
| `88` | `08` blend | `8c` 0x148 bytes, two BOOLs followed by eight 0x28-byte RT blend records | Desktop `D3D12_BLEND_DESC` shape. High |
| `1d8` | `09` sample mask | `1dc` u32 `0xffffffff` | Desktop. High |
| `1e0` | `0a` rasterizer | `1e4` 0x2c bytes, `D3D12_RASTERIZER_DESC` | Desktop shape. High |
| `210` | `15` depth/stencil | `214` 0x38 bytes, `D3D12_DEPTH_STENCIL_DESC1`. Depth-bounds enable at `248`, alignment padding at `24c` | Desktop shape. High |
| `250` | `11` sample desc | `254` u32 Count, `258` u32 Quality, `25c` padding | Desktop shape, title lookups below. High |
| `260` | `0c` input layout | `268` element pointer, `270` u32 NumElements, `274` padding | Desktop shape. High |
| `278` | `0e` primitive topology type | `27c` u32 class from `0x1461edaac[record+1e]` for indices below `15`, else `4` | Desktop tag and width. Lookup value domain only partly resolved |
| `280` | `0f` RT formats | `284` eight u32 formats, `2a4` u32 NumRenderTargets | Desktop shape. Format numbers are zero-extended title bytes; Xbox formats may need remapping |
| `2a8` | `10` DSV format | `2ac` u32, zero-extended title byte `record+27` | Desktop shape. Xbox DXGI format extensions apply |

Tag stores are at `0x14086f0b3–0x14086f126`. The mesh branch beginning at `0x14086f2ce` retags VS when the stage exists and bits 56 and 57 at `stage+50` are both set. It retags HS at `0x14086f86f` only if that branch is taken and `program+28` is non-null. Absent stages still have a tag and a zero pointer/length. The stream contains no other subobjects. [Independent Scarlett mesh-tag observation](https://github.com/xcl-dev/xcl/issues/505)

- **Blend, rasterizer, depth/stencil.** Copies at `0x14086f316`, `0x14086f34e`, and `0x14086f371` read from `state+10` in title tables `0x1475a7ee0`, `0x1475a5080`, and `0x1475a58d0` respectively. The state layouts also match the field-by-field slot 55 construction below.
- **Samples and attachments.** The sample index is `(record[1d] & 0x7f) - 1` with byte wrapping. For index below `0x11`, Count is `1 << (table_byte_at_0x1461edb14[index*4] & 31)` and Quality is `u32_at_0x1461eda68[index*4]`. The default pair is `{1,0}`. RT formats come from `record+1f..26`. The count is the index of the last nonzero format plus one, or zero for an all-zero array. Use the same Xbox DXGI conversion as attachment creation, including the known depth/stencil extensions. [Depth format observations](boot-trace.md)
- **Input layout.** `0x14086fa70`, called at `0x14086f3d2`, filters the title's declarations against the first stage's input metadata, adjusts some slot indices, and can append declarations for required semantics, with input slot 31, byte offset zero and per-instance step rate 1 in the shown paths. Consume the resulting array. Each 0x20-byte element has a semantic name pointer at `+00` and u32 SemanticIndex, Format, InputSlot, AlignedByteOffset, InputSlotClass and InstanceDataStepRate at `+08/+0c/+10/+14/+18/+1c`. The builder emits a null pointer and zero count when the title layout or first stage is absent.
- **Shader bytes.** `0x14086f8e0` takes a stage record's pointer at `+08` and u32 size at `+20` for these callers. It fetches the byte span from the stage stream when the pointer is absent, and unwraps a title `0xdce7` envelope before handing the pointer/length to the device (length from envelope `+08`, decode call at `0x14086fa1e`). It performs no FourCC extraction. On a root-signature cache miss, the title calls this same stage helper for the first present stage at `0x142476f39`, then expects DXBC with a title `PRIV` chunk in `0x140fa09f0`. Inspect the actual container's chunk table. In verified ACCC-bearing shaders, the `ACCC` chunk payload is an `FSPX` v1 package and RDNA2 ISA follows the 0x24-byte prologue of the Code section (kind 6, section index 2 in the verified samples). Stripped `DXIL` with `NOBC` provides no portable shader IR. `PRIV` carries a lookup, and the embedded EXE samples also carry `XBCH` inside `DXIL/XDAT`. This call-site analysis does not establish ACCC coverage for every stage submitted by the title or establish the ISA location for every archive permutation. [Container evidence](shader-format.md) · [ACCC and XDAT layouts](rdna2-translator.md)

## Slot 55 — cached PSO variants

The Win64 call at `0x14247a5c2` is `(device, basePso, u32 overrideCount, overrides, iid, outPso)`. The cache entry stores the base pointer divided by two. The helper reconstructs the same pointer for the exact match, calling its vtable slot 1 (`AddRef`) at `0x14247a09e`. On a state mismatch it passes that pointer as the base and compares cached rasterizer, depth/stencil and blend state keys to determine which overrides to emit.

Every record is **0x14c bytes**, with a u32 type at `+00` and a type-specific payload at `+04`. Unwritten bytes can contain stack data. The count is independent of the type values. The types below are local to this Xbox ABI. Evidence is the construction in `0x142479f40`, with the array and count passed at `0x14247a5af–0x14247a5c2`.

| Type | State | Descriptor offsets and payload | Confidence |
|---:|---|---|---|
| `0` | Depth/stencil | DWORDs at `+04/+08/+0c/+10` are DepthEnable, DepthWriteMask, DepthFunc, StencilEnable. Read/write masks are bytes at `+14/+15`. Front/back `D3D12_DEPTH_STENCILOP_DESC` records at `+18/+28` each contain FailOp, DepthFailOp, PassOp, Func. Payload matches the 0x34-byte desktop `D3D12_DEPTH_STENCIL_DESC`. | High |
| `1` | Rasterizer | Eleven DWORDs at `+04..+2c` match `D3D12_RASTERIZER_DESC` in order: FillMode, CullMode, FrontCounterClockwise, signed DepthBias, float DepthBiasClamp and SlopeScaledDepthBias, DepthClipEnable, MultisampleEnable, AntialiasedLineEnable, ForcedSampleCount (0), ConservativeRaster. | High |
| `2` | Blend | AlphaToCoverageEnable and IndependentBlendEnable at `+04/+08`. Eight RT entries at `+0c + i*0x28` contain DWORD BlendEnable, LogicOpEnable (0), SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha, LogicOp (4), then byte RenderTargetWriteMask at RT `+24`. Matches desktop `D3D12_BLEND_DESC`. | High |
| `5` | Auxiliary depth/stencil override | Emitted immediately after type 0 on an additional packed depth-state flag. Observed writes are zeros at `+04..+13`, the same two stencil-mask source bytes at `+14/+15`, and zeros at `+16..+19`. | High for writes and condition. Runtime meaning unresolved |

A variant must preserve the base shaders, root signature, attachments and unmodified state. The title stores any non-null result as the PSO it will bind. For an unsupported variant, set `*outPso = NULL` and return an ordinary failure such as `E_NOTIMPL`. The slot 55 HRESULT passes through `0x144e9b660` and is then discarded. That helper separately handles selected DXGI errors (`0x887a0005/6/7/20`). The branch at `0x1424799d2–0x1424799d5` tests the returned pointer, so success with null also reaches slot 86, and failure with a non-null output does not. Exact cache hits skip both creation calls. This fallback is statically verified for this helper. Slot 86 itself needs a non-null PSO on success.

## PSO object and list recording

| PSO field or slot | Observed contract | Evidence and confidence |
|---|---|---|
| `+10..+2f` | 32 readable bytes copied to list `+544..+563` before the fast/slow branch. The PSO pointer requires 16-byte alignment for the aligned loads. | `0x140032786–0x140032799`, compute `0x14248c700–0x14248c712`. High |
| `+10..+2b` | Seven DWORDs emitted verbatim into the inline command buffer. The cursor advances by 0x1c and list byte `+140` is set. The last DWORD at PSO `+2c` is copied to the list shadow only in these paths. | `0x140033be2–0x140033c01`, `0x14248c9d6`, `XboxBvhBuilder+0xc59e`. High |
| `+20` DWORD, bit 20 | Mirrored to list byte `+141` by the inline branch. When the alternate inline dispatch encoding is selected, this bit selects `0x4002e800` vs `0x4002e804`. | `0x140033c09–0x140033c11`, `0x14013e3ec–0x14013e44e`. High for bit use. Hardware meaning unresolved |
| Vtable slot 1, `+08` | `AddRef()` on a cached exact match. | `0x14247a09e`. High |
| Vtable slot 6, `+30` | `SetName(LPCWSTR)` on a BVH compute PSO, return discarded. | `XboxBvhBuilder+0xc4f6`. High for call shape |

The seven inline DWORDs are opaque Xbox recording data. Their field/register mapping and the purpose of the eighth shadow DWORD are unresolved. For a fallback-only backend, return a 16-byte-aligned wrapper with readable zeroed state at `+10..+2f`, and keep the list cursor at or beyond both bounds (`+28`, `+30`) throughout recording. The graphics bind at `0x1400327b6` and compute bind at `0x14248c72e` then use list slot 25, which must unwrap and bind the real backend PSO. Keep the list shadow writable and initialize its inline flag bytes to zero. Valid inline recording would require real command words and the correct dispatch bit. The bit does not select the fallback. Preserve normal COM identity, reference counting, and naming on the wrapper. No additional PSO vtable calls were identified in these sampled paths.

## Rectangle-list topology

`0x11` at list slot 20 is Scarlett **rectangle list**. At `0x140032562–0x1400325ba` the title takes the topology from `ctx+0x1237d`, preserves `0x11` for the vtable fallback, and uses a table lookup for the inline form. It also retains `0x11` as its own pipeline-key class at `0x140032520` before the slot 86 builder's class lookup. These are distinct from the PSO's `PRIMITIVE_TOPOLOGY_TYPE` field. AMD identifies hardware topology 17 as `RECTLIST`. The desktop IA enum has no rectangle-list entry. A triangle backend needs rectangle expansion or equivalent rasterization preserving the three supplied vertices' coverage and interpolation. Forwarding the numeric value or issuing one ordinary triangle per three vertices loses rectangle coverage. [AMD primitive encodings](https://docs.amd.com/api/khub/documents/c5~stBbUxira9BW5SLTS8Q/content) · [Title boot observation](boot-trace.md)

## Runtime observation (d3d12_xs decoder, `shims/d3d12_xs/pso_stream.c`)

A capped boot decodes every slot 86 stream in the 15-tag layout (20 streams in 120 s).
All observed VS/PS stages are `DXBC` containers with chunks `SFI0,ISG1,OSG1,PSV0,HASH,DXIL,PRIV`
(no `ACCC`), about 1 KiB each, and **their `DXIL` chunks carry no LLVM bitcode** (`BC C0 DE`
absent). The backend therefore cannot compile them through dxil-spirv; the native code must be
found through the `PRIV` lookup (title `FSSM` packages, `crates/vispot-rdna2/src/fssm.rs`) and
translated. Observed: no mesh/amplification streams yet, topology class 3 (triangle), input
layouts of 0-2 elements, RT formats 26/28/29/87, DSV 0 or 20. `VISPOT_GFX_BACKEND=1` attempts
backend creation from the decoded stream (useful once SPIR-V injection lands).
