/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Xbox-only view and query entry points (story-loading 12.27):
 *  1. ID3D12Device slot 71, CreatePlacedRawUnorderedAccessViewX: a raw buffer
 *     UAV straight from a title GPU VA (no resource object), at an offset
 *     that is not a multiple of the element stride. A compute shader stores
 *     through it; the words must land at exactly that VA in title memory.
 *     Unimplemented, the descriptor stayed empty and the stores were lost.
 *  2. Command-list slots 29/30 are EndQuery/ResolveQueryData in the official
 *     order. Forwarded as desktop 29/30 (Set{Compute,Graphics}RootSignature),
 *     the timestamp was never written; resolved, it is nonzero.
 * Desktop SetComputeRootSignature through the same slot (vs_xbox_list = 0
 * callers) keeps working: the dispatch below binds its root signature that way
 * first, then rebinds it through the Xbox slot 33. */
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
typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
                                     const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **,
                                       ID3DBlob **);
typedef struct {
    D3D12_UNORDERED_ACCESS_VIEW_DESC view;
    uint64_t location, counter_location;
    UINT memory_type;
} xbox_uav_desc; /* D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC */
typedef void (WINAPI *raw_uav_fn)(void *, const D3D12_RESOURCE_DESC *, const xbox_uav_desc *,
                                  D3D12_CPU_DESCRIPTOR_HANDLE);

static const char cs_src[] =
    "RWByteAddressBuffer o : register(u0);\n"
    "[numthreads(4, 1, 1)] void main(uint i : SV_DispatchThreadID) { o.Store(i * 4, 0x51a70000u + i); }\n";

enum { OFFSET = 0x1234 }; /* bytes into the page: not a multiple of 16 (or of a 4-byte element's 16-byte base) */

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE xmem = LoadLibraryA("xmem.dll");
    REQUIRE(xmem);
    valloc_fn valloc = (valloc_fn)(void *)GetProcAddress(xmem, "XMemVirtualAlloc");
    REQUIRE(valloc);
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    HMODULE backend = LoadLibraryA("d3d12.dll");
    serialize_fn serialize = backend ? (serialize_fn)(void *)GetProcAddress(backend, "D3D12SerializeRootSignature") : NULL;
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    compile_fn compile = dc ? (compile_fn)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    REQUIRE(create && serialize && compile);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev = NULL;
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));

    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));

    D3D12_DESCRIPTOR_RANGE range = {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV, .NumDescriptors = 1};
    D3D12_ROOT_PARAMETER rp = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
                               .DescriptorTable = {1, &range}};
    D3D12_ROOT_SIGNATURE_DESC rsd = {.NumParameters = 1, .pParameters = &rp};
    ID3DBlob *blob = NULL, *err = NULL, *cs = NULL;
    CHECK(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    ID3D12RootSignature *root;
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                           &IID_ID3D12RootSignature, (void **)&root));
    CHECK(compile(cs_src, sizeof cs_src - 1, "cs", NULL, NULL, "main", "cs_5_0", 0, 0, &cs, &err));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {.pRootSignature = root,
                                            .CS = {ID3D10Blob_GetBufferPointer(cs), ID3D10Blob_GetBufferSize(cs)}};
    ID3D12PipelineState *pso;
    CHECK(ID3D12Device_CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso));

    uint8_t *title = valloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE | 0x2000 /* GRAPHICS */);
    REQUIRE(title);
    memset(title, 0xcd, 0x10000);

    D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, .NumDescriptors = 1,
                                     .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *heap;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
    /* Title heaps return their start handles in RAX (Xbox ABI). */
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = {(SIZE_T)((UINT64(WINAPI *)(void *))(*(void ***)heap)[9])(heap)};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = {((UINT64(WINAPI *)(void *))(*(void ***)heap)[10])(heap)};

    D3D12_RESOURCE_DESC rdesc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 0x10000, .Height = 1,
                                 .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                 .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    xbox_uav_desc u = {.view = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
                                .Buffer = {.NumElements = 4, .Flags = D3D12_BUFFER_UAV_FLAG_RAW}},
                       .location = (uint64_t)(uintptr_t)title + OFFSET};
    ((raw_uav_fn)(*(void ***)dev)[71])(dev, &rdesc, &u, cpu);

    ID3D12QueryHeap *qh;
    D3D12_QUERY_HEAP_DESC qhd = {.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 1};
    CHECK(ID3D12Device_CreateQueryHeap(dev, &qhd, &IID_ID3D12QueryHeap, (void **)&qh));
    ID3D12Resource *readback;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 256, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    CHECK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&readback));

    void **vt = *(void ***)list;
    vs_xbox_list = 1;
    vs_xl_heaps(list, 1, &heap);
    /* Desktop SetComputeRootSignature through raw slot 29 (as a desktop-macro caller would). */
    ((void(WINAPI *)(void *, ID3D12RootSignature *))vt[29])(list, root);
    vs_xl_cs_rs(list, root);
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    vs_xl_cs_table(list, 0, gpu);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    /* Xbox EndQuery (29) and ResolveQueryData (30). */
    ((void(WINAPI *)(void *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT))vt[29])(list, qh, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    ((void(WINAPI *)(void *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource *, UINT64))vt[30])(
        list, qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, readback, 8);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    CHECK(((HRESULT(WINAPI *)(void *, ID3D12Fence *, UINT64))vs_xq_fn(q, 14))(q, fence, 1));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, ev));
    REQUIRE(WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0);

    for (UINT i = 0; i < 4; i++) {
        uint32_t v;
        memcpy(&v, title + OFFSET + 4 * i, 4);
        if (v != 0x51a70000u + i) {
            printf("FAIL raw UAV word %u at va+%#x = %#x (expected %#x)\n", i, OFFSET + 4 * i, v, 0x51a70000u + i);
            return 1;
        }
    }
    REQUIRE(title[OFFSET - 1] == 0xcd && title[OFFSET + 16] == 0xcd); /* nothing outside the view */
    uint64_t *ts = NULL;
    D3D12_RANGE rr = {8, 16};
    CHECK(ID3D12Resource_Map(readback, 0, &rr, (void **)&ts));
    uint64_t stamp = ts[1];
    ID3D12Resource_Unmap(readback, 0, NULL);
    if (!stamp) { printf("FAIL Xbox EndQuery/ResolveQueryData left the timestamp 0\n"); return 1; }
    printf("PASS d3d12 raw UAV at a title VA (+%#x) and Xbox EndQuery/ResolveQueryData (timestamp %llu)\n", OFFSET,
           (unsigned long long)stamp);
    return 0;
}
