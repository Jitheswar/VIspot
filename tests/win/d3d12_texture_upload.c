/* SPDX-License-Identifier: MIT OR Apache-2.0 */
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
typedef UINT64 (WINAPI *offset_fn)(void *, UINT, UINT, UINT64, UINT, UINT, UINT, UINT *);
typedef HRESULT (WINAPI *tile_fn)(void *, void *, UINT, UINT, const void *, UINT, UINT);

enum { MIPS = 4, SUBS = MIPS * 2 };

static int complete_storage_write(BYTE *destination) {
    const GUID factory_iid = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
    const GUID queue_iid = {0x3c02cb0c, 0xc050, 0x4195, {0x99, 0xa1, 0xa1, 0xce, 0x94, 0xba, 0x33, 0xc5}};
    HMODULE ds = LoadLibraryA("XCRDAPI.dll");
    REQUIRE(ds);
    typedef HRESULT (WINAPI *get_factory_fn)(REFIID, void **);
    typedef HRESULT (WINAPI *queue_fn)(void *, const void *, REFIID, void **);
    typedef void (WINAPI *submit_fn)(void *);
    typedef void (WINAPI *event_fn)(void *, HANDLE);
    typedef void (WINAPI *request_fn)(void *, const void *);
    get_factory_fn get_factory = (get_factory_fn)(void *)GetProcAddress(ds, "DStorageGetFactory");
    REQUIRE(get_factory);
    IUnknown *factory = NULL, *queue = NULL;
    CHECK(get_factory(&factory_iid, (void **)&factory));
    const struct {
        UINT64 source_type;
        UINT16 capacity;
        INT8 priority;
        const char *name;
    } desc = {1, 8, 2, "texture upload test"};
    CHECK(((queue_fn)(*(void ***)factory)[3])(factory, &desc, &queue_iid, (void **)&queue));
    BYTE source = *destination;
    const struct {
        UINT64 options;
        void *destination;
        UINT64 page_offset;
        UINT32 destination_size;
        void *source;
        UINT64 offset;
        UINT32 source_size, intermediate_size;
        UINT64 tag;
        const char *name;
    } request = {0x400000, destination, 0, 1, &source, 0, 1, 0, 0, NULL};
    void **slots = *(void ***)queue;
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);
    ((request_fn)slots[3])(queue, &request);
    ((event_fn)slots[12])(queue, event);
    ((submit_fn)slots[6])(queue);
    REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    IUnknown_Release(queue);
    IUnknown_Release(factory);
    CloseHandle(event);
    return 0;
}

static ID3D12Resource *buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size,
                              D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap = {.Type = type};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size,
        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *res = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                    NULL, &IID_ID3D12Resource, (void **)&res))) return NULL;
    return res;
}

static BYTE pattern(UINT sub, UINT x, UINT y) {
    return (BYTE)(31 * sub + 17 * x + 13 * y + 1);
}

static void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *res, UINT sub,
                    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {res, sub, before, after}};
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
}

static int test_upload(ID3D12Device *dev, BOOL watched) {
    vs_xbox_list = 1;
    HMODULE xg = LoadLibraryA("xg_xs.dll");
    REQUIRE(xg);
    create_computer_fn layout = (create_computer_fn)(void *)GetProcAddress(xg, "XGCreateTextureComputer");
    REQUIRE(layout);
    place_fn place = (place_fn)(*(void ***)dev)[133];

    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = 128, .Height = 68, .DepthOrArraySize = 2, .MipLevels = MIPS,
        .Format = DXGI_FORMAT_BC3_UNORM, .SampleDesc.Count = 1, .Layout = 0x11a};
    void *computer = NULL;
    CHECK(layout(&desc, &computer));
    void **table = *(void ***)computer;
    UINT64 length = ((size_fn)table[3])(computer);
    offset_fn offset = (offset_fn)table[6];
    tile_fn tile = (tile_fn)table[8];
    HANDLE mapping = watched ? NULL :
        CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)length, NULL);
    BYTE *memory = watched ? VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE) :
                            MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, length);
    REQUIRE(memory);
    ID3D12Resource *image = NULL;
    CHECK(place(dev, (UINT64)(uintptr_t)memory, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, &IID_ID3D12Resource, (void **)&image));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[SUBS];
    UINT rows[SUBS];
    UINT64 rowbytes[SUBS], total;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ID3D12Device_GetCopyableFootprints(dev, &desc, 0, SUBS, 0, fp, rows, rowbytes, &total);
    BYTE linear[32 * 17 * 16];
    for (UINT i = 0; i < SUBS; ++i) {
        for (UINT y = 0; y < rows[i]; ++y)
            for (UINT x = 0; x < rowbytes[i]; ++x)
                linear[y * rowbytes[i] + x] = pattern(i, x, y);
        if (i == 0) {
            CHECK(tile(computer, memory, 0, i, linear, (UINT)rowbytes[i], (UINT)(rowbytes[i] * rows[i])));
        } else {
            for (UINT y = 0; y < rows[i]; ++y) {
                for (UINT x = 0; x < rowbytes[i]; x += 16) {
                    UINT64 address = offset(computer, 0, i % MIPS, x / 16, y, i / MIPS, 0, NULL);
                    REQUIRE(address < length && length - address >= 16);
                    memcpy(memory + address, linear + y * rowbytes[i] + x, 16);
                }
            }
        }
    }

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
    ID3D12Resource *readback = buffer(dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *gpu_data = buffer(dev, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    REQUIRE(readback && gpu_data);
    D3D12_RANGE none = {0, 0}, all = {0, total};
    BYTE *mapped;
    CHECK(ID3D12Resource_Map(gpu_data, 0, &none, (void **)&mapped));
    memset(mapped, 0xc5, total);
    ID3D12Resource_Unmap(gpu_data, 0, NULL);
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);

    const UINT changed = SUBS - 1, sibling = SUBS - 2;
    UINT64 changed_byte = offset(computer, 0, MIPS - 1, 0, 0, 1, 0, NULL);
    REQUIRE(changed_byte < length);
    for (UINT pass = 0; pass < 4; ++pass) {
        if (pass) {
            CHECK(ID3D12CommandAllocator_Reset(a));
            CHECK(ID3D12GraphicsCommandList_Reset(list, a, NULL));
        }
        if (!pass)
            barrier(list, image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (pass == 1) {
            memory[changed_byte] ^= 0x80; /* raw CPU write after watch reset */
            const UINT overwritten[] = {0, sibling};
            for (UINT k = 0; k < ARRAYSIZE(overwritten); ++k) {
                UINT sub = overwritten[k];
                D3D12_TEXTURE_COPY_LOCATION src = {.pResource = gpu_data,
                    .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = fp[sub]};
                D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = image,
                    .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = sub};
                barrier(list, image, sub, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
                barrier(list, image, sub, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
        }
        if (pass == 2) memory[changed_byte] ^= 0xc0;
        if (pass == 3) {
            /* DirectStorage can rewrite identical CPU bytes after a GPU write.
             * The notification must reach D3D before the completion event. */
            UINT64 begin = offset(computer, 0, 0, 0, 0, 0, 0, NULL);
            if (complete_storage_write(memory + begin)) return 1;
        }
        for (UINT i = 0; i < SUBS; ++i) {
            D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image,
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = i};
            D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = readback,
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = fp[i]};
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        }
        CHECK(ID3D12GraphicsCommandList_Close(list));
        ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
        ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
        CHECK(ID3D12CommandQueue_Signal(q, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, event));
        REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        CHECK(ID3D12Resource_Map(readback, 0, &all, (void **)&mapped));
        for (UINT i = 0; i < SUBS; ++i) {
            for (UINT y = 0; y < rows[i]; ++y) {
                for (UINT x = 0; x < rowbytes[i]; ++x) {
                    BOOL gpu = (i == 0 && (pass == 1 || pass == 2)) || (i == sibling && pass);
                    BYTE expected = gpu ? 0xc5 : pattern(i, x, y);
                    if (pass && i == changed && !x && !y) expected ^= pass == 1 ? 0x80 : 0x40;
                    BYTE actual = mapped[fp[i].Offset + y * fp[i].Footprint.RowPitch + x];
                    if (actual != expected) {
                        printf("FAIL pass=%u sub=%u row=%u byte=%u actual=%02x expected=%02x\n",
                               pass, i, y, x, actual, expected);
                        return 1;
                    }
                }
            }
        }
        ID3D12Resource_Unmap(readback, 0, &none);
    }
    ID3D12Resource_Release(image);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(gpu_data);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(a);
    ID3D12CommandQueue_Release(q);
    ((ULONG (WINAPI *)(void *))table[1])(computer);
    if (watched) VirtualFree(memory, 0, MEM_RELEASE);
    else {
        UnmapViewOfFile(memory);
        CloseHandle(mapping);
    }
    CloseHandle(event);
    return 0;
}

/* The checks expect a CPU write to reach the image by the next submission:
 * scan every placed texture on every submission (the default rotation of 8
 * defers it by design). Set before d3d12_xs reads it; a caller's value wins. */
static void default_env(const char *name, const char *value) {
    if (!GetEnvironmentVariableA(name, NULL, 0)) SetEnvironmentVariableA(name, value);
}

int main(void) {
    default_env("VISPOT_TEX_SCAN_PERIOD", "1");
    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    REQUIRE(create);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev = NULL;
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
    if (test_upload(dev, TRUE) || test_upload(dev, FALSE)) return 1;
    printf("PASS D3D12.X tiled BC3 upload, array mips, raw writes and GPU copy ordering\n");
    return 0;
}
