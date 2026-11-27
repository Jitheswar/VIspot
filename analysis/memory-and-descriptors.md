# Xbox GPU memory & descriptor model on a discrete PC GPU

Evidence comes from live boot traces (`scripts/run.sh`), probes in `tests/win/`, and
call-site disassembly. Status labels: **[V]** verified at runtime, **[D]** design decision.

## 1. The title owns its GPU memory [V]

- It reserves VA with `XMemVirtualAlloc`: two 24 GiB `MEM_PHYSICAL` ranges, plus
  `MEM_RESERVE_PLACEHOLDER` ranges that it splits itself and re-reserves as
  `MEM_PHYSICAL|MEM_REPLACE_PLACEHOLDER`.
- It allocates 64 KiB physical pages (11,360 + 2,960 pages seen at boot) and maps them
  with `XMemMapPhysicalPages`.
- It then creates resources at raw addresses with device `+0x428`
  `CreatePlacedResourceX(va, desc, state=0xffffffff, clear, iid, out)`. The first one is
  a 182 MB buffer.
- Wine 11.20 supports the required mechanism: `VirtualAlloc2` placeholders and
  `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`, including aliasing and remapping
  (`tests/win/placeholder_probe`, `tests/win/xmem_phys`).

### Mapping [D]
- **Buffers** alias title memory. Each contiguous mapped run (`VispotXMemMappedRun`) is
  imported once with `ID3D12Device13::OpenExistingHeapFromAddress1` (vtable slot 81).
  Buffers are placed inside it with `ALLOW_CROSS_ADAPTER`.
  - [V] The GPU reads title-written physical pages correctly across 32 separate
    per-page views.
  - The older `OpenExistingHeapFromAddress` sizes the heap by `VirtualQuery`, which
    gives only 64 KiB with per-page views, so it is unusable here.
- **Textures** cannot alias host memory, for two reasons: imported heaps are
  cross-adapter (buffers or row-major only), and AMD and NVIDIA tiling differ. They are
  VRAM resources. Data the title writes to their VAs needs explicit upload or detiling,
  as described in [placed texture uploads](texture-upload.md).
- **GPU virtual addresses**: title VAs are not Vulkan device addresses. An interval map
  translates them (`mem_translate_va`). This applies to every API taking a GPU VA (CBV,
  root views, VB/IB, indirect args) and to translated shaders.
- **Performance risk**: aliased buffers live in system RAM and are read over PCIe. GPU-only
  buffers should later migrate to VRAM, using write-watch to detect CPU writes.
- **Remap risk**: an import pins the pages present at import time. If the title remaps
  pages under an imported run, the GPU still sees the old pages. Imports need
  invalidation on unmap, which is still open.

## 2. Descriptor heaps are title memory [V]

- `GetDescriptorHandleIncrementSize` is 32 for every heap type in vkd3d-proton, which
  matches Xbox's 32-byte hardware descriptors.
- After `CreateDescriptorHeap` the title asserts that the heap's CPU start equals memory
  it supplied (`game+0x141cf3367`).
- It then writes the heap memory directly. `game+0x555e3b1` builds an intrusive free
  list, storing the index of the next free slot in each 32-byte slot. This was proven with
  `VISPOT_PROBE_DESC_WRITES=1`, which write-protects the backend heap and logs writers.
- Those writes corrupt vkd3d-proton's internal heap storage. The next
  `CreateShaderResourceView` (a null `TEXTURE1D` SRV at index 0) then crashes inside
  vkd3d. **This is the current boot blocker.**
- The shader-visible CBV/SRV/UAV heap requested is 1,245,184 descriptors. The desktop
  maximum is 1,000,000, so it is clamped.

### Emulation [D]
1. `d3d12_xs` owns every descriptor heap as plain committed memory
   (`NumDescriptors × 32`, `MEM_WRITE_WATCH`). Its CPU handles are real pointers into that
   memory, so the title can write it freely.
2. Each view-creation call (`Create{CBV,SRV,UAV,RTV,DSV,Sampler}`) does two things:
   - creates the backend view once in a growable CPU-only *staging* heap, under a
     process-wide view id;
   - writes a 32-byte record `{magic, view id, …}` into the title slot.
3. Shader-visible heaps also get a backend *shadow* heap with the same indices, so GPU
   handles and bindless indices match.
4. Before `ExecuteCommandLists`, write-watch-dirty pages of shader-visible title heaps are
   rescanned. A slot whose record's view id differs from the shadow's gets
   `CopyDescriptorsSimple(staging[id] → shadow[slot])`. This catches the title's own
   memcpy of descriptors as well as `CopyDescriptors` calls. Non-record bytes, such as
   free-list words, are ignored.
5. CPU-only uses (`OMSetRenderTargets`, `Clear*View`, `ClearUnorderedAccessView`) resolve
   handle → record → staging handle directly.
6. Translated RDNA2 shaders load descriptors from table pointers, which are GPU handles.
   They map `(gpu_handle − heap_gpu_base) / 32` to the shadow heap's bindless index, the
   same index space vkd3d-proton uses. vkd3d's own descriptor bytes are not AMD words, so each
   shader-visible CBV/SRV/UAV heap also gets an *AMD-slot mirror* (`vkexec.c`, fed from
   `create_view` and `shadow_update`). Buffer views become raw V#s over the backend VA, and
   2D image views go into a bindless Vulkan set at the same index
   ([rdna2-translator.md](rdna2-translator.md) §8).
7. Open questions:
   - Whether the title also composes raw AMD T#/V#/S# words itself, which would need
     decoding. No evidence so far.
   - View-id garbage collection, since streaming creates views continuously.
   - Indices ≥ 1,000,000.
