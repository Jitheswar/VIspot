# vkd3d-proton SPIR-V injection

VIspot builds vkd3d-proton 3.1 at commit `4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1` and applies a local LGPL-2.1-or-later patch. The hook runs at `vkd3d_shader_compile_dxbc`, after vkd3d has created the root-signature layout. It hands vkd3d an owned SPIR-V module and uses the normal Vulkan shader-module, PSO and cache paths. Stock DXBC and DXIL use the existing translator. [Upstream release](https://github.com/HansKristian-Work/vkd3d-proton/releases/tag/v3.1), [VIspot patch](../third_party/vkd3d-proton/spirv-injection.patch).

## Bytecode contract

Pass a DXBC container as `D3D12_SHADER_BYTECODE`, with one chunk tagged `VSPV`. Use a normal DXBC v1 envelope with an updated total size and chunk offsets. The pinned parser ignores the DXBC checksum. Preserve the stage's input and output signature chunks (`ISGN`/`ISG1`, `OSGN`/`OSG1`/`OSG5`) when present. The graphics PSO still uses these signatures for input-layout matching, stage linkage checks and blend validation. A signature-free VS is suitable for a procedural draw with an empty input layout. Pass the actual `ID3D12RootSignature` explicitly, created from the title's deserialized/serialized root signature as needed. [Graphics and root-signature setup](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d/state.c), [DXBC parser](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d-shader/dxbc.c).

The `VSPV` payload is little-endian and consists of 32-bit words.

| Words | Meaning |
| --- | --- |
| 0 | ABI version, currently `1` |
| 1 | Number of descriptor relocations |
| Next six per relocation | SPIR-V word index of the `DescriptorSet` literal, word index of the `Binding` literal, descriptor kind, register space, D3D register number, exact binding flags |
| Remainder | SPIR-V module starting at its magic word |

Both literal indices are zero-based from the SPIR-V magic. Each points to the final operand of a four-word `OpDecorate` on the same variable. Both literals initially hold `0xffffffff`. vkd3d selects a binding by kind, space, register range, exact flags and stage visibility. An unmatched binding or malformed payload fails compilation. A zero-record module can use fixed decorations when the producer already knows the layout.

| Value | Kind or flags |
| --- | --- |
| Kind `1` / `2` / `3` / `4` | CBV `b#` / SRV `t#` / UAV `u#` / sampler `s#` |
| Flags `0x09` | Table CBV or texel-buffer SRV/UAV |
| Flags `0x0a` | Table image SRV/UAV or sampler |
| Flags `0x29` | Table raw SSBO SRV/UAV, when the live layout exposes it |
| Flags `0x01` | Push-descriptor CBV |
| Flags `0x02` | Static sampler |

V1 accepts vertex, fragment and compute modules with a single entry point named `main`. Compute uses literal `OpExecutionMode LocalSize`. It rejects the opt-in `VK_EXT_descriptor_heap` layout and root signatures whose push data spills to a uniform buffer. The hook does basic framing, entry-point and relocation checks. The producer must validate the complete module with `spirv-val --target-env vulkan1.3`, supply the necessary device features and produce SPIR-V compatible with the actual PSO. The producer owns shader-specific fixups and PSO-dependent shader semantics.

## Binding and root-data layout

On the legacy binding path, both Vulkan descriptor sets and `VK_EXT_descriptor_buffer` expose the same SPIR-V model of bindless descriptor arrays. Each bindless set takes its number from its zero-based index in `legacy.set_info[]`. Its descriptor array is at binding `popcount(extra-binding flags)`. The low bindings hold auxiliary storage buffers when present. Samplers are added first. Resource sets may combine SRV/UAV/image/texel and CBV bindings through mutable descriptor types or split into typed and raw sets. Static samplers get the next set after the bindless sets, with bindings in static-sampler order. A push-descriptor set, if required, follows the static-sampler set. Use relocation records to get the live set and binding numbers. [Bindless and root-signature layout implementation](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d/state.c).

On the descriptor-buffer path, vkd3d binds the resource heap as descriptor buffer 0 and the sampler heap as descriptor buffer 1. It supplies the per-set **byte** offsets to `vkCmdSetDescriptorBufferOffsetsEXT`. SPIR-V still indexes descriptors in **elements**. For a table register `r`, the array index is `table_base + range_offset + (r - BaseShaderRegister) + dynamic_register_offset`. The decoded GPU table handle supplies `table_base`. Derive `range_offset` from the root signature, including `D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND`. Direct indexing of an SM 6.6 heap starts with the shader's heap index and adds no table base. [Binding commands](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d/command.c), [Upstream resource remapping](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d-shader/dxil.c).

The global root-data block is packed in three passes.

1. Raw-address root descriptors first, eight bytes each in root-parameter order. Root SRV/UAV use buffer device addresses on the legacy path. Root CBV normally uses BDA outside NVIDIA/Qualcomm, where it normally uses a push uniform-buffer descriptor. `VKD3D_CONFIG=force_raw_va_cbv` selects the BDA variant on both. Push descriptors occupy consecutive bindings starting at zero and contribute no bytes to this block. Static table CBVs can receive additional hoisted push bindings, while ordinary table access still uses the bindless range.
2. Root constants next in root-parameter order, with each parameter occupying `4 * Num32BitValues` bytes.
3. One 32-bit base index per descriptor table, in table order. For table ordinal `t`, the byte offset is `8 * raw_root_descriptor_count + 4 * (total_root_constant_words + t)`. Count all raw descriptors, constants and tables in the root signature even if the shader uses only some of them.

Upstream SPIR-V uses a `Block` structure in `PushConstant` with explicit member `Offset` decorations. It represents each BDA as `uvec2` and root constants/table bases as `uint` members or an array with `ArrayStride 4`. A producer can use any Vulkan-compatible layout with matching byte offsets. BDA requires explicit physical-storage-buffer loads/stores with the correct alignment. Above `maxPushConstantsSize`, upstream instead lowers the block to a push UBO at the binding following push descriptors. The producer fixes storage classes and root-data offsets when generating the module. [Root-constant emission in the pinned dxil-spirv submodule](https://github.com/HansKristian-Work/dxil-spirv/blob/8b48f0e0392d76be4fdcea2a3ba3ea99dddaae5b/dxil_converter.cpp#L2978).

For resource variables, upstream emits `DescriptorSet` and `Binding`, uses separate sampler and image descriptors, and uses `NonUniform` plus the appropriate descriptor-indexing capabilities for divergent indices. Typed buffer SRVs and UAVs use `OpTypeImage` with dimension `Buffer`, while raw SSBOs use `StorageBuffer` blocks. Table CBVs can be UBOs or SSBOs depending on the live layout. On some devices the typed or SSBO offset buffer supplies per-descriptor alignment corrections. Exact flags select set/binding only, so consumers must handle these layout differences, offsets and UAV counter lowering explicitly before enabling general buffer translation. The fixtures use aligned, zero-offset typed views. For VS/PS linkage, upstream uses signature registers as `Location`, the first occupied lane as `Component` for packed variables, and `BuiltIn` for system values such as `Position` and `VertexIndex`. Match interpolation decorations and use RT slot numbers as fragment output locations. Dual-source blending uses location zero with separate `Index` decorations. [Resource and interface emission](https://github.com/HansKristian-Work/dxil-spirv/blob/8b48f0e0392d76be4fdcea2a3ba3ea99dddaae5b/dxil_converter.cpp), [Layout-specific resource lowering](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d-shader/dxil.c).

The separate `VK_EXT_descriptor_heap` path attaches `VkShaderDescriptorSetAndBindingMappingInfoEXT` to each stage. In its table mapping, virtual set = table ordinal and binding = range-relative descriptor index including the range offset. The mapping reads the table base from push data and adds the byte stride/heap offset for the relevant resource class. The global heap and pushed root addresses have separate virtual sets. To exercise VSPV V1 use the default v3.1 legacy binding path. [Heap mapping implementation](https://github.com/HansKristian-Work/vkd3d-proton/blob/4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1/libs/vkd3d/state.c).

## Integration and verification

- `vispot-rdna2` emits the stage SPIR-V targeting the PSO root-data layout, descriptor classes and SPIR-V linkage. Emit descriptor relocations after assembly/optimization has assigned final word positions. Cache translated modules with the root signature, translator ABI and any variant that changes offsets, resource types, or PSO-dependent semantics.
- `d3d12_xs` wraps translated VS/PS/CS as VSPV, keeps the applicable original reflection chunks, and forwards the backend root signature, render state and bytecode through its desktop-shaped PSO call. Ordinary DXIL stages may use the ordinary compiler if their SPIR-V interfaces agree with the injected stages. Keep the existing descriptor-heap and root-parameter command-list flow.
- `scripts/build-vkd3d.sh` builds the patched DLL pair under `target/vkd3d-build/x64`. `--stock` builds the same revision without the patch under `target/vkd3d-build-stock/x64`. The launcher defaults to the complete repo pair, then the system pair. `VISPOT_VKD3D_DIR` takes precedence, and `VISPOT_VKD3D_REPO=0` selects the system default.
- `tests/win/run.sh` runs the existing Windows smoke suite. `tests/win/spirv/run.sh` assembles and validates the hand-written SPIR-V, then uses D3D12 to draw a triangle into an offscreen render target and dispatch a compute shader. The readback checks the center and clear-corner pixels and checks the integer written through the UAV table range. The compute PSO also checks rejection of a mismatched entry-point stage and an unresolved descriptor relocation.

The installed, pinned stock, and patched backends each passed the nine Windows smoke tests on the development host. The VSPV test passed on the NVIDIA adapter with descriptor buffers enabled and with `VKD3D_DISABLE_EXTENSIONS=VK_EXT_descriptor_buffer`. Readback produced center RGBA `(64, 255, 0, 255)`, clear corner `(0, 0, 255, 255)`, and compute value `0x10491ac1`. Enabling the Vulkan validation layer caused stock and patched vkd3d to fault in Wine's `vkGetPhysicalDeviceProperties2` before PSO creation. SPIR-V Tools validation and the GPU readbacks ran successfully.
