# Scarlett D3D12.X command-list slots

Slots are zero-based and addresses are preferred-image VAs in `game_scarlett_master.exe`. Evidence comes from bounded REA/Ghidra analysis of title call sites and the existing offline boot trace. The list created by device slot 73 uses IID `c3827890-4024-474c-98cf-645b51dc4874`. Confidence applies to the inferred method, separately from the observed call shape. The desktop column describes the corresponding operation. Object pointers, descriptors and GPU addresses can still need translation. [Title interface evidence](d3d12x-surface.md) · [Desktop interface declarations](https://raw.githubusercontent.com/microsoft/DirectX-Headers/main/include/directx/d3d12.idl)

| Xbox slot | Byte offset | Inferred method or signature (after `this`) | Desktop slot | Evidence | Confidence |
|---:|---:|---|---:|---|---|
| 9 | `0x048` | `HRESULT Close()` | 9 | `0x142478bcd`, `0x142478cc2` close newly created direct and compute lists and test the HRESULT. | High |
| 12 | `0x060` | `DrawInstanced(vertices, instances, firstVertex, firstInstance)` | 12 | `0x1400bff03` falls back from a draw record with four DWORD arguments. | High |
| 13 | `0x068` | `DrawIndexedInstanced(indices, instances, firstIndex, baseVertex, firstInstance)` | 13 | `0x1400bfe71` is the adjacent five-DWORD fallback on the same list, following indexed draw setup. | High |
| 14 | `0x070` | `Dispatch(x, y, z)` | 14 | `0x14013e415` passes the same three dimensions as the inline dispatch record. | High |
| 20 | `0x0a0` | `IASetPrimitiveTopology(topology)` | 20 | `0x1400325ba` is the fallback for a topology enum mapped through a byte table in the inline branch. | High |
| 21 | `0x0a8` | `RSSetViewports(count, viewports)` | 21 | `0x140033431` passes one viewport from state whose dimensions feed adjacent scissor calculations. | High |
| 22 | `0x0b0` | `RSSetScissorRects(count, rects)` | 22 | `0x140033403` submits one rectangle clamped to the viewport. | High |
| 23 | `0x0b8` | `OMSetBlendFactor(rgba)` | 23 | `0x140032a06` passes the address of a 16-byte graphics state cached immediately afterward. | Medium |
| 24 | `0x0c0` | `OMSetStencilRef(ref)` | 24 | `0x14003299b` passes the scalar used by the alternate stencil-state packet. | Medium |
| 25 | `0x0c8` | `SetPipelineState(pso)` | 25 | `0x1400327b6`, `0x14248c72e` replace the inline recording of state supplied by the selected graphics or compute pipeline. | High |
| 32 | `0x100` | `SetDescriptorHeaps(count, heaps)` | **28** | `0x144e4cac2` passes count 2 and an array of heap pointers, including the heap queried for its descriptor base during initialization. | High |
| 33 | `0x108` | `SetComputeRootSignature(signature)` | 29 | `0x14248c74a` switches an object selected alongside the compute PSO, before binding compute root arguments. | High |
| 34 | `0x110` | `SetGraphicsRootSignature(signature)` | 30 | `0x1400327c5` binds the root object associated with the selected graphics pipeline. | High |
| 35 | `0x118` | `SetComputeRootDescriptorTable(index, handle)` | 31 | `0x14248c825` passes a root index and a handle formed relative to the descriptor heap base. | High |
| 36 | `0x120` | `SetGraphicsRootDescriptorTable(index, handle)` | 32 | `0x14003223a` passes the graphics root index and heap-relative handle used by its inline branch. | High |
| 39 | `0x138` | `SetComputeRoot32BitConstants(index, count, data, offset)` | 35 | `0x14248c9b7` falls back from a variable-size block of compute root DWORDs. | High |
| 43 | `0x158` | `SetComputeRootShaderResourceView(index, va)` | 39 | `0x14248c8e5` falls back from an indexed two-DWORD compute root address. | Medium |
| 44 | `0x160` | `SetGraphicsRootShaderResourceView(index, va)` | 40 | `0x140032321` is the matching graphics root-address setter. | Medium |
| 45 | `0x168` | `SetComputeRootUnorderedAccessView(index, va)` | 41 | `0x14248c960` falls back from the second compute root-address range. | Medium |
| 46 | `0x170` | `SetGraphicsRootUnorderedAccessView(index, va)` | 42 | `0x1400323e0` falls back from the corresponding graphics root-address range. | Medium |
| 47 | `0x178` | `IASetIndexBuffer(view_or_null)` | 43 | `0x1400328b8` passes a GPU base, byte size and format `0x39` or `0x2a` in the optional view. | High |
| 48 | `0x180` | `IASetVertexBuffers(first, count, views)` | 44 | `0x140032960` passes a view array starting at slot zero. | High |
| 50 | `0x190` | `OMSetRenderTargets(count, rtvs, contiguous, dsv)` | 46 | `0x140033311` passes a count, handle array, zero and an optional depth handle while updating attachment state. | High |
| 51 | `0x198` | Candidate `ClearDepthStencilView` | 47 | Follows the observed +4 shift from slot 32 through slot 50 and the independently reported console ordering. | Provisional |
| 52 | `0x1a0` | Candidate `ClearRenderTargetView` | 48 | Same shift, with independent observation of slot 52 as the RTV clear on an older Scarlett layout. | Provisional |
| 53 | `0x1a8` | Candidate `ClearUnorderedAccessViewUint` | 49 | Same shift, with independent observation of slot 53 as the integer UAV clear on an older Scarlett layout. | Provisional |
| 54 | `0x1b0` | Candidate `ClearUnorderedAccessViewFloat` | 50 | Follows the observed +4 shift and the independently reported console ordering. | Provisional |
| 61 | `0x1e8` | `ExecuteIndirect(signature, maxCount, argBuffer, argOffset, countBuffer, countOffset)` | **59** | `0x140094446` uses the current list, a shared command signature, max count 1, a resource and computed byte offset, and zero count-buffer arguments. | High |
| 70 | `0x230` | `OMSetDepthBounds(min, max)` | 62 | `0x140033390` passes two scalar floats with the default pair `0.0, 1.0`. | High |
| 71 | `0x238` | Likely `Write32BitValueBottomOfPipeX(u64 va, u32 value, u32 flush, u32 flags)` | 66 via adapter | `0x144ed46a3` passes the frame counter and a 64-bit address into a three-bank DWORD table. The table comes from the `XMemVirtualAlloc` arena initialized at `0x1424786b9`. | High for the DWORD marker, medium for bottom-of-pipe semantics |
| 75 | `0x258` | Unidentified graphics state toggle `(bool enabled)` | — | `0x14003281a` submits a pipeline-derived bit when that bit changes. | Low |
| 126 | `0x3f0` | `RSSetShadingRate(rate, combiners)` | 77 | `0x140032638` unpacks a rate and two combiner-like DWORDs from packed graphics state. | Medium |
| 131 | `0x418` | Likely cache acquire or flush `(u32 control, u32 flags, base, u64 range)` | — | `0x142478bbf` passes `(0xc3c0, 0x80020000, 0, 0xffffffffff00)`. `0x142478cb4` uses `(0xc380, 0x20000, 0, 0xffffffffff00)` for compute. `0x141560994` also issues it on an active graphics list with `0xc280`. | High for arguments, medium for cache synchronization |
| 132 | `0x420` | Possible second cache operation `(u32 control, 0, base, u64 range)` | — | `0x142478b9e` and `0x142478c93` pass `0x700000` and `0x100000` respectively, with the same zero base and aligned limit as 131. | High for arguments, low for semantics |
| 139 | `0x458` | `HRESULT ResetX(allocator, arg2, arg3)` | 10 via adapter | `0x142474cce` checks HRESULT. `0x140188430` registers the allocator callback, and `0x142474be0` passes that same allocator object to reset a list popped from the pool. Both trailing arguments are zero. | High for reset and allocator, unresolved trailing types |
| 142 | `0x470` | Unidentified graphics state setter `(u64 value)` | — | `0x1400329e3` submits a changed 64-bit pipeline-dependent value whose cached default is all ones. | Low |

## Shim implications

- Use an explicit Xbox slot map. Slot 32 needs the descriptor-heap wrapper and shadow-heap binding. Root and IA bindings also need the handle or GPU VA translation appropriate to the argument. The four clear candidates still need title call-site confirmation. [Independent console base-list observations](https://github.com/xcl-dev/xcl/blob/main/HANDOFF.md#presentx-frame-pacing-the-console-command-list-layout-session-5-2026-11-21-fortnite-is-the-next-test-title)
- Slot 71 needs a GPU-ordered marker write. For a mapped GPU destination, translate the title address and record a one-element desktop `WriteBufferImmediate` with `MARKER_OUT` for the observed zero flags, subject to verification of ordering. If the marker lives in CPU-only memory, preserve completion ordering before publishing it there. The previous desktop slot 71 forward reached `ExecuteMetaCommand` and asserted. [Desktop marker modes](https://raw.githubusercontent.com/microsoft/DirectX-Headers/main/include/directx/d3d12.idl#L3873) · [Independent retail layout observations](https://github.com/xcl-dev/xcl/blob/main/HANDOFF.md#retail-game-bring-up-2026-11-23)
- Slots 131 and 132 need separate Xbox handlers that log the full observed argument tuple. A no-op can cover the startup calls for a boot probe because the title ignores their returns and tests only `Close`. Slot 131 also occurs on an active list and likely needs a backend memory barrier there. Its startup control words match GFX10 `GCR_CNTL` bits for GL2 writeback/invalidate and GL1, GLV and GLK invalidation, with an extra GLK writeback bit for direct lists. Slot 132 control words resemble GFX10 release cache bits. The exact ordering and scope of both calls remain open. [Mesa GFX10 packet fields](https://chromium.googlesource.com/chromiumos/third_party/mesa/+/refs/heads/stabilize-13982.70.B-chromeos-amd/src/amd/registers/pkt3.json#376) · [Linux GFX10 acquire sequence](https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/amd/amdgpu/gfx_v10_0.c#L9026)
- For the observed slot 139 call, unwrap the supplied allocator and run the existing backend list reset path with a null initial PSO. Return the backend HRESULT and reset wrapper recording state upon success. The value seen in the boot log is the allocator object pointer.

## Official slot map (GDKX audit, 2026-11-28)

Source: the owner's licensed GDKX (`target/gdkx/include/d3d12_xs.h`, gitignored,
reference only). Each Xbox object starts with a pointer to a
`*_Function_Table`; versioned tables nest their predecessor first. A graphics
list is `D3D12GraphicsCommandList8_Function_Table` (150 slots). The device is
`D3D12Device11` (139 slots) and the queue `D3D12CommandQueue` (38 slots).
Slot numbers below are table indices (byte offset = 8 x index). Only slots that
VIspot wires, or that the title was seen calling, are listed.

**Command list**

| Slot | Official method | VIspot before the audit | Now |
|---:|---|---|---|
| 0-25 | IUnknown/Object, Close, Reset, ClearState, Draw*, Dispatch, copies, IASetPrimitiveTopology, RS*, OMSetBlendFactor/StencilRef, SetPipelineState | same as desktop | unchanged |
| 26 | ResourceBarrier | trace (never called) | `list_barrier` |
| 27 | ExecuteBundle | trace | desktop 27 |
| 28-31 | BeginQuery, EndQuery, ResolveQueryData, SetPredication | 28/29 trace; **30 = ResourceBarrier, 31 = ExecuteBundle (wrong)** | trace (never called by the title; VIspot's own tests record desktop 28/29 through this wrapper) |
| 32-54 | SetDescriptorHeaps .. ClearUnorderedAccessViewFloat | desktop index - 4 | unchanged (51/52 clears confirmed) |
| 55 | DiscardResource | trace | desktop 51 |
| 56-58 | SetMarker, BeginEvent, EndEvent | trace | desktop 56-58 |
| 61 | ExecuteIndirect | yes | unchanged |
| 62 | CopyMemoryToMemoryX | trace | trace |
| 69 | FlushPipelineX | trace | trace |
| 70 | OMSetDepthBoundsX | desktop OMSetDepthBounds | unchanged |
| 71 | Write32BitValueBottomOfPipeX(dst, value, flush, flags) | yes | unchanged |
| 72 | Write64BitValueBottomOfPipeX(dst, value, flush, flags) | **always wrote a CPU timestamp** | flags 0 = value, 1 = GPU timestamp, 2 = system timestamp (QPC). The title only uses flags 1. |
| 73/74 | Wait32/64BitValueX(addr, comparison, ref, flags) | WaitOnMemory (parent, 9beb3d1) | unchanged |
| 75 | SetPixelShaderDepthForceZOrderX | trace (called) | trace |
| 80 | DispatchX | trace | trace |
| 100 | DispatchMeshX | trace | trace |
| 126 | RSSetShadingRate | desktop | unchanged |
| 129 | DispatchMesh | yes (1097cd2) | unchanged |
| 131 | SyncTopOfPipeX(D3D12XBOX_SYNC_FLAGS, control, base, size) | "cache op", UAV barrier | unchanged by default; `VISPOT_SYNC_X=1` = full global barrier |
| 132 | SyncBottomOfPipeX(same) | "cache op", no-op | unchanged by default; `VISPOT_SYNC_X=1` = full global barrier |
| 137/138 | Write32/64BitValueBottomOfPipe2X | trace | trace |
| 139 | ResetX | yes | unchanged |
| 140 | ResourceBarrierX | trace | trace |
| 142 | OMSetSampleMaskX | trace (called with mask ~0) | trace |
| 146 | Barrier (enhanced) | yes (cb141a1) | unchanged |
| 148 | AllocateFromCommandAllocatorX | trace | trace |

The title calls 131 with `0xc3c0` (K/GL0/GL1/GL2 invalidate, GL2 writeback)
and control `0x80020000`, and 132 with `0x700000` or `0x100000` (VS/PS/CS
partial flushes). Making both full global barriers did not cure the black UI:
in 9 boots only 2 were good, against 2 of 2 without them. That suggests
timing-sensitive ordering elsewhere, so the barrier stays opt-in.

The enhanced-barrier records match desktop (struct layouts, sync and access
bits). One difference: the Xbox `D3D12_BARRIER_LAYOUT` has `PRESENT = 31` and
`DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE = 32`, where desktop has
`PRESENT = COMMON = 0` and the latter at 31. vkd3d-proton maps unknown layouts
to the resource's common layout, so this does not discard contents.

**Device** (`D3D12Device11`): 8 CreateCommandQueue, 9 CreateCommandAllocator,
10/11 Create{Graphics,Compute}PipelineState, 12 CreateCommandList, 14-24 heaps
and views, 25 GetResourceAllocationInfo, 27 CreateCommittedResource, 36
CreateFence, 38 GetCopyableFootprints, 41 CreateCommandSignature, 43
GetAdapterLuid, 44 CreatePlacedResourceX, 48 CreateCommandQueueX, **55
CreateDerivedGraphicsPipelineStateX**, **57 DeserializeGraphicsPipelineStateX**
(our "slot-57 native PSO"), 60 CreateGraphicsPipelineStateX, 61 CreateSamplerX
(our `dev_probe_61`), 62 CreateComputePipelineStateX, 64
RegisterCustomFenceLocationX, **67 DeserializeComputePipelineStateX** (our
"slot-67 native PSO"), **70 CreatePlacedRawShaderResourceViewX** (our "SRV by
VA"), 73 CreateCommandListX, 74 RegisterPagePoolX, 79/80
Schedule/WaitFrameEventX, 86 CreatePipelineState (our "slot-86 stream"), 108
GetResourceAllocationInfo2, 127 CreateCommittedResource3, 133
CreatePlacedResourceX1. Every slot VIspot wires matches the semantics it
implements.

**Queue**: 10 ExecuteCommandLists, 11 SetMarker, 12 BeginEvent, 13 EndEvent,
16 Signal, 17 Wait, 18 GetTimestampFrequency, 23/24 SuspendX/ResumeX, 25
SignalX, 31 CopyPageMappingsBatchX, 32 PresentX, 34 Signal2X, 35
ExecuteCommandLists2X, 37 WaitX. Slots 11/12 are SetMarker/BeginEvent, not
"Xbox-only methods" as the queue code comment says.

**Fence**: 8 GetCompletedValue, 9 SetEventOnCompletion, 10 Signal, 11
GetCreationFlags, **12 GetGpuAddressX** (our
`fence_completed_value_address`). **Allocator**: 9 SetAllocatorCallbackX.
**Descriptor heap**: 8 GetDesc, 9/10 CPU/GPU start, 11
GetSamplerBorderColorTableX. **PSO**: 11 GetInformationX, 12 SetOptionX, 13
PatchShadersX.
