/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Placements over remapped physical memory (d3d12_xs memory.c, "Stale
 * placements"; analysis/story-loading.md section 11).
 *
 * The title places a buffer at a VA backed by physical pages A, then maps
 * other pages B at that VA while A goes on holding other data at another VA.
 * On the console the GPU follows the page tables, so:
 *  - a GPU write through the buffer lands in B (visible at the buffer's VA)
 *    and never touches A;
 *  - a GPU read through the buffer sees B's bytes;
 *  - root-argument translation of the buffer's VA, and of a VA-only lookup
 *    in the same run, follows the new mapping.
 * With --detect-only (VISPOT_STALE_PLACEMENTS=0) the old behaviour must
 * reproduce the corruption: the write lands in A. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)
#define PG 0x10000

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *place_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *,
                                   REFIID, void **);
typedef void *(*valloc_fn)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef BOOL (WINAPI *alloc_pages_fn)(uint64_t, uint64_t *, uint64_t *);
typedef BOOL (WINAPI *map_pages_fn)(void *, uint64_t, const uint64_t *);
typedef uint64_t (WINAPI *pages_of_fn)(const void *, uint64_t, uint32_t *);
typedef uint32_t (WINAPI *page_state_fn)(uint64_t);
typedef uint64_t (WINAPI *translate_fn)(uint64_t);

static ID3D12Device *dev;
static ID3D12CommandQueue *q;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static ID3D12Resource *readback, *upload;
static UINT64 fence_value;

static HRESULT place(UINT64 va, UINT64 size, ID3D12Resource **out) {
    const D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
                                   .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                   .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    place_fn fn = (place_fn)(*(void ***)dev)[133];
    return fn(dev, va, &d, 0, NULL, &IID_ID3D12Resource, (void **)out);
}

static int copy_and_wait(ID3D12Resource *dst, ID3D12Resource *src, UINT size) {
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    ID3D12GraphicsCommandList_CopyBufferRegion(list, dst, 0, src, 0, size);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(q, fence, ++fence_value));
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, event));
    REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CloseHandle(event);
    return 0;
}

/* GPU read of `buf` equals `cpu`? 1 = yes, 0 = no, -1 = error. */
static int gpu_reads(ID3D12Resource *buf, const BYTE *cpu, UINT size) {
    if (copy_and_wait(readback, buf, size)) return -1;
    BYTE *m = NULL;
    D3D12_RANGE r = {0, size};
    if (FAILED(ID3D12Resource_Map(readback, 0, &r, (void **)&m))) return -1;
    int same = !memcmp(m, cpu, size);
    ID3D12Resource_Unmap(readback, 0, NULL);
    return same;
}

static UINT differing(const BYTE *p, BYTE v, UINT n) {
    UINT bad = 0;
    for (UINT i = 0; i < n; i++) bad += p[i] != v;
    return bad;
}

int main(int argc, char **argv) {
    int detect_only = argc > 1 && !strcmp(argv[1], "--detect-only");
    if (detect_only) SetEnvironmentVariableA("VISPOT_STALE_PLACEMENTS", "0");
    HMODULE xmem = LoadLibraryA("xmem.dll"); /* before the device: d3d12_xs queries its exports */
    REQUIRE(xmem);
    valloc_fn valloc = (valloc_fn)(void *)GetProcAddress(xmem, "XMemVirtualAlloc");
    alloc_pages_fn alloc_pages = (alloc_pages_fn)(void *)GetProcAddress(xmem, "XMemAllocatePhysicalPages");
    map_pages_fn map_pages = (map_pages_fn)(void *)GetProcAddress(xmem, "XMemMapPhysicalPages");
    pages_of_fn pages_of = (pages_of_fn)(void *)GetProcAddress(xmem, "VispotXMemPagesOf");
    page_state_fn page_state = (page_state_fn)(void *)GetProcAddress(xmem, "VispotXMemPageState");
    REQUIRE(valloc && alloc_pages && map_pages && pages_of && page_state);
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    translate_fn translate = (translate_fn)(void *)GetProcAddress(d3d, "VispotD3D12TranslateVA");
    REQUIRE(create && translate);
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
    const D3D12_HEAP_PROPERTIES rb = {.Type = D3D12_HEAP_TYPE_READBACK}, up = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 0x10000, .Height = 1,
                                    .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                    .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    CHECK(ID3D12Device_CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Device_CreateCommittedResource(dev, &up, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               NULL, &IID_ID3D12Resource, (void **)&upload));

    /* Pages A at X; a buffer placed at X + 0x1000 (not 64 KiB aligned). */
    const uint32_t MEM_PHYSICAL_ = 0x400000;
    BYTE *phys = valloc(NULL, 0x100000, MEM_RESERVE | MEM_PHYSICAL_, 0, PAGE_READWRITE);
    REQUIRE(phys);
    BYTE *x = phys + 0x20000, *y = phys + 0x80000;
    uint64_t a[4], b[4], count = 4;
    REQUIRE(alloc_pages(0, &count, a) && count == 4);
    count = 4;
    REQUIRE(alloc_pages(0, &count, b) && count == 4);
    REQUIRE(map_pages(x, 4, a));
    BYTE *p = x + 0x1000;
    const UINT size = 0x2000;
    for (UINT i = 0; i < size; i++) p[i] = (BYTE)(i * 7 + 3);
    ID3D12Resource *pb = NULL;
    CHECK(place((UINT64)(uintptr_t)p, size, &pb));
    REQUIRE(gpu_reads(pb, p, size) == 1);
    uint64_t vlook = (uint64_t)(uintptr_t)(x + 3 * PG + 0x10); /* VA-only lookup in the same run */
    uint64_t t0 = translate((uint64_t)(uintptr_t)p), i0 = translate(vlook);
    REQUIRE(t0 != (uint64_t)(uintptr_t)p && i0 != vlook);
    uint32_t ia = 0;
    REQUIRE(pages_of(x, 1, &ia) == 1);
    REQUIRE((page_state(ia) >> 24) >= 1); /* the placement references page A[0] */

    /* The title maps B at X; A now holds other data at Y. */
    REQUIRE(map_pages(x, 4, b));
    REQUIRE(map_pages(y, 4, a));
    memset(y, 0x5a, 4 * PG);
    REQUIRE(differing(x, 0, 4 * PG) == 0); /* B is fresh */
    uint64_t t1 = translate((uint64_t)(uintptr_t)p), i1 = translate(vlook);

    /* GPU write through the placed buffer. */
    BYTE *u = NULL;
    D3D12_RANGE none = {0, 0};
    CHECK(ID3D12Resource_Map(upload, 0, &none, (void **)&u));
    for (UINT i = 0; i < size; i++) u[i] = (BYTE)(i * 13 + 1);
    ID3D12Resource_Unmap(upload, 0, NULL);
    if (copy_and_wait(pb, upload, size)) return 1;
    UINT corrupted = differing(y, 0x5a, 4 * PG);
    int written = !memcmp(p, u, size);

    if (detect_only) {
        REQUIRE(t1 == t0 && i1 == i0);
        REQUIRE(corrupted && !written);
        printf("PASS d3d12 stale placement (detect only): old placement wrote %u bytes into the remapped-away pages\n",
               corrupted);
        return 0;
    }
    if (corrupted || !written) {
        printf("FAIL GPU write through the remapped buffer: %u bytes of the old pages changed, written at VA %d\n",
               corrupted, written);
        return 1;
    }
    REQUIRE(t1 != t0 && i1 != i0); /* root-argument translation follows the mapping */
    REQUIRE((page_state(ia) >> 24) == 0); /* no live placement addresses A any more */
    uint32_t ib = 0;
    REQUIRE(pages_of(x, 1, &ib) == 1 && ib != ia && (page_state(ib) >> 24) >= 1);
    for (UINT i = 0; i < size; i++) p[i] = (BYTE)(i * 5 + 11);
    REQUIRE(gpu_reads(pb, p, size) == 1); /* GPU reads B's bytes */

    /* Remap back to A: the buffer follows again. */
    REQUIRE(map_pages(y, 4, NULL));
    REQUIRE(map_pages(x, 4, a));
    REQUIRE(gpu_reads(pb, p, size) == 1);
    ID3D12Resource_Release(pb);
    REQUIRE(translate((uint64_t)(uintptr_t)p) != (uint64_t)(uintptr_t)p); /* still title memory after release */
    printf("PASS d3d12 stale placement: GPU writes and reads follow the remap, old pages untouched\n");
    return 0;
}
