/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#define COBJMACROS
#include <windows.h>
#include <unknwn.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

enum {
    PAGE_BYTES = 65536,
    OFFSET = PAGE_BYTES - 13,
    OPT_ZLIB = 1,
    OPT_BCPACK_5 = 10,
    OPT_DEST_PAGES = 0x200000,
    OPT_MEMORY = 0x400000,
};

typedef struct {
    UINT64 options;
    const uint64_t *pages;
    UINT16 page_offset;
    UINT16 reserved[3];
    UINT32 destination_size;
    const void *source;
    UINT64 offset;
    UINT32 source_size, intermediate_size;
    UINT64 tag;
    const char *name;
} request;
_Static_assert(offsetof(request, destination_size) == 0x18, "Xbox request layout");
_Static_assert(sizeof(request) == 0x48, "Xbox request size");

typedef HRESULT (WINAPI *get_factory_fn)(REFIID, void **);
typedef HRESULT (WINAPI *create_queue_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *create_status_fn)(void *, UINT32, const char *, REFIID, void **);
typedef void (WINAPI *request_fn)(void *, const request *);
typedef void (WINAPI *status_fn)(void *, void *, UINT32);
typedef void (WINAPI *submit_fn)(void *);
typedef void (WINAPI *event_fn)(void *, HANDLE);
typedef HRESULT (WINAPI *result_fn)(void *, UINT32);
typedef void *(WINAPI *reserve_fn)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef BOOL (WINAPI *alloc_pages_fn)(uint64_t, uint64_t *, uint64_t *);
typedef BOOL (WINAPI *map_pages_fn)(void *, uint64_t, const uint64_t *);
typedef BOOL (WINAPI *free_pages_fn)(uint64_t, const uint64_t *);

static const GUID factory_iid = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
static const GUID queue_iid = {0x3c02cb0c, 0xc050, 0x4195, {0x99, 0xa1, 0xa1, 0xce, 0x94, 0xba, 0x33, 0xc5}};
static const GUID status_iid = {0xcd66d752, 0x2786, 0x44f7, {0x90, 0x70, 0xe2, 0xa6, 0xfd, 0xad, 0x3f, 0x1b}};

static const BYTE zlib_data[] = {
    0x78, 0x9c, 0x63, 0x64, 0x62, 0x66, 0x61, 0x65, 0x63, 0xe7, 0xe0, 0xe4,
    0xe2, 0xe6, 0xe1, 0xe5, 0xe3, 0x17, 0x10, 0x14, 0x12, 0x16, 0x11, 0x15,
    0x13, 0x97, 0x90, 0x94, 0x92, 0x96, 0x91, 0x95, 0x93, 0x57, 0x00, 0x00,
    0x17, 0x80, 0x02, 0x11,
};

static HRESULT read_request(IUnknown *queue, IUnknown *status, request req) {
    void **slots = *(void ***)queue;
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!event) return E_FAIL;
    uint64_t temporary_list[2];
    if (req.options & OPT_DEST_PAGES) {
        temporary_list[0] = req.pages[0];
        temporary_list[1] = req.pages[1];
        req.pages = temporary_list;
    }
    ((request_fn)slots[3])(queue, &req);
    SecureZeroMemory(temporary_list, sizeof temporary_list);
    ((status_fn)slots[4])(queue, status, 0);
    ((event_fn)slots[12])(queue, event);
    ((submit_fn)slots[6])(queue);
    DWORD wait = WaitForSingleObject(event, 10000);
    CloseHandle(event);
    return wait == WAIT_OBJECT_0 ? ((result_fn)(*(void ***)status)[4])(status, 0) : E_ABORT;
}

int main(void) {
    HMODULE ds = LoadLibraryA("XCRDAPI.dll");
    REQUIRE(ds);
    get_factory_fn get_factory = (get_factory_fn)(void *)GetProcAddress(ds, "DStorageGetFactory");
    REQUIRE(get_factory);
    IUnknown *factory = NULL, *queue = NULL, *status = NULL;
    REQUIRE(get_factory(&factory_iid, (void **)&factory) == S_OK);
    void **slots = *(void ***)factory;
    const struct {
        UINT64 source_type;
        UINT16 capacity;
        INT8 priority;
        const char *name;
        UINT64 options;
    } desc = {1, 8, 2, "destination pages", 1};
    REQUIRE(((create_queue_fn)slots[10])(factory, &desc, &queue_iid, (void **)&queue) == S_OK);
    REQUIRE(((create_status_fn)slots[5])(factory, 1, NULL, &status_iid, (void **)&status) == S_OK);

    HMODULE xmem = LoadLibraryA("xmem.dll");
    REQUIRE(xmem);
    reserve_fn reserve = (reserve_fn)(void *)GetProcAddress(xmem, "XMemVirtualAlloc");
    alloc_pages_fn allocate = (alloc_pages_fn)(void *)GetProcAddress(xmem, "XMemAllocatePhysicalPages");
    map_pages_fn map = (map_pages_fn)(void *)GetProcAddress(xmem, "XMemMapPhysicalPages");
    free_pages_fn free_pages = (free_pages_fn)(void *)GetProcAddress(xmem, "XMemFreePhysicalPages");
    REQUIRE(reserve && allocate && map && free_pages);
    BYTE *memory = reserve(NULL, 3 * PAGE_BYTES, MEM_RESERVE | MEM_PHYSICAL, 0x21, PAGE_READWRITE);
    uint64_t count = 3, frames[3];
    REQUIRE(memory && allocate(0x280, &count, frames) && count == 3 && map(memory, count, frames));
    BYTE *first = memory + 2 * PAGE_BYTES, *second = memory;
    const uint64_t pages[] = {frames[2], frames[0]};
    BYTE plain[32];
    for (UINT i = 0; i < sizeof plain; ++i) plain[i] = (BYTE)(i + 1);

    request req = {
        .options = OPT_DEST_PAGES | OPT_MEMORY,
        .pages = pages,
        .page_offset = OFFSET,
        .destination_size = sizeof plain,
        .source = plain,
        .source_size = sizeof plain,
    };
    REQUIRE(SetEnvironmentVariableA("VISPOT_BCPACK_ZERO_OK", "0"));
    /* Fallback path: no GDKX decoder (run.sh may export one when present). */
    SetEnvironmentVariableA("VISPOT_BCPACK_DLL", NULL);
    for (UINT test = 0; test < 5; ++test) {
        memset(memory, 0x42, 3 * PAGE_BYTES);
        if (test > 0) {
            req.options = OPT_DEST_PAGES | OPT_MEMORY | OPT_ZLIB;
            req.source = zlib_data;
            req.source_size = sizeof zlib_data;
        }
        if (test == 2) --req.source_size; /* Truncated RFC 1950 trailer. */
        if (test == 3) req.options = OPT_DEST_PAGES | OPT_MEMORY | OPT_BCPACK_5;
        const uint64_t invalid[] = {frames[2], UINT64_MAX & ~UINT64_C(15)};
        if (test == 4) req.pages = invalid;
        HRESULT hr = read_request(queue, status, req);
        const BYTE *expected = plain;
        BYTE fallback[sizeof plain];
        if (test >= 2) {
            const HRESULT failures[] = {HRESULT_FROM_WIN32(ERROR_INVALID_DATA), E_NOTIMPL, E_INVALIDARG};
            REQUIRE(hr == failures[test - 2]);
            memset(fallback, test == 3 ? 0 : 0x42, sizeof fallback);
            expected = fallback;
        } else {
            REQUIRE(hr == S_OK);
        }
        REQUIRE(!memcmp(first + OFFSET, expected, PAGE_BYTES - OFFSET));
        REQUIRE(!memcmp(second, expected + PAGE_BYTES - OFFSET, sizeof plain - (PAGE_BYTES - OFFSET)));
        REQUIRE(first[OFFSET - 1] == 0x42 && second[sizeof plain - (PAGE_BYTES - OFFSET)] == 0x42);
        REQUIRE(memory[PAGE_BYTES] == 0x42); /* The VA between the pages was untouched. */
    }
    REQUIRE(SetEnvironmentVariableA("VISPOT_BCPACK_ZERO_OK", "1"));
    req.pages = pages;
    req.options = OPT_DEST_PAGES | OPT_MEMORY | OPT_BCPACK_5;
    memset(memory, 0x42, 3 * PAGE_BYTES);
    REQUIRE(read_request(queue, status, req) == S_OK);
    const BYTE zero[sizeof plain] = {0};
    REQUIRE(!memcmp(first + OFFSET, zero, PAGE_BYTES - OFFSET));
    REQUIRE(!memcmp(second, zero, sizeof plain - (PAGE_BYTES - OFFSET)));
    REQUIRE(first[OFFSET - 1] == 0x42 && second[sizeof plain - (PAGE_BYTES - OFFSET)] == 0x42);

    BYTE contiguous[sizeof plain + 2];
    req.options = OPT_MEMORY | OPT_BCPACK_5;
    req.pages = (const uint64_t *)(contiguous + 1);
    req.page_offset = 0;
    for (UINT opt_in = 0; opt_in < 2; ++opt_in) {
        REQUIRE(SetEnvironmentVariableA("VISPOT_BCPACK_ZERO_OK", opt_in ? "1" : "0"));
        memset(contiguous, 0x42, sizeof contiguous);
        REQUIRE(read_request(queue, status, req) == (opt_in ? S_OK : E_NOTIMPL));
        REQUIRE(!memcmp(contiguous + 1, zero, sizeof zero));
        REQUIRE(contiguous[0] == 0x42 && contiguous[sizeof contiguous - 1] == 0x42);
    }
    REQUIRE(map(memory, count, NULL) && free_pages(count, frames));
    IUnknown_Release(status);
    IUnknown_Release(queue);
    IUnknown_Release(factory);
    puts("PASS XCRDAPI destination pages");
    return 0;
}
