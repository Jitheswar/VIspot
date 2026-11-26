# Scarlett D3D12.X surface and inline recording

**Verdict:** High confidence that a COM-only passthrough cannot run these binaries as-is. The title, FidelityFX and XboxBvhBuilder all record command words through pointers embedded in Xbox command-list objects. All three also call into vtables, including fallback paths for some of the same operations. An Xbox-compatible COM/object-layout shim is necessary. A shim that leaves fast recording enabled must also consume or translate the resulting Xbox command stream. A software shim that forces the observed fallback branches is worth testing first. The sample does not establish that every operation has such a branch, that the stream is entirely native RDNA2 PM4, or that a general PM4 interpreter is required.

Scope: read-only inspection of three PE files in the game dir. Addresses are preferred-image VAs (EXE base `0x140000000`, each DLL base `0x180000000`). Vtable offsets are byte offsets. No execution, runtime tracing, or archive inspection was performed. The game dir has no `d3d12_xs.dll` to inspect.

## Export calls and parameter blocks

| EXE import | IAT slot | Jump thunk | Identified caller(s) |
|---|---:|---:|---:|
| `D3D12XboxCreateDevice` | `0x146793c18` | `0x145f3fd80` | `0x1424785b7` |
| `D3D12ConfigureVirtualMemoryX` | `0x146793c08` | `0x145f3fd60` | `0x141e1cfe0` |
| `D3D12SerializeVersionedRootSignature` | `0x146793c10` | `0x145f3fdb0` | `0x14247fc80`, `0x1455ac80a` |

The executable-section scan checked direct RIP-relative IAT calls/jumps, rel32 calls/jumps to the thunks, and candidate RIP-relative references to the slots and thunks. Disassembly confirmed the sites above. All three images have empty delay-import directories. This counts statically visible references, without assuming coverage of computed addresses or runtime resolution.

### `D3D12XboxCreateDevice`

At `0x142478564–0x1424785b7`, the four Windows x64 register arguments are:

| Register | Value |
|---|---|
| `RCX` | `NULL` (the public sample also passes null) |
| `RDX` | `&[rsp+0x1b0]`, parameter block |
| `R8` | IID at `0x1461e0638`, `5405c344-d457-444e-b4dd-2366e45aee39` (`ID3D12Device11`) |
| `R9` | `&[0x1475df048]`, global output pointer |

The caller clears 0x50 bytes via 32-byte stores at offsets `0x00`, `0x20` and `0x30`, with overlap. This is the observed initialized extent. The runtime's formal structure size was not recovered.

| Offset | Width | Observed value |
|---|---:|---|
| `+0x00` | u32 | `0x00020004` (consistent with the SDK version field in the public sample) |
| `+0x08` | u32 | `0x00100000` (1 MiB if measured in bytes) |
| `+0x20` | u32 | zero-extended byte from `0x14a943957` |
| `+0x24` | u32 | zero-extended byte from `0x14a943958` |
| `+0x28` | u32 | `1` |
| `+0x3c` | u32 | `0x20` |
| Other bytes through `+0x4f` | | zero |

Field names and flag meanings beyond the version inference are unresolved. In particular, the stores do not identify a switch for fast semantics. A negative return branches at `0x1424785c7`. On success the pointer is copied into eleven additional globals, including `0x148759d00`, and passed to the named `XboxBvhBuilder(ID3D12Device11*, bool)` constructor at `0x14247944f`. The IID matches the desktop declaration, and the object still has Xbox-specific call sites. [DirectX-Headers device IID](https://raw.githubusercontent.com/microsoft/DirectX-Headers/main/include/directx/d3d12.idl#L6409) · [Public Xbox create-device sample](https://github.com/microsoft/DirectML/blob/master/Samples/HelloDirectML/main.cpp)

### `D3D12ConfigureVirtualMemoryX`

At `0x141e1cfa0–0x141e1cfe0`, the caller clears 0x20 bytes at `[rsp+0x30]`, writes a u32 at `+0x04`, and passes the block in `RCX`. No other arguments are explicitly set up for this call. The value at `+0x04` is `2 + (((RSI >> 12) + 0x3fffff) >> 22)`. The intervening helper at `0x144da2350` returns its argument unchanged. For the Boolean-like values 0 and 1 from `0x140075140`, `RSI` is 24 or 16 GiB and the field is 4 or 3, respectively. A negative return hits `int3`. The next call at `0x141e1d00a` is `XMemVirtualAlloc(NULL, RSI, 0x20402000, 0x21, 4)`. This gives a concrete size relationship, while the meaning of the configuration field and the runtime's formal type remain open.

## COM calls and Xbox object layout

Device and queue frequencies below are a scoped static tally. The scan selected 72 unwind ranges from RIP-relative references to known creation-output globals and queue wrappers, then propagated simple register copies and vtable loads. It misses indirect aliases, register spills, interprocedural flows and some tail calls. The list tally comes from the five verified EXE recording functions `0x140032130`, `0x140032520`, `0x14013e340`, `0x14248c2a0`, and `0x14248c6b0`. Counts are instruction sites, with no implication about frequency in gameplay.

| Receiver | Most frequent observed offsets | Representative evidence |
|---|---|---|
| Device, 89 traced sites | `+0x78` (10), `+0x230` (6), `+0x148/+0x428/+0xc0` (5 each), `+0x48/+0x180` (4 each) | `0x142478813/853/893/8d3` call `+0x180` with the standard queue IID and distinct outputs. `0x14247878a` creates the first queue via `+0x40`. `0x142478b2d` requests a command allocator via `+0x48`. `0x14247954e` uses the command-signature IID at `+0x148`. |
| Queue, 10 traced sites | `+0x10` (5), `+0x100` (2), `+0x90/+0xb8/+0xc0` (1 each) | On the `+0x40` creation result, `0x14248b68a` and `0x14248d847` call `+0x100` with zeroed argument registers. `0x14249009f/b4` call `+0xb8/+0xc0`. Queue submission remains to be identified. |
| EXE command list, five sampled functions | `+0xc8` (3), `+0x108/+0x118/+0x120/+0x138/+0x158/+0x168` (2 each) | `0x14248c465/528/5a6` call `+0x118/+0x158/+0x168` when inline recording is out of space. `0x14013e415` tail-jumps through `+0x70` with three dimension-like u32 arguments. |

Device `+0x248` at `0x142478b71/c70` takes a descriptor pointer, command allocator, zero fourth argument, IID and output. It returns a list that immediately receives `+0x420`, `+0x418`, and `+0x48` calls. The requested IID is `c3827890-4024-474c-98cf-645b51dc4874` at `0x1461e0668`. Its full value differs from the desktop `ID3D12GraphicsCommandList6` IID. The EXE separately contains the standard base list IID at `0x1461ecfa0`. The BVH imports explicitly name list versions 4, 6 and 8. Preserve and trace the actual IID and slot layout at each boundary. [Desktop list interfaces](https://raw.githubusercontent.com/mingw-w64/mingw-w64/master/mingw-w64-headers/include/d3d12.h#L21818)

### Direct recording in the title

```asm
0x14003258a  mov rax, [r14+0x18]      ; write cursor
0x14003258e  cmp rax, [r14+0x30]      ; bounds check
0x140032592  jae 0x1400325b4
0x140032596  mov dword ptr [rax], 0xc000b600
0x1400325a7  mov dword ptr [rax+4], ecx
0x1400325aa  add rax, 8
0x1400325ae  mov [r14+0x18], rax
0x1400325ba  call qword ptr [rax+0xa0] ; fallback after reloading the vtable
```

The first payload comes from a byte table and the fallback receives the topology-like enum. `0x140032982` similarly stores `0xc000b800` with a payload and advances by 8. Both are literal type-3-shaped headers outside the selected opcode set below. Their Scarlett meanings are unverified.

- **Object-provided words.** `0x14248c436` loads `[list+0x344+4*index]`. `0x14248c44c–456` writes the word and a u32, then advances by 8. `0x14248c4fc–51c` writes an object-provided word and a u64, then advances by 12. Both compare the fetched word with `0x3fffffff` and set `[list+0x140]` when the top bits are clear.
- **Three-dimensional dispatch-shaped record.** `0x14013e3ec–44e` compares the cursor against `[list+0x28]`, then writes `0x4002c400` or `0x4002e800 + 4*([list+0x141]&1)` followed by three u32 arguments. It advances by 16 and clears `[list+0x140]`. The alternate branch passes those same arguments through slot `+0x70`, which matches desktop `Dispatch` by signature and offset.
- **State writes.** `0x14248c705/712` copies two 16-byte vectors into `[list+0x544]` and `[list+0x554]` before the corresponding cursor check. A fallback experiment still needs compatible writable object state.

## Middleware corroboration

**FidelityFX.** Its sole `d3d12_xs` import is `D3D12CreateRootSignatureDeserializer` (IAT `0x180028340`, call `0x180004f88`). The call passes a blob pointer, size, standard `ID3D12RootSignatureDeserializer` IID (`34ab647b-3cc8-46ac-841b-c0965645c046`) and a stack output. It calls `+0x18` on the result and then reads the returned root-signature description. Nearby device-style calls use `+0x80`, `+0x148`, `+0x218` and `+0x1f0`. The DLL's five exports are code, including `ffxDispatch` at `0x1800019f0`. That entry tail-jumps through an internal interface at `+0x38`.

- In the recording code, `0x180006700–72c` loads the cursor and bound at `+0x18/+0x30`, copies an object-provided word from `+0x344+4*index` and a u64, and advances by 12. The fallback at `0x180006738` calls list slot `+0x148`. Six other sampled fallbacks use `+0x118`.
- At `0x1800067b8–81b` it writes the same two dispatch encodings as the title, followed by three u32s, updates the cursor by 16, and clears `+0x140`. The slow branch calls `+0x70` at `0x18000682e`. An alternate branch uses `+0x1e8` at `0x1800067ac` with a different argument layout.

**XboxBvhBuilder.** Its sole `d3d12_xs` import is `D3D12SerializeVersionedRootSignature` (IAT `0x180024250`, call `0x18000c32f`). It copies a 0x30-byte descriptor, ORs `0x03000000` into the dword at `+0x28`, and passes the copy, blob-output pointer and a null error-output pointer. It then uses the blob's `+0x20/+0x18` slots and device `+0x80` with the standard root-signature IID. All twelve exports are code.

- The title calls the named `CopyRaytracingAccelerationStructure` export at `0x140bd9709` with a command list. In the DLL the export at `0x180021980` tail-jumps to `0x18000c550`; this gives parameter provenance for the direct writes.
- `0x18000c59e–5c7` reads `[list+0x18]`, compares against `[list+0x30]`, copies 28 bytes from pipeline state, advances the cursor and sets `[list+0x140]`. At `0x18000c5ea–613` it appends `[list+0x344]` and a u64, advancing by 12. Other records use the next table entries at `+0x348/+0x34c`. Corresponding vtable branches use `+0xc8/+0x168/+0x128`.
- At `0x18000c6b8–70d` it writes `0x4002c400` or `0x4002e800/0x4002e804`, then `0x200, 1, 1`, and advances by 16. The alternate branch calls `+0x70` at `0x18000c72a` with those three values in argument registers. There are 30 decoded stores of literal `0x4002c400` in BVH `.text`.

Neither DLL exports data or imports an inline command-recording helper from `d3d12_xs`. The object accesses above are present in compiled code.

## PM4 immediate scan

Capstone linear decoding used the mapped raw extent of executable sections (only `.text`), split at PE unwind range edges and including the gaps. The broad column counts decoded final operands that are type 3 in their low 32 bits with the listed opcode in bits 15:8, allowing all count and flag values. It excludes branches and displacements. The tighter scan checks encoded dwords in immediates (including either half of a 64-bit literal), restricts the count field to 0–32, and allows any low byte. The bound is a triage choice and can exclude large register writes.

| Opcode | EXE broad | FidelityFX broad | BVH broad | EXE tight |
|---|---:|---:|---:|---:|
| `15 DISPATCH_DIRECT` | 73 | 0 | 0 | 0 |
| `27 DRAW_INDEX_2` | 116 | 0 | 0 | 1 |
| `2d DRAW_INDEX_AUTO` | 401 | 1 | 0 | 0 |
| `37 WRITE_DATA` | 114 | 0 | 0 | 0 |
| `3f INDIRECT_BUFFER` | 167 | 0 | 0 | 0 |
| `49 RELEASE_MEM` | 114 | 0 | 0 | 0 |
| `58 ACQUIRE_MEM` | 73 | 0 | 0 | 0 |
| `69 SET_CONTEXT_REG` | 65 | 0 | 0 | 1 |
| `76 SET_SH_REG` | 59 | 0 | 0 | 0 |
| `79 SET_UCONFIG_REG` | 90 | 0 | 0 | 0 |

All tight counts in both DLLs are zero. Neither tight EXE hit shows recording. The `0xc0112728` at `0x143ebc910` is passed as a function argument alongside selector-like values. The `0xc01c695a` at `0x142aa9962` is a switch-case output in `[rdx]` that can be overwritten before return at `0x142aa9caa`. The FidelityFX broad match `0xff4a2da9` at `0x180008d88` participates in conditional selection and shift/index arithmetic. A literal scan has limited reach here because the confirmed writers also load words from object or pipeline state and emit encodings outside the tested opcode set. The observed stream needs a separate format audit before it can be treated as native PM4. [Linux AMDGPU packet encodings](https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/amd/amdgpu/soc15d.h)

## API names and diagnostics

- EXE `0x146796b3a` contains `D3D12XboxCreateDevice`. Mangled imports from `0x146797030` name `ID3D12Device11`, `ID3D12GraphicsCommandList4/6/8`, `BuildRaytracingAccelerationStructureBatched2X`, `RehydrateRaytracingAccelerationStructureBatched2X` and `D3D12XBOX_XDXR_STREAM_DESC`.
- BVH `0x1800cce20` has a diagnostic requiring `D3D12XBOX_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_DEHYDRATE`. UTF-16 diagnostics at `0x180025230` and `0x180025610` name XDXR errors and `D3D12XBOX_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_OFFLINE_STATISTICS`.
- Targeted ASCII/UTF-16 searches found no `SetGraphicsRootSignature`, `CreatePipelineStateX` or `FastSemantics` label, and no checked PIX API names such as `PIXBeginEvent`, `PIXEndEvent` or `PIXSetMarker`. These names are not needed to retain virtual or inline calls.

## Next RE steps

1. Trace the `+0x248` list factory, list reset/close, and queue submission to recover buffer ownership, both bounds, the provenance of `+0x344` headers, and the pipeline state copied into `+0x544/+0x554`. Resolve the create-parameter flags by following writes to the two configuration globals and comparing caller-visible behavior at the launch gate.
2. In the offline, crash-isolated launcher, test Xbox-layout objects with both bounds set to trip the slow paths. Verify all live record writers and state accesses across reset, recording, close and submit. Compare the `+0x70` fallbacks with one known dispatch and test one root binding and one pipeline state change.
3. If relevant operations bypass the fallback, capture short synthetic or read-only runtime command samples at submission. Determine which words the Xbox runtime lowers and which are executed as PM4. Translate the observed semantics into backend commands in order, including mixed COM/inline state, before expanding coverage.
