/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Per-unit texture residency through d3d12_xs (texture_upload.c "Residency
 * units"): a reserved texture is backed only for the mips whose title pages
 * are committed, the way the title streams textures.
 *  - a 512x512 RGBA8 texture with 10 mips in private title memory, mip 0's
 *    pages not committed: once reachable, only mips 1-9 are backed and
 *    uploaded exactly (mip 0 reads zero, as an unbacked tile does);
 *  - committing and writing mip 0: the next submission backs it and uploads
 *    it exactly;
 *  - decommitting mip 0 again: its tiles are released, the rest stays exact.
 * --video-plane (run with the default re-check stagger): a Bink-style
 * single-mip R8 plane gets a committed image, never a reserved one. Its bytes
 * start all zero and are then written with plain CPU stores only (no XG call,
 * no page mapping change), in unwatched and in write-watched memory. The very
 * next submission must upload them; zeroed and written again, likewise. As a
 * reserved image it read zero for up to VISPOT_TEX_RECHECK_EVERY (256)
 * submissions, and for good once the VRAM admission gate refused its tile
 * pool (run with VISPOT_TEX_VRAM_GATE_PCT=1): both were the green intro.
 * Under VISPOT_TEX_VRAM_GATE_PCT=1 (every new tile pool over the admission
 * line, nothing idle to evict) the texture in use is still backed at its
 * first submission and reads exactly, never zero.
 * Every byte is checked through GPU readback. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr = (x); if (FAILED(hr)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *place_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
                                   UINT, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *create_computer_fn)(const D3D12_RESOURCE_DESC *, void **);
typedef HRESULT (WINAPI *span_fn)(const void *, UINT, uint64_t *, uint64_t *);
typedef UINT64 (WINAPI *size_fn)(void *);
typedef HRESULT (WINAPI *tile_fn)(void *, void *, UINT, UINT, const void *, UINT, UINT);
typedef int (WINAPI *residency_fn)(void *, uint64_t *);
typedef UINT64 (*rax_fn)(void *);

enum { W = 512, H = 512, MIPS = 10, PG = 4096 };

static ID3D12Device *dev;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static UINT64 fence_value;
static HANDLE event;
static BYTE linear[W * 4 * H];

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
static int idle(UINT n) {
    while (n--) if (submit()) return 1;
    return 0;
}
static UINT mw(UINT k) { return W >> k ? W >> k : 1; }
static UINT mh(UINT k) { return H >> k ? H >> k : 1; }
static BYTE texel(UINT k, UINT x, UINT y, BYTE seed) { return (BYTE)(seed + 13 * k + 7 * x + 11 * y); }
static void fill(UINT k, BYTE seed) {
    for (UINT y = 0; y < mh(k); ++y)
        for (UINT x = 0; x < mw(k) * 4; ++x) linear[y * mw(k) * 4 + x] = texel(k, x, y, seed);
}

/* Reads mip k back; zero: expect all zero bytes, else the fill(k, seed) pattern. */
static int verify(ID3D12Resource *image, UINT k, BYTE seed, BOOL zero, const char *what) {
    D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H,
        .DepthOrArraySize = 1, .MipLevels = MIPS, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_bytes, total;
    ID3D12Device_GetCopyableFootprints(dev, &d, k, 1, 0, &fp, &rows, &row_bytes, &total);
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = total, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *rb = NULL;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&rb));
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                                       .SubresourceIndex = k};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = rb, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = fp};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    if (submit()) return 1;
    D3D12_RANGE all = {0, (SIZE_T)total}, none = {0, 0};
    BYTE *p;
    CHECK(ID3D12Resource_Map(rb, 0, &all, (void **)&p));
    int bad = 0;
    for (UINT y = 0; y < mh(k) && !bad; ++y)
        for (UINT x = 0; x < mw(k) * 4; ++x) {
            BYTE want = zero ? 0 : texel(k, x, y, seed), got = p[(SIZE_T)y * fp.Footprint.RowPitch + x];
            if (got != want) {
                printf("FAIL %s: mip %u row %u byte %u = %02x, expected %02x\n", what, k, y, x, got, want);
                bad = 1;
                break;
            }
        }
    ID3D12Resource_Unmap(rb, 0, &none);
    ID3D12Resource_Release(rb);
    return bad;
}

/* Reads the single-mip R8 texture back; every byte must equal want. */
static int verify_r8(ID3D12Resource *image, UINT w, UINT h, BYTE want, const char *what) {
    D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = w, .Height = h,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8_UNORM, .SampleDesc.Count = 1};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_bytes, total;
    ID3D12Device_GetCopyableFootprints(dev, &d, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = total, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *rb = NULL;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&rb));
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = rb, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = fp};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    if (submit()) return 1;
    D3D12_RANGE all = {0, (SIZE_T)total}, none = {0, 0};
    BYTE *p;
    CHECK(ID3D12Resource_Map(rb, 0, &all, (void **)&p));
    int bad = 0;
    for (UINT y = 0; y < h && !bad; ++y)
        for (UINT x = 0; x < w; ++x)
            if (p[(SIZE_T)y * fp.Footprint.RowPitch + x] != want) {
                printf("FAIL %s: row %u byte %u = %02x, expected %02x\n", what, y, x,
                       p[(SIZE_T)y * fp.Footprint.RowPitch + x], want);
                bad = 1;
                break;
            }
    ID3D12Resource_Unmap(rb, 0, &none);
    ID3D12Resource_Release(rb);
    return bad;
}

/* --video-plane: see the header. hcpu/scpu: shader-visible and staging heaps. */
static int video_plane_case(create_computer_fn layout, residency_fn residency, BYTE *hcpu, BYTE *scpu) {
    enum { PW = 1024, PH = 512 }; /* 512 KiB: above the reserved-image minimum */
    D3D12_RESOURCE_DESC pd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = PW, .Height = PH,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8_UNORM, .SampleDesc.Count = 1,
        .Layout = 0x11a};
    void *pc = NULL;
    CHECK(layout(&pd, &pc));
    UINT64 plen = ((size_fn)(*(void ***)pc)[3])(pc);
    place_fn place = (place_fn)(*(void ***)dev)[133];
    char gate[8];
    const BOOL gated = GetEnvironmentVariableA("VISPOT_TEX_VRAM_GATE_PCT", gate, sizeof gate) && atoi(gate) == 1;
    for (UINT watched = 0; watched < 2; watched++) {
        const char *kind = watched ? "write-watched" : "unwatched";
        BYTE *pmem = VirtualAlloc(NULL, plen, MEM_RESERVE | MEM_COMMIT | (watched ? MEM_WRITE_WATCH : 0),
                                  PAGE_READWRITE);
        REQUIRE(pmem);
        ID3D12Resource *v = NULL;
        CHECK(place(dev, (UINT64)(uintptr_t)pmem, &pd, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                    (void **)&v));
        uint64_t c[5];
        if (residency(v, c) >= 0) {
            printf("FAIL %s video plane got a reserved image (its tiles can be refused or released)\n", kind);
            return 1;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE s = {(SIZE_T)scpu + (2 + watched) * 32};
        ID3D12Device_CreateShaderResourceView(dev, v, NULL, s);
        memcpy(hcpu + (4 + watched) * 32, scpu + (2 + watched) * 32, 32);
        D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {v, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}};
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
        if (idle(3)) return 1;
        char what[96];
        snprintf(what, sizeof what, "%s plane before its first frame", kind);
        if (verify_r8(v, PW, PH, 0, what)) return 1;
        /* Bink decodes a frame: plain stores, nothing else. Neutral chroma. */
        memset(pmem, 0x80, plen);
        snprintf(what, sizeof what, "%s plane, next submission after its first frame", kind);
        if (verify_r8(v, PW, PH, 0x80, what)) return 1;
        /* A black frame (all zero) for a while. */
        memset(pmem, 0, plen);
        if (idle(8)) return 1;
        snprintf(what, sizeof what, "%s plane, black frame", kind);
        if (verify_r8(v, PW, PH, 0, what)) return 1;
        memset(pmem, 0x5a, plen);
        snprintf(what, sizeof what, "%s plane, next submission after a black frame", kind);
        if (verify_r8(v, PW, PH, 0x5a, what)) return 1;
        /* Zero, then content again on the next frame. */
        memset(pmem, 0, plen);
        if (idle(1)) return 1;
        memset(pmem, 0x33, plen);
        snprintf(what, sizeof what, "%s plane, content right after a zero frame", kind);
        if (verify_r8(v, PW, PH, 0x33, what)) return 1;
        if (idle(8)) return 1;
        snprintf(what, sizeof what, "%s plane, settled after a zero frame", kind);
        if (verify_r8(v, PW, PH, 0x33, what)) return 1;
    }
    printf("PASS d3d12 video plane residency (committed plane%s; plain CPU writes uploaded by the next "
           "submission, unwatched and write-watched)\n", gated ? " under a 1% VRAM admission gate" : "");
    return 0;
}

int main(int argc, char **argv) {
    vs_xbox_list = 1;
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll"), xg = LoadLibraryA("xg_xs.dll");
    REQUIRE(d3d && xg);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    residency_fn residency = (residency_fn)(void *)GetProcAddress(d3d, "VispotTextureResidency");
    create_computer_fn layout = (create_computer_fn)(void *)GetProcAddress(xg, "XGCreateTextureComputer");
    span_fn span = (span_fn)(void *)GetProcAddress(xg, "VispotXGSubresourceSpan");
    REQUIRE(create && residency && layout && span);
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
    void *computer = NULL;
    CHECK(layout(&desc, &computer));
    void **table = *(void ***)computer;
    UINT64 length = ((size_fn)table[3])(computer);
    tile_fn tile = (tile_fn)table[8];
    /* Mip 0's pages: those entirely inside its span and outside every other mip's span. */
    uint64_t off[MIPS], sz[MIPS];
    for (UINT k = 0; k < MIPS; k++) CHECK(span(computer, k, &off[k], &sz[k]));
    uint64_t lo = (off[0] + PG - 1) & ~(uint64_t)(PG - 1), hi = (off[0] + sz[0]) & ~(uint64_t)(PG - 1);
    for (UINT k = 1; k < MIPS; k++) REQUIRE(off[k] + sz[k] <= lo || off[k] >= hi);
    REQUIRE(hi - lo >= 15 * 65536); /* (nearly) all of mip 0's 16 tiles */

    /* The whole layout in scratch memory; title memory gets all but mip 0. */
    SIZE_T reserve = (length + PG - 1) & ~(SIZE_T)(PG - 1);
    BYTE *scratch = VirtualAlloc(NULL, reserve, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    BYTE *mem = VirtualAlloc(NULL, reserve, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    REQUIRE(scratch && mem);
    for (UINT k = 0; k < MIPS; k++) {
        fill(k, 0x30);
        CHECK(tile(computer, scratch, 0, k, linear, mw(k) * 4, mw(k) * 4 * mh(k)));
    }
    if (lo) REQUIRE(VirtualAlloc(mem, lo, MEM_COMMIT, PAGE_READWRITE));
    if (reserve > hi) REQUIRE(VirtualAlloc(mem + hi, reserve - hi, MEM_COMMIT, PAGE_READWRITE));
    memcpy(mem, scratch, lo);
    memcpy(mem + hi, scratch + hi, reserve - hi);

    ID3D12Resource *t = NULL;
    CHECK(place(dev, (UINT64)(uintptr_t)mem, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&t));
    uint64_t c[5];
    if (residency(t, c) < 0) {
        printf("SKIP reserved textures unavailable on this device\nPASS d3d12 partial residency (skipped)\n");
        return 0;
    }
    /* Reach it: a view in a shader-visible slot. */
    D3D12_DESCRIPTOR_HEAP_DESC sv = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16,
                                     D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC cpu_only = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap *heap = NULL, *staging = NULL;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &sv, &IID_ID3D12DescriptorHeap, (void **)&heap));
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &cpu_only, &IID_ID3D12DescriptorHeap, (void **)&staging));
    BYTE *hcpu = (BYTE *)(uintptr_t)((rax_fn)(*(void ***)heap)[9])(heap);
    BYTE *scpu = (BYTE *)(uintptr_t)((rax_fn)(*(void ***)staging)[9])(staging);
    if (argc > 1 && !strcmp(argv[1], "--video-plane")) return video_plane_case(layout, residency, hcpu, scpu);
    D3D12_CPU_DESCRIPTOR_HANDLE s0 = {(SIZE_T)scpu};
    ID3D12Device_CreateShaderResourceView(dev, t, NULL, s0);
    memcpy(hcpu + 2 * 32, scpu, 32);
    D3D12_RESOURCE_BARRIER to_src = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &to_src);
    if (idle(2)) return 1;
    char gate[8];
    if (GetEnvironmentVariableA("VISPOT_TEX_VRAM_GATE_PCT", gate, sizeof gate) && atoi(gate) == 1) {
        /* Admission gate at 1% of the budget: every new tile pool is over the
         * line and nothing is idle to evict, yet the texture is in use (a view
         * in a shader-visible slot). It must be backed by its first submission
         * and read exactly: an unbacked texture reads zero (the missing menu
         * glyphs and the green intro under a squeezed VRAM budget). */
        if (residency(t, c) != 1 || !c[3]) {
            printf("FAIL texture in use left unbacked under the VRAM admission gate: %llu of %llu tiles\n",
                   (unsigned long long)c[3], (unsigned long long)c[4]);
            return 1;
        }
        for (UINT k = 1; k < MIPS; k++)
            if (verify(t, k, 0x30, FALSE, "in use under the gate")) return 1;
        if (verify(t, 0, 0, TRUE, "unmapped mip 0 under the gate")) return 1;
        printf("PASS d3d12 residency gate (texture in use bound past the gate at once: %llu of %llu tiles, "
               "mapped mips exact)\n", (unsigned long long)c[3], (unsigned long long)c[4]);
        return 0;
    }
    REQUIRE(residency(t, c) == 1);
    uint64_t total = c[4], partial = c[3];
    if (!(partial && partial + 15 <= total)) {
        printf("FAIL mip 0 backed without title pages: %llu of %llu tiles bound\n", (unsigned long long)partial,
               (unsigned long long)total);
        return 1;
    }
    for (UINT k = 1; k < MIPS; k++)
        if (verify(t, k, 0x30, FALSE, "partly mapped")) return 1;
    if (verify(t, 0, 0, TRUE, "unbacked mip 0")) return 1;

    /* The title maps mip 0 and streams it in. */
    REQUIRE(VirtualAlloc(mem + lo, hi - lo, MEM_COMMIT, PAGE_READWRITE));
    fill(0, 0x5a);
    CHECK(tile(computer, scratch, 0, 0, linear, W * 4, W * 4 * H));
    memcpy(mem + lo, scratch + lo, hi - lo);
    if (lo != off[0] || hi != off[0] + sz[0]) /* mip 0 bytes on shared pages */
        memcpy(mem + off[0], scratch + off[0], sz[0]);
    if (idle(2)) return 1;
    REQUIRE(residency(t, c) == 1);
    if (c[3] != total) {
        printf("FAIL mip 0 not backed after its pages were mapped: %llu of %llu\n", (unsigned long long)c[3],
               (unsigned long long)total);
        return 1;
    }
    if (verify(t, 0, 0x5a, FALSE, "streamed-in mip 0")) return 1;
    for (UINT k = 1; k < MIPS; k++)
        if (verify(t, k, 0x30, FALSE, "after streaming mip 0")) return 1;

    /* The title unmaps mip 0 again: its tiles are released. */
    REQUIRE(VirtualFree(mem + lo, hi - lo, MEM_DECOMMIT));
    if (idle(4)) return 1;
    REQUIRE(residency(t, c) == 1);
    if (c[3] != partial) {
        printf("FAIL mip 0 tiles not released after unmapping: %llu bound, expected %llu\n", (unsigned long long)c[3],
               (unsigned long long)partial);
        return 1;
    }
    for (UINT k = 1; k < MIPS; k++)
        if (verify(t, k, 0x30, FALSE, "after unmapping mip 0")) return 1;

    /* The title recycles mip 1's pages for a newer texture: A's units there
     * are released, A's other mips stay exact. */
    D3D12_RESOURCE_DESC nd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 128, .Height = 128,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
        .Layout = 0x11a};
    void *nc = NULL;
    CHECK(layout(&nd, &nc));
    UINT64 nlen = ((size_fn)(*(void ***)nc)[3])(nc);
    uint64_t at = off[1] & ~(uint64_t)0xffff;
    REQUIRE(at + nlen <= lo || at >= hi); /* on committed pages, not mip 0's */
    ID3D12Resource *n = NULL;
    CHECK(place(dev, (UINT64)(uintptr_t)(mem + at), &nd, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&n));
    if (idle(4)) return 1;
    REQUIRE(residency(t, c) == 1);
    if (!(c[3] < partial)) {
        printf("FAIL superseded units kept: %llu bound, %llu before\n", (unsigned long long)c[3],
               (unsigned long long)partial);
        return 1;
    }
    uint64_t superseded = partial - c[3];
    UINT exact = 0;
    for (UINT k = 1; k < MIPS; k++) {
        if (off[k] < at + nlen && off[k] + sz[k] > at) continue; /* under the newer texture */
        if (verify(t, k, 0x30, FALSE, "beside a superseded mip")) return 1;
        exact++;
    }
    REQUIRE(exact >= 1);

    /* All-zero title bytes need no tiles; content arriving binds and uploads
     * it exactly, and zeroing it again releases it. */
    D3D12_RESOURCE_DESC zd = desc;
    zd.MipLevels = 1;
    void *zc = NULL;
    CHECK(layout(&zd, &zc));
    UINT64 zlen = ((size_fn)(*(void ***)zc)[3])(zc);
    BYTE *zmem = VirtualAlloc(NULL, zlen, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    REQUIRE(zmem);
    ID3D12Resource *z = NULL;
    CHECK(place(dev, (UINT64)(uintptr_t)zmem, &zd, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&z));
    D3D12_CPU_DESCRIPTOR_HANDLE s1 = {(SIZE_T)scpu + 32};
    ID3D12Device_CreateShaderResourceView(dev, z, NULL, s1);
    memcpy(hcpu + 3 * 32, scpu + 32, 32);
    D3D12_RESOURCE_BARRIER zsrc = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {z, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &zsrc);
    if (idle(2)) return 1;
    residency(z, c);
    if (c[3]) {
        printf("FAIL all-zero texture backed: %llu of %llu tiles\n", (unsigned long long)c[3], (unsigned long long)c[4]);
        return 1;
    }
    if (verify(z, 0, 0, TRUE, "all-zero texture")) return 1;
    fill(0, 0x77);
    CHECK(((tile_fn)(*(void ***)zc)[8])(zc, zmem, 0, 0, linear, W * 4, W * 4 * H));
    if (idle(2)) return 1;
    REQUIRE(residency(z, c) == 1 && c[3] == c[4]);
    if (verify(z, 0, 0x77, FALSE, "content after zero")) return 1;
    memset(zmem, 0, zlen);
    if (idle(6)) return 1;
    residency(z, c);
    if (c[3]) {
        printf("FAIL zeroed texture kept %llu tiles\n", (unsigned long long)c[3]);
        return 1;
    }
    if (verify(z, 0, 0, TRUE, "zeroed again")) return 1;

    printf("PASS d3d12 partial residency (zero content unbacked, bound on write, released on zero; "
           "%llu of %llu tiles while mip 0 unmapped; bound, uploaded and released "
           "with its pages; %llu superseded tiles released, %u other mips exact)\n", (unsigned long long)partial,
           (unsigned long long)total, (unsigned long long)superseded, exact);
    return 0;
}
