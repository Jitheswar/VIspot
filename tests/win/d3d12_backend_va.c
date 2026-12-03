/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Backend buffer addresses vs title memory (d3d12_xs memory.c, "Title-space
 * GPU VAs of backend buffers"; analysis/story-loading.md section 10).
 *
 * FidelityFX writes its constants into a committed UPLOAD ring through Map
 * and binds GetGPUVirtualAddress() + offset as a root CBV. On NVIDIA that
 * device address can equal a committed title VA; the shim then took it for
 * title memory and the GPU read unrelated title pages. Here the collision is
 * forced: title graphics memory is committed at exactly the host VA equal to
 * the buffer's device address, filled with another pattern. Then
 *  1. the buffer's GetGPUVirtualAddress + 0x800 as a root CBV reads the
 *     buffer's own constants (and equals its Map pointer, as on Xbox);
 *  2. the colliding title VA as a root CBV reads the title memory (a genuine
 *     title VA keeps its meaning; imported on the miss, as since 8b7de9d);
 *  3. a DEFAULT-heap committed buffer (GPU-only scratch) bound as a root CBV
 *     reads its own data, and its title VA is not title memory.
 * It also dispatches from a GPU-written record and count in two unaligned
 * title placements. Each resource-relative offset needs its own alignment
 * shift exactly once. Output is a root UAV on a DEFAULT buffer. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef void *(*valloc_fn)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef uint64_t (WINAPI *device_address_fn)(void *);
typedef HRESULT (WINAPI *place_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *,
                                    REFIID, void **);
typedef void (WINAPI *indirect_fn)(void *, ID3D12CommandSignature *, UINT, ID3D12Resource *, UINT64,
                                  ID3D12Resource *, UINT64);
typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
                                     const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **,
                                       ID3DBlob **);

static const char cs_src[] =
    "cbuffer C : register(b0) { uint4 v; };\n"
    "RWStructuredBuffer<uint4> o : register(u0);\n"
    "[numthreads(1, 1, 1)] void main() { o[0] = v; }\n";

/* Xbox command-list slots (desktop numbering; vs_xl_fn remaps 28..50). */
static void xl_cs_rs(ID3D12GraphicsCommandList *l, ID3D12RootSignature *r) {
    ((void(WINAPI *)(void *, ID3D12RootSignature *))vs_xl_fn(l, 29))(l, r);
}
static void xl_cs_cbv(ID3D12GraphicsCommandList *l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ((void(WINAPI *)(void *, UINT, D3D12_GPU_VIRTUAL_ADDRESS))vs_xl_fn(l, 37))(l, p, va);
}
static void xl_cs_uav(ID3D12GraphicsCommandList *l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ((void(WINAPI *)(void *, UINT, D3D12_GPU_VIRTUAL_ADDRESS))vs_xl_fn(l, 41))(l, p, va);
}

static ID3D12Device *dev;

static HRESULT committed(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                         ID3D12Resource **out) {
    const D3D12_HEAP_PROPERTIES hp = {.Type = type};
    const D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
                                   .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                   .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags};
    return ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, state, NULL, &IID_ID3D12Resource,
                                                (void **)out);
}

static int committed_memory(uint64_t va) {
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE xmem = LoadLibraryA("xmem.dll"); /* before the device: d3d12_xs queries its exports */
    REQUIRE(xmem);
    valloc_fn valloc = (valloc_fn)(void *)GetProcAddress(xmem, "XMemVirtualAlloc");
    REQUIRE(valloc);
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    /* Absent before title-space VAs: the title then got the device address itself. */
    device_address_fn device_address = (device_address_fn)(void *)GetProcAddress(d3d, "VispotD3D12DeviceAddress");
    REQUIRE(create);
    HMODULE backend = LoadLibraryA("d3d12.dll");
    serialize_fn serialize = backend ? (serialize_fn)(void *)GetProcAddress(backend, "D3D12SerializeRootSignature") : NULL;
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    compile_fn compile = dc ? (compile_fn)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    REQUIRE(serialize && compile);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
    vs_xbox_list = 1;

    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));

    D3D12_ROOT_PARAMETER rp[2] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {0, 0}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, .Descriptor = {0, 0}},
    };
    D3D12_ROOT_SIGNATURE_DESC rsd = {.NumParameters = 2, .pParameters = rp};
    ID3DBlob *blob = NULL, *err = NULL;
    CHECK(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    ID3D12RootSignature *root;
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                           &IID_ID3D12RootSignature, (void **)&root));
    ID3DBlob *cs = NULL;
    HRESULT chr = compile(cs_src, sizeof cs_src - 1, "cs", NULL, NULL, "main", "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(chr)) {
        printf("FAIL D3DCompile %#lx: %s\n", (unsigned long)chr, err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        return 1;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {.pRootSignature = root,
                                            .CS = {ID3D10Blob_GetBufferPointer(cs), ID3D10Blob_GetBufferSize(cs)}};
    ID3D12PipelineState *pso;
    CHECK(ID3D12Device_CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso));

    /* The constant ring: UPLOAD, written through Map (as FFX does), whose
     * device address we make collide with committed title memory. */
    ID3D12Resource *ring = NULL;
    uint64_t dev_va = 0;
    uint8_t *title = NULL;
    for (int tries = 0; tries < 64 && !title; tries++) {
        ID3D12Resource *r;
        CHECK(committed(D3D12_HEAP_TYPE_UPLOAD, 0x10000, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &r));
        uint64_t a = device_address ? device_address(r) : ID3D12Resource_GetGPUVirtualAddress(r);
        uint64_t lo = a & ~(uint64_t)0xffff, hi = (a + 0x10000 + 0xffff) & ~(uint64_t)0xffff;
        uint8_t *m = a >= 0x10000 ? valloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE | MEM_COMMIT, 0,
                                           PAGE_READWRITE | 0x2000 /* PAGE_GRAPHICS_READWRITE */) : NULL;
        if (m == (uint8_t *)(uintptr_t)lo) {
            ring = r, dev_va = a, title = m;
        } else {
            if (m) VirtualFree(m, 0, MEM_RELEASE);
            printf("note: device address %#llx not free as title memory, next buffer\n", (unsigned long long)a);
        }
    }
    REQUIRE(ring && title);
    uint32_t *tcb = (uint32_t *)(uintptr_t)(dev_va + 0x800); /* title memory at the numerically same VA */
    for (int i = 0; i < 4; i++) tcb[i] = 0xdead0000u + i;
    uint32_t *mapped = NULL;
    const D3D12_RANGE none = {0, 0};
    CHECK(ID3D12Resource_Map(ring, 0, &none, (void **)&mapped));
    const uint32_t want[4] = {480, 270, 0x1234, 0x5678}; /* 57a131's cb[0x50]/[0x54] shape */
    memcpy((uint8_t *)mapped + 0x800, want, sizeof want);
    uint64_t ring_va = ID3D12Resource_GetGPUVirtualAddress(ring);
    printf("ring: device address %#llx, title GPU VA %#llx, Map %p; colliding title memory %p\n",
           (unsigned long long)dev_va, (unsigned long long)ring_va, (void *)mapped, (void *)title);
    if (ring_va != (uint64_t)(uintptr_t)mapped)
        printf("FAIL ring GetGPUVirtualAddress %#llx != Map pointer %p\n", (unsigned long long)ring_va, (void *)mapped);
    REQUIRE(ID3D12Resource_GetGPUVirtualAddress(ring) == ring_va); /* stable */

    /* GPU-only scratch constants (DEFAULT), filled by a copy. */
    ID3D12Resource *scratch, *src, *out, *readback;
    CHECK(committed(D3D12_HEAP_TYPE_DEFAULT, 0x10000, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &scratch));
    CHECK(committed(D3D12_HEAP_TYPE_UPLOAD, 0x100, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &src));
    CHECK(committed(D3D12_HEAP_TYPE_DEFAULT, 0x10000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out));
    CHECK(committed(D3D12_HEAP_TYPE_READBACK, 0x100, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &readback));
    const uint32_t want_scratch[4] = {0x5c0, 0x5c1, 0x5c2, 0x5c3};
    uint32_t *sp = NULL;
    CHECK(ID3D12Resource_Map(src, 0, &none, (void **)&sp));
    memcpy(sp, want_scratch, sizeof want_scratch);
    uint64_t scratch_va = ID3D12Resource_GetGPUVirtualAddress(scratch), out_va = ID3D12Resource_GetGPUVirtualAddress(out);
    printf("scratch title GPU VA %#llx, output %#llx\n", (unsigned long long)scratch_va, (unsigned long long)out_va);
    REQUIRE(device_address == NULL || !committed_memory(scratch_va));

    /* Use different shifts to detect accidentally applying the argument
     * placement's shift to the count. Verify both producer writes below. */
    uint8_t *ind_pages = valloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, 0,
                                PAGE_READWRITE | 0x2000 /* PAGE_GRAPHICS_READWRITE */);
    uint8_t *count_pages = valloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, 0,
                                  PAGE_READWRITE | 0x2000 /* PAGE_GRAPHICS_READWRITE */);
    REQUIRE(ind_pages && count_pages && !(((uintptr_t)ind_pages | (uintptr_t)count_pages) & 0xffff));
    const D3D12_RESOURCE_DESC ind_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 0x1000,
                                          .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
                                          .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *ind, *count;
    place_fn place = (place_fn)(*(void ***)dev)[133];
    CHECK(place(dev, (UINT64)(uintptr_t)(ind_pages + 0x1000), &ind_desc, 0, NULL, &IID_ID3D12Resource, (void **)&ind));
    CHECK(place(dev, (UINT64)(uintptr_t)(count_pages + 0x4000), &ind_desc, 0, NULL, &IID_ID3D12Resource, (void **)&count));
    const D3D12_INDIRECT_ARGUMENT_DESC argument = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    const D3D12_COMMAND_SIGNATURE_DESC signature = {.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS),
                                                    .NumArgumentDescs = 1, .pArgumentDescs = &argument};
    ID3D12CommandSignature *sig;
    CHECK(ID3D12Device_CreateCommandSignature(dev, &signature, NULL, &IID_ID3D12CommandSignature, (void **)&sig));
    const uint32_t dispatch[3] = {1, 1, 1};
    memcpy(sp + 4, dispatch, sizeof dispatch);
    sp[8] = 1;

    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    ID3D12GraphicsCommandList_CopyBufferRegion(list, scratch, 0x900, src, 0, 16);
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                .Transition = {scratch, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                               D3D12_RESOURCE_STATE_COPY_DEST,
                                               D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER}};
    vs_xl_barrier(list, 1, &b);
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    xl_cs_rs(list, root);
    const uint64_t cbv[3] = {ring_va + 0x800, dev_va + 0x800, scratch_va + 0x900};
    for (int k = 0; k < 3; k++) {
        xl_cs_cbv(list, 0, cbv[k]);
        xl_cs_uav(list, 1, out_va + 16 * k);
        ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    }
    ID3D12GraphicsCommandList_CopyBufferRegion(list, ind, 0x40, src, 16, sizeof dispatch);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, count, 0x80, src, 32, sizeof(uint32_t));
    b.Transition.pResource = ind;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    vs_xl_barrier(list, 1, &b);
    b.Transition.pResource = count;
    vs_xl_barrier(list, 1, &b);
    xl_cs_cbv(list, 0, ring_va + 0x800);
    xl_cs_uav(list, 1, out_va + 48);
    ((indirect_fn)(*(void ***)list)[61])(list, sig, 1, ind, 0x40, count, 0x80);

    b.Transition.pResource = out;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    vs_xl_barrier(list, 1, &b);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, out, 0, 64);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(q, fence, 1));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, ev));
    REQUIRE(WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0);
    /* Confirm the producer independently through the title mapping, so a
     * shared offset mistake in the copy and dispatch cannot pass the test. */
    REQUIRE(!memcmp(ind_pages + 0x1040, dispatch, sizeof dispatch));
    uint32_t actual_count;
    memcpy(&actual_count, count_pages + 0x4080, sizeof actual_count);
    REQUIRE(actual_count == 1);
    uint32_t *got = NULL;
    const D3D12_RANGE all = {0, 64};
    CHECK(ID3D12Resource_Map(readback, 0, &all, (void **)&got));
    static const char *what[4] = {"ring CBV (backend buffer, device address = title VA)",
                                  "colliding title VA CBV (title memory)", "DEFAULT scratch CBV",
                                  "placed ExecuteIndirect argument and count offsets"};
    const uint32_t *exp[4] = {want, tcb, want_scratch, want};
    int bad = 0;
    for (int k = 0; k < 4; k++) {
        int ok = !memcmp(got + 4 * k, exp[k], 16);
        printf("%s %s: got %08x %08x %08x %08x want %08x %08x %08x %08x\n", ok ? "ok  " : "FAIL", what[k], got[4 * k],
               got[4 * k + 1], got[4 * k + 2], got[4 * k + 3], exp[k][0], exp[k][1], exp[k][2], exp[k][3]);
        bad |= !ok;
    }
    if (bad || ring_va != (uint64_t)(uintptr_t)mapped) return 1;
    printf("PASS d3d12 backend VA: colliding UPLOAD ring and DEFAULT scratch read their own constants, the title VA "
           "reads title memory\n");
    return 0;
}
