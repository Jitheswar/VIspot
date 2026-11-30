/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Texture residency through d3d12_xs (texture_upload.c, residency.h):
 *  - a CPU-sourced placed texture gets a reserved image that stays unbacked
 *    until something can reach it;
 *  - a view in a shader-visible slot binds it and uploads it in full;
 *  - once no slot references it, VRAM pressure (forced by the runner with
 *    VISPOT_TEX_VRAM_HEADROOM_MIB) unbinds it;
 *  - reaching it again rebinds it and re-uploads the title bytes exactly,
 *    including CPU writes made while it was unbacked;
 *  - a GPU-written texture (copy destination) is never unbound.
 * Every byte is checked through GPU readback. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdint.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr = (x); if (FAILED(hr)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *place_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
                                   UINT, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *create_computer_fn)(const D3D12_RESOURCE_DESC *, void **);
typedef UINT64 (WINAPI *size_fn)(void *);
typedef HRESULT (WINAPI *tile_fn)(void *, void *, UINT, UINT, const void *, UINT, UINT);
typedef int (WINAPI *residency_fn)(void *, uint64_t *);
typedef UINT64 (*rax_fn)(void *);

enum { W = 512, H = 512, PITCH = W * 4 };

static ID3D12Device *dev;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static UINT64 fence_value;
static HANDLE event;
static residency_fn residency;
static BYTE linear[PITCH * H];

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap = {.Type = type};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size,
        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *res = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                    NULL, &IID_ID3D12Resource, (void **)&res))) return NULL;
    return res;
}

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

static void fill(BYTE seed) {
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < PITCH; ++x) linear[y * PITCH + x] = (BYTE)(seed + 7 * x + 11 * y);
}

/* Reads the whole image back and compares it with `linear`. */
static int verify(ID3D12Resource *image, ID3D12Resource *readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp,
                  const char *what) {
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = *fp};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    if (submit()) return 1;
    D3D12_RANGE all = {0, (SIZE_T)fp->Footprint.RowPitch * H}, none = {0, 0};
    BYTE *p;
    CHECK(ID3D12Resource_Map(readback, 0, &all, (void **)&p));
    for (UINT y = 0; y < H; ++y)
        if (memcmp(p + (SIZE_T)y * fp->Footprint.RowPitch, linear + y * PITCH, PITCH)) {
            for (UINT x = 0; x < PITCH; ++x)
                if (p[(SIZE_T)y * fp->Footprint.RowPitch + x] != linear[y * PITCH + x]) {
                    printf("FAIL %s: row %u byte %u = %02x, expected %02x\n", what, y, x,
                           p[(SIZE_T)y * fp->Footprint.RowPitch + x], linear[y * PITCH + x]);
                    break;
                }
            ID3D12Resource_Unmap(readback, 0, &none);
            return 1;
        }
    ID3D12Resource_Unmap(readback, 0, &none);
    return 0;
}

/* The checks need next-submission CPU-write scans and forced VRAM pressure
 * (a headroom no budget covers, so unreachable textures are unbound after 8
 * submissions instead of 120). Set before d3d12_xs reads them; a caller's
 * value wins. */
static void default_env(const char *name, const char *value) {
    if (!GetEnvironmentVariableA(name, NULL, 0)) SetEnvironmentVariableA(name, value);
}

int main(void) {
    default_env("VISPOT_TEX_SCAN_PERIOD", "1");
    default_env("VISPOT_TEX_VRAM_HEADROOM_MIB", "1000000");
    vs_xbox_list = 1;
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll"), xg = LoadLibraryA("xg_xs.dll");
    REQUIRE(d3d && xg);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    residency = (residency_fn)(void *)GetProcAddress(d3d, "VispotTextureResidency");
    create_computer_fn layout = (create_computer_fn)(void *)GetProcAddress(xg, "XGCreateTextureComputer");
    REQUIRE(create && residency && layout);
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

    /* Two 1 MiB tiled RGBA8 textures in write-watched title memory. */
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
        .Layout = 0x11a};
    void *computer = NULL;
    CHECK(layout(&desc, &computer));
    void **table = *(void ***)computer;
    UINT64 length = ((size_fn)table[3])(computer);
    tile_fn tile = (tile_fn)table[8];
    BYTE *mem_a = VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    BYTE *mem_b = VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    REQUIRE(mem_a && mem_b);
    fill(0x40);
    CHECK(tile(computer, mem_b, 0, 0, linear, PITCH, PITCH * H));
    fill(0x10);
    CHECK(tile(computer, mem_a, 0, 0, linear, PITCH, PITCH * H));
    ID3D12Resource *a = NULL, *b = NULL;
    CHECK(place(dev, (UINT64)(uintptr_t)mem_a, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&a));
    CHECK(place(dev, (UINT64)(uintptr_t)mem_b, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                (void **)&b));
    uint64_t c[5];
    if (residency(a, c) < 0) {
        printf("SKIP reserved textures unavailable on this device: committed images (residency off)\n");
        printf("PASS d3d12 residency (skipped)\n");
        return 0;
    }
    if (idle(2)) return 1;
    REQUIRE(residency(a, c) == 0); /* lazy: nothing can reach it yet */
    uint64_t binds0 = c[0];

    /* A view of A in a shader-visible slot (title-style raw record copy). */
    D3D12_DESCRIPTOR_HEAP_DESC sv = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64,
                                     D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC cpu_only = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap *heap = NULL, *staging = NULL;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &sv, &IID_ID3D12DescriptorHeap, (void **)&heap));
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &cpu_only, &IID_ID3D12DescriptorHeap, (void **)&staging));
    BYTE *hcpu = (BYTE *)(uintptr_t)((rax_fn)(*(void ***)heap)[9])(heap);
    BYTE *scpu = (BYTE *)(uintptr_t)((rax_fn)(*(void ***)staging)[9])(staging);
    D3D12_CPU_DESCRIPTOR_HANDLE s0 = {(SIZE_T)scpu}, s1 = {(SIZE_T)scpu + 32};
    ID3D12Device_CreateShaderResourceView(dev, a, NULL, s0);
    ID3D12Device_CreateShaderResourceView(dev, b, NULL, s1);
    memcpy(hcpu + 3 * 32, scpu, 32);
    if (idle(1)) return 1;
    REQUIRE(residency(a, c) == 1 && c[0] > binds0);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_bytes, total;
    D3D12_RESOURCE_DESC linear_desc = desc;
    linear_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ID3D12Device_GetCopyableFootprints(dev, &linear_desc, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    ID3D12Resource *readback = buffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    REQUIRE(readback);
    D3D12_RESOURCE_BARRIER to_src = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {a, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &to_src);
    if (verify(a, readback, &fp, "first bind")) return 1;

    /* Replace A's slot with B: nothing references A any more. */
    memcpy(hcpu + 3 * 32, scpu + 32, 32);
    if (idle(40)) return 1;
    REQUIRE(residency(b, c) == 1);
    if (residency(a, c) != 0 || !c[1]) {
        printf("FAIL A not unbound under forced pressure (state %d, evictions %llu)\n", residency(a, c),
               (unsigned long long)c[1]);
        return 1;
    }

    /* CPU writes while unbacked, then reach it again through a copy. */
    fill(0x99);
    CHECK(tile(computer, mem_a, 0, 0, linear, PITCH, PITCH * H));
    if (verify(a, readback, &fp, "rebind after eviction")) return 1;
    REQUIRE(residency(a, c) == 1);

    /* GPU-written: copy GPU data into A; it must keep that data. */
    ID3D12Resource *upload = buffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    REQUIRE(upload);
    fill(0xd1);
    BYTE *p;
    D3D12_RANGE none = {0, 0};
    CHECK(ID3D12Resource_Map(upload, 0, &none, (void **)&p));
    for (UINT y = 0; y < H; ++y) memcpy(p + (SIZE_T)y * fp.Footprint.RowPitch, linear + y * PITCH, PITCH);
    ID3D12Resource_Unmap(upload, 0, NULL);
    D3D12_RESOURCE_BARRIER to_dst = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {a, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &to_dst);
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = fp};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = a, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    to_dst.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_dst.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &to_dst);
    if (submit() || idle(40)) return 1;
    REQUIRE(residency(a, c) == 1);
    if (verify(a, readback, &fp, "pinned GPU-written texture")) return 1;

    printf("PASS d3d12 residency (lazy bind, eviction, exact re-upload, pinning; binds %llu evictions %llu)\n",
           (unsigned long long)c[0], (unsigned long long)c[1]);
    return 0;
}
