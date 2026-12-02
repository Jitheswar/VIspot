/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Placement of title buffers over title memory (d3d12_xs memory.c):
 *  - a buffer in physical pages (MEM_PHYSICAL reservation with plain
 *    PAGE_READWRITE, as the title makes them) is placed through its physical
 *    chunk view, and the GPU reads exactly the bytes the CPU wrote;
 *  - a buffer in committed graphics memory (PAGE_GRAPHICS_READWRITE) is
 *    placed by VA, and the GPU reads the CPU's bytes;
 *  - a buffer in CPU-only committed memory (no PAGE_GRAPHICS_* access) is
 *    refused, so nothing is pinned for it. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *place_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *,
                                   REFIID, void **);
typedef void *(*valloc_fn)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef BOOL (WINAPI *alloc_pages_fn)(uint64_t, uint64_t *, uint64_t *);
typedef BOOL (WINAPI *map_pages_fn)(void *, uint64_t, const uint64_t *);

static ID3D12Device *dev;
static ID3D12CommandQueue *q;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static ID3D12Resource *readback;
static UINT64 fence_value;

static HRESULT place(UINT64 va, UINT64 size, ID3D12Resource **out) {
    const D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
                                   .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                   .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    place_fn fn = (place_fn)(*(void ***)dev)[133];
    return fn(dev, va, &d, 0, NULL, &IID_ID3D12Resource, (void **)out);
}

/* Copies `size` bytes of `buf` to the readback and compares with `cpu`. */
static int gpu_matches(ID3D12Resource *buf, const BYTE *cpu, UINT size, const char *what) {
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, buf, 0, size);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(q, fence, ++fence_value));
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, event));
    REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CloseHandle(event);
    BYTE *m = NULL;
    D3D12_RANGE r = {0, size};
    CHECK(ID3D12Resource_Map(readback, 0, &r, (void **)&m));
    UINT bad = 0;
    for (UINT i = 0; i < size; i++) bad += m[i] != cpu[i];
    ID3D12Resource_Unmap(readback, 0, NULL);
    if (bad) {
        printf("FAIL %s: %u of %u bytes differ GPU vs CPU\n", what, bad, size);
        return 1;
    }
    return 0;
}

int main(void) {
    HMODULE xmem = LoadLibraryA("xmem.dll"); /* before the device: d3d12_xs queries its exports */
    REQUIRE(xmem);
    valloc_fn valloc = (valloc_fn)(void *)GetProcAddress(xmem, "XMemVirtualAlloc");
    alloc_pages_fn alloc_pages = (alloc_pages_fn)(void *)GetProcAddress(xmem, "XMemAllocatePhysicalPages");
    map_pages_fn map_pages = (map_pages_fn)(void *)GetProcAddress(xmem, "XMemMapPhysicalPages");
    REQUIRE(valloc && alloc_pages && map_pages);
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    REQUIRE(create);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
    vs_xbox_list = 1;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList,
                                         (void **)&list));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    const D3D12_HEAP_PROPERTIES rb = {.Type = D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 0x10000, .Height = 1,
                                    .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                    .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    CHECK(ID3D12Device_CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&readback));

    /* 1. Physical pages in a MEM_PHYSICAL reservation (PAGE_READWRITE). */
    const uint32_t MEM_PHYSICAL_ = 0x400000;
    BYTE *phys = valloc(NULL, 0x100000, MEM_RESERVE | MEM_PHYSICAL_, 0, PAGE_READWRITE);
    REQUIRE(phys);
    uint64_t pfns[4], count = 4;
    REQUIRE(alloc_pages(0, &count, pfns) && count == 4);
    REQUIRE(map_pages(phys + 0x20000, 4, pfns));
    BYTE *p = phys + 0x21000;
    for (UINT i = 0; i < 0x2000; i++) p[i] = (BYTE)(i * 7 + 3);
    ID3D12Resource *pb = NULL;
    CHECK(place((UINT64)(uintptr_t)p, 0x2000, &pb));
    if (gpu_matches(pb, p, 0x2000, "physical-page buffer")) return 1;

    /* 2. Committed graphics memory (PAGE_READWRITE | GRAPHICS_READWRITE). */
    BYTE *gfx = valloc(NULL, 0x400000, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE | 0x2000);
    REQUIRE(gfx);
    BYTE *g = gfx + 0x123000;
    for (UINT i = 0; i < 0x3000; i++) g[i] = (BYTE)(i * 13 + 1);
    ID3D12Resource *gb = NULL;
    CHECK(place((UINT64)(uintptr_t)g, 0x3000, &gb));
    if (gpu_matches(gb, g, 0x3000, "graphics-memory buffer")) return 1;

    /* 3. CPU-only committed memory: refused (never pinned for the GPU). */
    BYTE *cpu = valloc(NULL, 0x100000, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE);
    REQUIRE(cpu);
    ID3D12Resource *cb = NULL;
    HRESULT hr = place((UINT64)(uintptr_t)(cpu + 0x1000), 0x1000, &cb);
    REQUIRE(FAILED(hr) && !cb);

    /* 4. Unclassed plain VirtualAlloc (Wine/process heap) and PE image memory:
     * refused under default strict import filtering (never DMA-pinned). */
    BYTE *plain = VirtualAlloc(NULL, 0x100000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(plain);
    ID3D12Resource *ub = NULL;
    hr = place((UINT64)(uintptr_t)(plain + 0x1000), 0x1000, &ub);
    REQUIRE(FAILED(hr) && !ub);
    ID3D12Resource *ib = NULL;
    hr = place((UINT64)(uintptr_t)GetModuleHandleA(NULL), 0x1000, &ib);
    REQUIRE(FAILED(hr) && !ib);

    ID3D12Resource_Release(pb);
    ID3D12Resource_Release(gb);
    printf("PASS d3d12 import placement: physical chunk and graphics buffers GPU-exact, CPU-only/unclassed/image memory refused\n");
    return 0;
}
