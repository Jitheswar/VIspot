/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Title-memory reclaim through d3d12_xs (texture_upload.c "Title-memory
 * reclaim", xmem physmem.c "Reclaim guards", vispot_unix.dll):
 *  - a tiled, mipped texture in xmem physical memory mapped at two VAs, with
 *    non-texel bytes (mip padding) holding a pattern, is uploaded; once quiet
 *    its title pages are reclaimed: both aliases become inaccessible;
 *  - CPU reads through the second alias, then the first, fault and restore
 *    the pages: every byte equals the bytes before reclaim (texels and
 *    padding), with no image digest mismatch or restore failure;
 *  - reclaimed again, a write through the second alias restores first, keeps
 *    the written bytes, and re-uploads: the GPU image matches the new texels;
 *  - a texture in private (VirtualAlloc) memory takes the same path;
 *  - an all-zero texture nothing can reach (never uploaded, reserved image
 *    unbacked) is reclaimed without an image: it reads back as zeros, and
 *    after a write through it and a bind, the GPU image has the new texels.
 * The runner sets VISPOT_TEX_RECLAIM_QUIET / _MIN_KIB small. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdint.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *place_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *,
                                   REFIID, void **);
typedef HRESULT (WINAPI *create_computer_fn)(const D3D12_RESOURCE_DESC *, void **);
typedef UINT64 (WINAPI *size_fn)(void *);
typedef HRESULT (WINAPI *tile_fn)(void *, void *, UINT, UINT, const void *, UINT, UINT);
typedef int (WINAPI *reclaim_fn)(void *, uint64_t *);
typedef UINT64 (*rax_fn)(void *);
typedef void *(*xva_fn)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef BOOL (*xalloc_fn)(uint64_t, uint64_t *, uint64_t *);
typedef BOOL (*xmap_fn)(void *, uint64_t, const uint64_t *);

enum { W = 512, H = 512, MIPS = 10, PG = 65536 };

static ID3D12Device *dev;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static UINT64 fence_value;
static HANDLE event;
static reclaim_fn reclaim_state;
static void *computer;
static tile_fn tile;
static UINT64 length;
static BYTE linear[W * H * 4];

static int submit(void) {
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, ++fence_value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, event));
    REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    return 0;
}

/* Submits until res reaches reclaim state `want` (1 = discarded). */
static int wait_state(void *res, int want, uint64_t *c) {
    for (int i = 0; i < 400; i++) {
        if (reclaim_state(res, c) == want) return 0;
        if (submit()) return 1;
    }
    printf("FAIL texture never reached reclaim state %d (now %d; reclaims %llu restores %llu)\n", want,
           reclaim_state(res, c), (unsigned long long)c[0], (unsigned long long)c[1]);
    return 1;
}

/* Title-style fill: a pattern everywhere (bytes no texel covers keep it),
 * then every mip tiled in through the title's XG computer. */
static int fill(BYTE *mem, BYTE seed) {
    memset(mem, 0xc3 ^ seed, (size_t)length);
    for (UINT m = 0; m < MIPS; m++) {
        UINT w = W >> m ? W >> m : 1, h = H >> m ? H >> m : 1;
        for (UINT y = 0; y < h; y++)
            for (UINT x = 0; x < w * 4; x++) linear[y * w * 4 + x] = (BYTE)(seed + 7 * x + 11 * y + 13 * m);
        CHECK(tile(computer, mem, 0, m, linear, w * 4, w * 4 * h));
    }
    return 0;
}

static int compare(const BYTE *got, const BYTE *want, const char *what) {
    for (UINT64 i = 0; i < length; i++)
        if (got[i] != want[i]) {
            printf("FAIL %s: byte %#llx = %02x, expected %02x\n", what, (unsigned long long)i, got[i], want[i]);
            return 1;
        }
    return 0;
}

/* GPU image mip 0 vs the linear texels of seed. */
static int verify_gpu(ID3D12Resource *image, BYTE seed, const char *what) {
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(image);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_bytes, total;
    ID3D12Device_GetCopyableFootprints(dev, &desc, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = total, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *rb = NULL;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&rb));
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {image, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = rb, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = fp};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    if (submit()) return 1;
    BYTE *p;
    D3D12_RANGE all = {0, (SIZE_T)total}, none = {0, 0};
    CHECK(ID3D12Resource_Map(rb, 0, &all, (void **)&p));
    int bad = 0;
    for (UINT y = 0; y < H && !bad; y++)
        for (UINT x = 0; x < W * 4; x++)
            if (p[(SIZE_T)y * fp.Footprint.RowPitch + x] != (BYTE)(seed + 7 * x + 11 * y)) {
                printf("FAIL %s: GPU texel row %u byte %u = %02x, expected %02x\n", what, y, x,
                       p[(SIZE_T)y * fp.Footprint.RowPitch + x], (BYTE)(seed + 7 * x + 11 * y));
                bad = 1;
                break;
            }
    ID3D12Resource_Unmap(rb, 0, &none);
    ID3D12Resource_Release(rb);
    return bad;
}

static BOOL inaccessible(const void *p) {
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(p, &mbi, sizeof mbi) && mbi.Protect == PAGE_NOACCESS;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    vs_xbox_list = 1;
    HMODULE xm = LoadLibraryA("xmem.dll"), d3d = LoadLibraryA("d3d12_xs.dll"), xg = LoadLibraryA("xg_xs.dll");
    REQUIRE(xm && d3d && xg);
    if (!LoadLibraryA("vispot_unix.dll")) {
        printf("FAIL vispot_unix.dll (Wine builtin Unixlib) not loadable: run through scripts/run.sh\n");
        return 1;
    }
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    reclaim_state = (reclaim_fn)(void *)GetProcAddress(d3d, "VispotTextureReclaimState");
    create_computer_fn layout = (create_computer_fn)(void *)GetProcAddress(xg, "XGCreateTextureComputer");
    xva_fn xva = (xva_fn)(void *)GetProcAddress(xm, "XMemVirtualAlloc");
    xalloc_fn xalloc = (xalloc_fn)(void *)GetProcAddress(xm, "XMemAllocatePhysicalPages");
    xmap_fn xmap = (xmap_fn)(void *)GetProcAddress(xm, "XMemMapPhysicalPages");
    REQUIRE(create && reclaim_state && layout && xva && xalloc && xmap);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
    place_fn place = (place_fn)(*(void ***)dev)[133];
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList,
                                       (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);

    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H,
        .DepthOrArraySize = 1, .MipLevels = MIPS, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
        .Layout = 0x11a};
    CHECK(layout(&desc, &computer));
    void **table = *(void ***)computer;
    length = ((size_fn)table[3])(computer);
    tile = (tile_fn)table[8];
    UINT64 pages = (length + PG - 1) / PG;
    printf("texture: %ux%u RGBA8, %u mips, title layout %llu bytes (%llu pages)\n", W, H, MIPS,
           (unsigned long long)length, (unsigned long long)pages);

    /* Physical pages mapped at two VAs (the title's view and an alias). */
    BYTE *region = xva(NULL, (uint64_t)1 << 30, 0x20402000, 0x21, PAGE_READWRITE);
    REQUIRE(region);
    BYTE *va_a = region, *va_b = region + ((uint64_t)512 << 20);
    uint64_t frames[64], n = pages;
    REQUIRE(pages <= 64 && xalloc(0x280, &n, frames) && n == pages);
    REQUIRE(xmap(va_a, pages, frames) && xmap(va_b, pages, frames));
    if (fill(va_a, 0x10)) return 1;
    REQUIRE(va_b[length - 1] == va_a[length - 1] && va_b[0] == va_a[0]);
    BYTE *expected = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)length);
    REQUIRE(expected);
    memcpy(expected, va_a, (size_t)length);

    /* Private-memory texture, same layout. */
    BYTE *priv = VirtualAlloc(NULL, (SIZE_T)length, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    REQUIRE(priv);
    if (fill(priv, 0x55)) return 1;
    BYTE *expected_priv = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)length);
    REQUIRE(expected_priv);
    memcpy(expected_priv, priv, (size_t)length);

    /* All-zero texture (fresh physical pages), never written. */
    BYTE *va_z = region + ((uint64_t)256 << 20);
    uint64_t zframes[64], zn = pages;
    REQUIRE(xalloc(0x280, &zn, zframes) && zn == pages && xmap(va_z, pages, zframes));
    ID3D12Resource *a = NULL, *p = NULL, *z = NULL;
    CHECK(place(dev, (UINT64)(uintptr_t)va_z, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&z));
    CHECK(place(dev, (UINT64)(uintptr_t)va_a, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&a));
    CHECK(place(dev, (UINT64)(uintptr_t)priv, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&p));
    /* Views in a shader-visible slot: reachable, so bound and uploaded. */
    D3D12_DESCRIPTOR_HEAP_DESC sv = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64,
                                     D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    /* (slot 5 receives the zero texture's view later) */
    ID3D12DescriptorHeap *heap = NULL, *staging = NULL;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &sv, &IID_ID3D12DescriptorHeap, (void **)&heap));
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &cpu, &IID_ID3D12DescriptorHeap, (void **)&staging));
    BYTE *hcpu = (BYTE *)(uintptr_t)((rax_fn)(*(void ***)heap)[9])(heap);
    BYTE *scpu = (BYTE *)(uintptr_t)((rax_fn)(*(void ***)staging)[9])(staging);
    D3D12_CPU_DESCRIPTOR_HANDLE s0 = {(SIZE_T)scpu}, s1 = {(SIZE_T)scpu + 32};
    ID3D12Device_CreateShaderResourceView(dev, a, NULL, s0);
    ID3D12Device_CreateShaderResourceView(dev, p, NULL, s1);
    memcpy(hcpu + 3 * 32, scpu, 64);

    uint64_t c[5];
    if (reclaim_state(a, c) < 0) return 1;
    if (wait_state(a, 1, c) || wait_state(p, 1, c)) return 1;
    REQUIRE(inaccessible(va_a) && inaccessible(va_b) && inaccessible(va_a + length - 1) && inaccessible(priv));
    printf("reclaimed: %llu bytes discarded (reclaims %llu)\n", (unsigned long long)c[2], (unsigned long long)c[0]);
    if (verify_gpu(a, 0x10, "image after reclaim")) return 1;
    REQUIRE(reclaim_state(a, c) == 1); /* a GPU read is not a CPU access */

    /* CPU reads through the alias first, then the title view. */
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    volatile BYTE first = va_b[12345];
    QueryPerformanceCounter(&t1);
    (void)first;
    printf("read fault restore of %llu bytes: %.3f ms\n", (unsigned long long)length,
           1000.0 * (t1.QuadPart - t0.QuadPart) / f.QuadPart);
    REQUIRE(reclaim_state(a, c) == 0);
    if (compare(va_b, expected, "restored bytes via alias") || compare(va_a, expected, "restored bytes via title VA"))
        return 1;
    QueryPerformanceCounter(&t0);
    volatile BYTE pfirst = priv[length / 2];
    QueryPerformanceCounter(&t1);
    (void)pfirst;
    printf("private read fault restore: %.3f ms\n", 1000.0 * (t1.QuadPart - t0.QuadPart) / f.QuadPart);
    if (compare(priv, expected_priv, "restored private bytes")) return 1;
    REQUIRE(c[3] == 0 && c[4] == 0); /* no digest mismatch, no restore failure */

    /* The all-zero texture: reclaimed without an image, reads as zeros. */
    if (wait_state(z, 1, c)) return 1;
    REQUIRE(inaccessible(va_z));
    memset(expected_priv, 0, (size_t)length);
    if (compare(va_z, expected_priv, "zero texture read back")) return 1;
    if (wait_state(z, 1, c)) return 1;
    if (fill(va_z, 0x33)) return 1; /* write fault: reopened, then written */
    REQUIRE(reclaim_state(z, c) == 0);
    D3D12_CPU_DESCRIPTOR_HANDLE s2 = {(SIZE_T)scpu + 64};
    ID3D12Device_CreateShaderResourceView(dev, z, NULL, s2);
    memcpy(hcpu + 5 * 32, scpu + 64, 32); /* now reachable: bound and uploaded */
    if (submit()) return 1;
    if (verify_gpu(z, 0x33, "zero texture written, then bound")) return 1;

    /* Reclaimed again, then the title writes new texels through the alias. */
    if (wait_state(a, 1, c)) return 1;
    REQUIRE(inaccessible(va_b));
    if (fill(va_b, 0x77)) return 1; /* faults, restores, then writes */
    REQUIRE(reclaim_state(a, c) == 0);
    memcpy(expected, va_b, (size_t)length);
    if (compare(va_a, expected, "written bytes via title VA")) return 1;
    if (submit()) return 1; /* re-upload */
    if (verify_gpu(a, 0x77, "re-upload after write to reclaimed pages")) return 1;
    /* And it is reclaimed once more from the new bytes, exactly. */
    if (wait_state(a, 1, c)) return 1;
    if (compare(va_a, expected, "bytes after second reclaim")) return 1;
    REQUIRE(c[3] == 0 && c[4] == 0);
    printf("PASS d3d12 reclaim (two aliases + private + all-zero, exact restore, write re-upload; reclaims %llu restores %llu)\n",
           (unsigned long long)c[0], (unsigned long long)c[1]);
    return 0;
}
