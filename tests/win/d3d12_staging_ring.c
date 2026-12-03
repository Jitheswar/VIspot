/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Texture staging ring (story-loading 12.26): with a fixed 1 MiB ring, each
 * pass stages 3 MiB of tiled BC3 texels, so the ring wraps several times and
 * allocations are reused only after their upload batch's fence completes.
 * Every round rewrites every texture with a new pattern; a stale or
 * overwritten staging byte shows up in the readback. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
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
typedef void (WINAPI *stats_fn)(UINT64 out[7]);

enum { TEXTURES = 12, ROUNDS = 4, SIDE = 512 };

static BYTE pattern(UINT round, UINT tex, UINT x, UINT y) {
    return (BYTE)(59 * round + 31 * tex + 17 * x + 13 * y + 7 * (x >> 8) + 1);
}

int main(void) {
    if (!GetEnvironmentVariableA("VISPOT_TEX_RING_MIB", NULL, 0)) SetEnvironmentVariableA("VISPOT_TEX_RING_MIB", "1");
    if (!GetEnvironmentVariableA("VISPOT_TEX_SCAN_PERIOD", NULL, 0)) SetEnvironmentVariableA("VISPOT_TEX_SCAN_PERIOD", "1");
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    stats_fn stats = (stats_fn)(void *)GetProcAddress(d3d, "VispotTextureRingStats");
    REQUIRE(create && stats);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev = NULL;
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
    vs_xbox_list = 1;
    HMODULE xg = LoadLibraryA("xg_xs.dll");
    REQUIRE(xg);
    create_computer_fn layout = (create_computer_fn)(void *)GetProcAddress(xg, "XGCreateTextureComputer");
    REQUIRE(layout);
    place_fn place = (place_fn)(*(void ***)dev)[133];

    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = SIDE, .Height = SIDE, .DepthOrArraySize = 1, .MipLevels = 1,
        .Format = DXGI_FORMAT_BC3_UNORM, .SampleDesc.Count = 1, .Layout = 0x11a};
    void *computer = NULL;
    CHECK(layout(&desc, &computer));
    void **table = *(void ***)computer;
    const UINT64 length = ((size_fn)table[3])(computer);
    tile_fn tile = (tile_fn)table[8];

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 rowbytes, total;
    D3D12_RESOURCE_DESC linear_desc = desc;
    linear_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ID3D12Device_GetCopyableFootprints(dev, &linear_desc, 0, 1, 0, &fp, &rows, &rowbytes, &total);
    const UINT64 slot = (total + 511) & ~(UINT64)511;
    REQUIRE(slot * TEXTURES > (3u << 20) - 1);

    BYTE *memory[TEXTURES];
    ID3D12Resource *image[TEXTURES];
    for (UINT i = 0; i < TEXTURES; ++i) {
        memory[i] = VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        REQUIRE(memory[i]);
        CHECK(place(dev, (UINT64)(uintptr_t)memory[i], &desc, D3D12_RESOURCE_STATE_COPY_SOURCE,
                    NULL, &IID_ID3D12Resource, (void **)&image[i]));
    }
    BYTE *linear = HeapAlloc(GetProcessHeap(), 0, rowbytes * rows);
    REQUIRE(linear);

    D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *a;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    CHECK(ID3D12Device_CreateCommandQueue(dev, &queue_desc, &IID_ID3D12CommandQueue, (void **)&q));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, queue_desc.Type, &IID_ID3D12CommandAllocator, (void **)&a));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, queue_desc.Type, a, NULL,
                                       &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rb_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = slot * TEXTURES,
        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *readback = NULL;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);

    for (UINT round = 0; round < ROUNDS; ++round) {
        for (UINT i = 0; i < TEXTURES; ++i) {
            for (UINT y = 0; y < rows; ++y)
                for (UINT x = 0; x < rowbytes; ++x) linear[y * rowbytes + x] = pattern(round, i, x, y);
            CHECK(tile(computer, memory[i], 0, 0, linear, (UINT)rowbytes, (UINT)(rowbytes * rows)));
        }
        if (round) {
            CHECK(ID3D12CommandAllocator_Reset(a));
            CHECK(ID3D12GraphicsCommandList_Reset(list, a, NULL));
        }
        for (UINT i = 0; i < TEXTURES; ++i) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT f = fp;
            f.Offset = slot * i;
            D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image[i],
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = readback,
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = f};
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        }
        CHECK(ID3D12GraphicsCommandList_Close(list));
        ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
        ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
        CHECK(ID3D12CommandQueue_Signal(q, fence, round + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, round + 1, event));
        REQUIRE(WaitForSingleObject(event, 20000) == WAIT_OBJECT_0);
        BYTE *mapped;
        D3D12_RANGE all = {0, slot * TEXTURES}, none = {0, 0};
        CHECK(ID3D12Resource_Map(readback, 0, &all, (void **)&mapped));
        for (UINT i = 0; i < TEXTURES; ++i)
            for (UINT y = 0; y < rows; ++y)
                for (UINT x = 0; x < rowbytes; ++x) {
                    BYTE actual = mapped[slot * i + y * fp.Footprint.RowPitch + x];
                    BYTE expected = pattern(round, i, x, y);
                    if (actual != expected) {
                        printf("FAIL round=%u texture=%u row=%u byte=%u actual=%02x expected=%02x\n",
                               round, i, y, x, actual, expected);
                        return 1;
                    }
                }
        ID3D12Resource_Unmap(readback, 0, &none);
    }
    UINT64 st[7];
    stats(st);
    printf("ring %llu KiB, %llu allocations, %llu full waits, %llu early submits, %llu own buffers, %llu grows, "
           "%llu pooled batches\n", (unsigned long long)(st[0] >> 10), (unsigned long long)st[1],
           (unsigned long long)st[2], (unsigned long long)st[3], (unsigned long long)st[4],
           (unsigned long long)st[5], (unsigned long long)st[6]);
    REQUIRE(st[0] == (1u << 20));            /* fixed size: never grew */
    REQUIRE(st[5] == 1);
    REQUIRE(st[4] == 0);                     /* no per-texture driver allocation */
    REQUIRE(st[1] >= TEXTURES * ROUNDS);     /* every texture staged every round */
    REQUIRE(st[2] > 0 && st[3] > 0);         /* wrapped under fences */
    REQUIRE(st[6] > 0);                      /* batch objects reused */
    printf("PASS d3d12 staging ring wraps under fences\n");
    return 0;
}
