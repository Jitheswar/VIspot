/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Xbox DirectStorage ABI implemented using Win32 and a private I/O pool. */
#define COBJMACROS
#include <d3d12.h>
#include <stddef.h>
#include "vs_tracer.h"
#include "vs_texture_write.h"
#include "inflate.h"
#include "../xmem/physmem.h"

#define DLL "XCRDAPI.dll"
#define READ_ERROR HRESULT_FROM_WIN32(ERROR_HANDLE_EOF)
#define FILE_CLOSED HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE)
#define QUEUE_CLOSED HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED)

static const GUID iid_unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID iid_factory = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
static const GUID iid_file = {0x43704f9f, 0x27c6, 0x4a9f, {0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4}};
static const GUID iid_status = {0xcd66d752, 0x2786, 0x44f7, {0x90, 0x70, 0xe2, 0xa6, 0xfd, 0xad, 0x3f, 0x1b}};
static const GUID iid_queue2 = {0x3c02cb0c, 0xc050, 0x4195, {0x99, 0xa1, 0xa1, 0xce, 0x94, 0xba, 0x33, 0xc5}};

enum {
    OPT_ZLIB = 1,
    OPT_BCPACK = 0x1e,
    OPT_SWIZZLE = 0x1fffe0,
    OPT_DEST_PAGES = 0x200000,
    OPT_MEMORY = 0x400000,
    OPT_SOURCE_PAGES = 0x800000,
    OPT_NO_AUTO_SUBMIT = 1,
    OPT_SUPPORTED = OPT_MEMORY | OPT_ZLIB | OPT_BCPACK | OPT_DEST_PAGES,
    PAGE_BYTES = 65536,
};

typedef struct {
    UINT64 options;
    union {
        void *destination;
        struct {
            const uint64_t *destination_pages; /* 4 KiB frame numbers of 64 KiB xmem pages */
            UINT16 destination_page_offset;
        };
    };
    UINT32 destination_size;
    void *source;
    UINT64 offset;
    UINT32 source_size, intermediate_size;
    UINT64 tag;
    const char *name;
} ds_request;

typedef struct {
    UINT64 source_type;
    UINT16 capacity;
    INT8 priority;
    const char *name;
} ds_queue_desc;

typedef struct {
    ds_queue_desc desc;
    UINT64 options;
} ds_queue_desc1;

typedef struct {
    ds_queue_desc desc;
    UINT16 empty, until_auto_submit;
} ds_queue_info;

typedef struct {
    ds_queue_desc1 desc;
    UINT16 empty, until_auto_submit;
} ds_queue_info1;

_Static_assert(sizeof(ds_request) == 0x48, "Xbox request ABI");
_Static_assert(offsetof(ds_request, destination_page_offset) == 0x10, "Xbox request page offset");
_Static_assert(offsetof(ds_request, destination_size) == 0x18, "Xbox request destination");
_Static_assert(offsetof(ds_request, source) == 0x20, "Xbox request source");
_Static_assert(offsetof(ds_request, offset) == 0x28, "Xbox request file offset");
_Static_assert(offsetof(ds_request, source_size) == 0x30, "Xbox request source size");
_Static_assert(offsetof(ds_request, tag) == 0x38, "Xbox request cancellation tag");
_Static_assert(offsetof(ds_request, name) == 0x40, "Xbox request name");
_Static_assert(offsetof(ds_queue_desc, priority) == 0xa, "Xbox queue priority");
_Static_assert(offsetof(ds_queue_desc1, options) == 0x18, "Xbox queue options");

typedef struct {
    vs_tracer com;
    SRWLOCK lock;
    CONDITION_VARIABLE changed;
    HANDLE handle;
    unsigned active;
    BOOL closing;
    WCHAR path[MAX_PATH];
} ds_file;

typedef struct {
    vs_tracer com;
    UINT32 count;
    volatile LONG values[];
} ds_status;

typedef enum { COMMAND_NONE = -1, COMMAND_READ, COMMAND_STATUS, COMMAND_FENCE, COMMAND_EVENT } command_type;

typedef struct {
    command_type type;
    HRESULT result;
    BOOL cancelled, file_reserved;
    ds_file *file;
    uint64_t inline_frame;
    uint64_t *frames;
    BOOL pages_on_stack; /* the page list lived on the enqueuing thread's stack */
    BOOL pages_final;     /* page list snapshotted at Submit (used as is at execution) */
    BOOL pages_refreshed; /* the Submit snapshot differed from the enqueue one */
    union {
        ds_request read;
        struct { ds_status *array; UINT32 index; } status;
        struct { ID3D12Fence *fence; UINT64 value; } signal;
        HANDLE event;
    };
    char name[64];
} ds_command;

typedef struct {
    UINT32 count;
    struct {
        HRESULT result;
        command_type type;
        union {
            struct {
                UINT64 options;
                void *destination;
                UINT32 destination_size;
                WCHAR filename[MAX_PATH];
                UINT64 offset;
                void *source;
                UINT32 source_size;
                UINT64 tag;
                char name[64];
            } read;
            struct { ds_status *array; UINT32 index; } status;
            struct { ID3D12Fence *fence; UINT64 value; } signal;
        };
    } first;
} ds_error_record;

typedef struct {
    vs_tracer com;
    ds_queue_desc desc;
    char name[64];
    SRWLOCK lock;
    CONDITION_VARIABLE changed;
    PTP_WORK work;
    HANDLE error_event;
    BOOL closed, drained, running, processing, auto_submit;
    size_t head, count, submitted;
    HRESULT interval_result;
    ds_error_record errors;
    ds_command *commands;
} ds_queue;

static vs_tracer factory;
static INIT_ONCE init_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE pool_once = INIT_ONCE_STATIC_INIT;
static PTP_POOL pool;
static SRWLOCK settings_lock = SRWLOCK_INIT;
static unsigned live_files_and_queues;
static UINT32 staging_size = 32u << 20;

static HRESULT last_error(void) {
    DWORD error = GetLastError();
    return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

static void *alloc(size_t size) {
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
}

static void dealloc(void *p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}

static BOOL same_iid(const GUID *lhs, const GUID *rhs) {
    return lhs && rhs && !memcmp(lhs, rhs, sizeof *lhs);
}

static HRESULT check_iid(const GUID *requested, const GUID *supported, const char *name) {
    if (same_iid(requested, supported) || same_iid(requested, &iid_unknown)) return S_OK;
    char guid[40];
    vs_fmt_guid(requested, guid, sizeof guid);
    VS_INFO(DLL "!%s rejects interface {%s}", name, guid);
    return E_NOINTERFACE;
}

static HRESULT STDMETHODCALLTYPE query_interface(vs_tracer *self, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    HRESULT hr = check_iid(iid, &self->iid, self->name);
    if (FAILED(hr)) return hr;
    vs_tr_addref(self);
    *out = self;
    return S_OK;
}

static void init_object(vs_tracer *object, const GUID *iid, const char *name, void *release) {
    memcpy(object->slots, vs_tr_default_vtbl, sizeof object->slots);
    object->vtbl = object->slots;
    object->slots[0] = (void *)query_interface;
    object->slots[2] = release;
    object->iid = *iid;
    object->dll = DLL;
    object->def_ret = VS_E_NOTIMPL;
    object->refs = 1;
    snprintf(object->name, sizeof object->name, "%s", name);
}

static void track_child(BOOL created) {
    AcquireSRWLockExclusive(&settings_lock);
    if (created) ++live_files_and_queues;
    else --live_files_and_queues;
    ReleaseSRWLockExclusive(&settings_lock);
}

static BOOL separator(WCHAR c) {
    return c == L'\\' || c == L'/';
}

static BOOL local_drive_path(const WCHAR *path) {
    WCHAR drive = path[0] | 0x20;
    return drive >= L'a' && drive <= L'z' && path[1] == L':' && separator(path[2]);
}

static BOOL remote_drive(const WCHAR *path) {
    WCHAR drive[] = {path[0], L':', L'\\', 0};
    return GetDriveTypeW(drive) == DRIVE_REMOTE;
}

/* The launcher resolves .vispot.local before starting the PE. If the launch
 * used that fallback, the executable's directory is the same resolved root. */
static HRESULT game_root(WCHAR root[MAX_PATH]) {
    DWORD length = GetEnvironmentVariableW(L"VISPOT_GAME_DIR", root, MAX_PATH);
    if (length >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    if (!length) {
        length = GetModuleFileNameW(NULL, root, MAX_PATH);
        if (!length || length >= MAX_PATH) return last_error();
        WCHAR *end = wcsrchr(root, L'\\');
        if (!end) return E_INVALIDARG;
        if (end == root + 2) ++end;
        *end = 0;
    } else if (root[0] == L'/' && root[1] != L'/') {
        /* Wine's extended Unix path form resolves an inherited POSIX path. */
        static const WCHAR prefix[] = L"\\\\?\\unix";
        size_t prefix_length = ARRAYSIZE(prefix) - 1;
        if (length + prefix_length >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
        memmove(root + prefix_length, root, (length + 1) * sizeof *root);
        memcpy(root, prefix, prefix_length * sizeof *root);
        for (WCHAR *p = root + prefix_length; *p; ++p) if (*p == L'/') *p = L'\\';
        return S_OK;
    }
    if (!local_drive_path(root) || remote_drive(root)) {
        return E_INVALIDARG;
    }
    return S_OK;
}

static HRESULT open_content_file(const WCHAR *path, HANDLE *out) {
    if (!path || !*path) return E_INVALIDARG;
    WCHAR root[MAX_PATH], resolved[MAX_PATH], canonical_root[MAX_PATH], canonical_file[MAX_PATH];
    HRESULT hr = game_root(root);
    if (FAILED(hr)) return hr;

    const WCHAR *relative = path;
    BOOL absolute = local_drive_path(path);
    if (absolute && (path[0] | 0x20) == L'g') {
        relative += 3;
        absolute = FALSE;
    }
    if (!*relative || separator(relative[0]) || wcschr(relative + (absolute ? 2 : 0), L':') ||
        (absolute && remote_drive(path)))
        return E_INVALIDARG;
    int n = absolute
        ? swprintf(resolved, MAX_PATH, L"%ls", path)
        : swprintf(resolved, MAX_PATH, L"%ls%ls%ls", root,
                   separator(root[wcslen(root) - 1]) ? L"" : L"\\", relative);
    if (n < 0 || n >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);

    HANDLE dir = CreateFileW(root, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (dir == INVALID_HANDLE_VALUE) return last_error();
    DWORD root_size = GetFinalPathNameByHandleW(dir, canonical_root, MAX_PATH, FILE_NAME_NORMALIZED);
    hr = root_size ? S_OK : last_error();
    CloseHandle(dir);
    if (FAILED(hr)) return hr;
    if (root_size >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    while (root_size && separator(canonical_root[root_size - 1])) --root_size;

    HANDLE file = CreateFileW(resolved, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_FLAG_OVERLAPPED, NULL);
    if (file == INVALID_HANDLE_VALUE) return last_error();

    if (GetFileType(file) != FILE_TYPE_DISK) {
        CloseHandle(file);
        return E_ACCESSDENIED;
    }
    DWORD file_size = GetFinalPathNameByHandleW(file, canonical_file, MAX_PATH, FILE_NAME_NORMALIZED);
    if (!file_size) hr = last_error();
    else if (file_size >= MAX_PATH) hr = HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    else if (file_size <= root_size || !separator(canonical_file[root_size]) ||
             CompareStringOrdinal(canonical_file, root_size, canonical_root, root_size, TRUE) != CSTR_EQUAL)
        hr = E_ACCESSDENIED;
    if (FAILED(hr)) {
        CloseHandle(file);
        return hr;
    }
    *out = file;
    return S_OK;
}

static void STDMETHODCALLTYPE file_close(ds_file *self) {
    AcquireSRWLockExclusive(&self->lock);
    self->closing = TRUE;
    while (self->active) SleepConditionVariableSRW(&self->changed, &self->lock, INFINITE, 0);
    if (self->handle != INVALID_HANDLE_VALUE) {
        CloseHandle(self->handle);
        self->handle = INVALID_HANDLE_VALUE;
    }
    ReleaseSRWLockExclusive(&self->lock);
}

static ULONG STDMETHODCALLTYPE file_release(ds_file *self) {
    LONG refs = InterlockedDecrement(&self->com.refs);
    if (!refs) {
        file_close(self);
        track_child(FALSE);
        dealloc(self);
    }
    return refs;
}

static HANDLE STDMETHODCALLTYPE file_get_handle(ds_file *self) {
    HANDLE result = INVALID_HANDLE_VALUE;
    AcquireSRWLockShared(&self->lock);
    if (!self->closing) {
        HANDLE copy;
        if (DuplicateHandle(GetCurrentProcess(), self->handle, GetCurrentProcess(), &copy,
                            0, FALSE, DUPLICATE_SAME_ACCESS)) result = copy;
    } else SetLastError(ERROR_INVALID_HANDLE);
    ReleaseSRWLockShared(&self->lock);
    return result;
}

static HRESULT STDMETHODCALLTYPE factory_open_file(vs_tracer *self, const WCHAR *path,
                                                    const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    HRESULT hr = check_iid(iid, &iid_file, "OpenFile");
    if (FAILED(hr)) return hr;
    HANDLE handle;
    hr = open_content_file(path, &handle);
    if (FAILED(hr)) {
        VS_INFO(DLL "!OpenFile(%ls) -> %#lx", path ? path : L"(null)", (unsigned long)hr);
        return hr;
    }
    ds_file *file = alloc(sizeof *file);
    if (!file) {
        CloseHandle(handle);
        return E_OUTOFMEMORY;
    }
    init_object(&file->com, &iid_file, "IDStorageFileX", (void *)file_release);
    file->com.slots[3] = (void *)file_close;
    file->com.slots[4] = (void *)file_get_handle;
    file->handle = handle;
    wcsncpy(file->path, path, ARRAYSIZE(file->path) - 1);
    track_child(TRUE);
    VS_INFO(DLL "!OpenFile(%ls) -> %p", file->path, (void *)file);
    *out = file;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE status_release(ds_status *self) {
    LONG refs = InterlockedDecrement(&self->com.refs);
    if (!refs) dealloc(self);
    return refs;
}

static HRESULT STDMETHODCALLTYPE status_get_result(ds_status *self, UINT32 index) {
    if (index >= self->count) return E_INVALIDARG;
    return InterlockedCompareExchange(&self->values[index], 0, 0);
}

static bool STDMETHODCALLTYPE status_is_complete(ds_status *self, UINT32 index) {
    return index < self->count && status_get_result(self, index) != E_PENDING;
}

static HRESULT STDMETHODCALLTYPE factory_create_status(vs_tracer *self, UINT32 count,
                                                        const char *name, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    HRESULT hr = check_iid(iid, &iid_status, "CreateStatusArray");
    if (FAILED(hr)) return hr;
    if (!count) return E_INVALIDARG;
    ds_status *status = alloc(sizeof *status + (size_t)count * sizeof *status->values);
    if (!status) return E_OUTOFMEMORY;
    init_object(&status->com, &iid_status, "IDStorageStatusArrayX", (void *)status_release);
    status->com.slots[3] = (void *)status_is_complete;
    status->com.slots[4] = (void *)status_get_result;
    status->count = count;
    for (UINT32 i = 0; i < count; ++i) status->values[i] = E_PENDING;
    VS_INFO(DLL "!CreateStatusArray(%u) -> %p", count, (void *)status);
    *out = status;
    return S_OK;
}

static BOOL reserve_file(ds_file *file) {
    AcquireSRWLockExclusive(&file->lock);
    BOOL reserved = !file->closing;
    if (reserved) ++file->active;
    ReleaseSRWLockExclusive(&file->lock);
    return reserved;
}

static void finish_file(ds_file *file) {
    AcquireSRWLockExclusive(&file->lock);
    if (!--file->active) WakeAllConditionVariable(&file->changed);
    ReleaseSRWLockExclusive(&file->lock);
}

/* A submitted command reserves the handle until the worker is finished. */
static HRESULT positional_read(ds_file *file, UINT64 offset, void *dest, UINT32 size) {
    if (offset > INT64_MAX || size > INT64_MAX - offset) return E_INVALIDARG;
    OVERLAPPED io = {0};
    io.Offset = (DWORD)offset;
    io.OffsetHigh = (DWORD)(offset >> 32);
    io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io.hEvent) return last_error();
    DWORD got = 0;
    BOOL success = ReadFile(file->handle, dest, size, &got, &io);
    if (!success && GetLastError() == ERROR_IO_PENDING)
        success = GetOverlappedResult(file->handle, &io, &got, TRUE);
    HRESULT hr = success ? (got == size ? S_OK : READ_ERROR) : last_error();
    CloseHandle(io.hEvent);
    return hr;
}

static size_t destination_page_count(const ds_request *request) {
    return ((uint64_t)request->destination_page_offset + request->destination_size + PAGE_BYTES - 1) / PAGE_BYTES;
}

static HRESULT capture_destination_pages(ds_command *cmd) {
    const ds_request *r = &cmd->read;
    if (!r->destination_pages || !r->destination_size) return E_INVALIDARG;
    size_t count = destination_page_count(r);
    uint64_t *frames = &cmd->inline_frame;
    if (count > 1) {
        cmd->frames = alloc(count * sizeof(*frames));
        if (!cmd->frames) return E_OUTOFMEMORY;
        frames = cmd->frames;
    }
    if (!ReadProcessMemory(GetCurrentProcess(), r->destination_pages, frames, count * sizeof(*frames), NULL))
        return E_INVALIDARG;
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    cmd->pages_on_stack = (ULONG_PTR)r->destination_pages >= low && (ULONG_PTR)r->destination_pages < high;
    return S_OK;
}

/* The destination is either the caller's linear buffer or scratch space
 * owned by the worker until the entire paged payload has decoded. */
static HRESULT read_payload(const ds_command *cmd, void *destination) {
    const ds_request *r = &cmd->read;
    if (!(r->options & OPT_ZLIB)) {
        if (cmd->file) return positional_read(cmd->file, r->offset, destination, r->source_size);
        memmove(destination, r->source, r->source_size);
        return S_OK;
    }

    const void *source = r->source;
    void *compressed = NULL;
    HRESULT hr = S_OK;
    if (cmd->file) {
        compressed = alloc(r->source_size);
        if (!compressed) return E_OUTOFMEMORY;
        hr = positional_read(cmd->file, r->offset, compressed, r->source_size);
        source = compressed;
    }
    if (SUCCEEDED(hr) &&
        !ds_inflate_zlib(source, r->source_size, destination, r->destination_size))
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    dealloc(compressed);
    return hr;
}

static BOOL trace_enabled(void) {
    static volatile LONG enabled = -1;
    if (enabled < 0) {
        char value[4];
        DWORD length = GetEnvironmentVariableA("VISPOT_XCRD_TRACE", value, sizeof value);
        InterlockedExchange(&enabled, length == 1 && value[0] == '1');
    }
    return enabled;
}

static void trace_read(const ds_command *cmd, HRESULT hr) {
    const ds_request *r = &cmd->read;
    vs_log(DLL "!trace options=%#llx path=%ls offset=%#llx source=%u intermediate=%u destination=%u "
           "target=%p page-offset=%u hr=%#lx name=%s",
           (unsigned long long)r->options, cmd->file ? cmd->file->path : L"(memory)",
           (unsigned long long)r->offset, r->source_size, r->intermediate_size, r->destination_size,
           r->destination, r->options & OPT_DEST_PAGES ? (unsigned)r->destination_page_offset : 0,
           (unsigned long)hr, cmd->name[0] ? cmd->name : "-");
}

typedef struct {
    const BYTE *payload; /* NULL writes the BCPack fallback */
    size_t count, size, first_offset;
    vs_texture_io_fn notify;
} page_write;

static vs_texture_io page_range(const page_write *write, void *page, size_t index, size_t *source_offset) {
    size_t start = index ? 0 : write->first_offset;
    *source_offset = index ? index * PAGE_BYTES - write->first_offset : 0;
    size_t size = write->size - *source_offset;
    if (size > PAGE_BYTES - start) size = PAGE_BYTES - start;
    return (vs_texture_io){.address = (BYTE *)page + start, .size = size};
}

static void write_bytes(const vs_texture_io *range, const BYTE *payload, size_t offset) {
    if (payload) memcpy((void *)range->address, payload + offset, (size_t)range->size);
    else memset((void *)range->address, 0, (size_t)range->size);
}

static HRESULT WINAPI scatter_pages(void *context, void *const *pages,
                                    const vispot_xmem_alias *aliases, size_t alias_count) {
    const page_write *write = context;
    vs_texture_io local[16], *notices = local;
    if (write->notify) {
        if (alias_count > ARRAYSIZE(local)) {
            if (alias_count > SIZE_MAX / sizeof(*notices)) return E_OUTOFMEMORY;
            notices = alloc(alias_count * sizeof(*notices));
            if (!notices) return E_OUTOFMEMORY;
        }
        for (size_t i = 0; i < alias_count; ++i) {
            size_t offset;
            notices[i] = page_range(write, aliases[i].address, aliases[i].page_index, &offset);
            write->notify(&notices[i], VS_TEXTURE_IO_BEGIN);
        }
    }
    for (size_t i = 0; i < write->count; ++i) {
        size_t offset;
        vs_texture_io range = page_range(write, pages[i], i, &offset);
        write_bytes(&range, write->payload, offset);
    }
    if (write->notify)
        for (size_t i = 0; i < alias_count; ++i)
            write->notify(&notices[i], VS_TEXTURE_IO_COMPLETE);
    if (notices != local) dealloc(notices);
    return S_OK;
}

/* ---- BCPack through the owner's GDKX decoder --------------------------------
 * BCPack (Xbox BC-block texture compression, modes 1..7 = BC1..BC7) has no
 * public specification. When VISPOT_BCPACK_DLL names the GDKX PC-tools
 * BCPack.dll (the owner's licensed kit; never copied into git, see
 * scripts/run.sh), its documented export
 *   HRESULT __cdecl BCPackDecompress(size_t bcIndex, void *out, size_t outSize,
 *                                    const void *packed, size_t packedSize)
 * decodes requests. Pipeline order per the GDKX DirectStorage docs: DEFLATE
 * first (to IntermediateSize), then BCPack. Without the DLL, behaviour is
 * unchanged (zero fill + E_NOTIMPL, or VISPOT_BCPACK_ZERO_OK). */
typedef HRESULT(__cdecl *bcpack_decompress_fn)(size_t, void *, size_t, const void *, size_t);
static bcpack_decompress_fn bcpack_decoder(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static bcpack_decompress_fn fn;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        WCHAR path[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"VISPOT_BCPACK_DLL", path, MAX_PATH);
        if (n && n < MAX_PATH) {
            HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
            fn = m ? (bcpack_decompress_fn)(void *)GetProcAddress(m, "BCPackDecompress") : NULL;
            vs_log(DLL ": BCPack decoder %ls -> %s", path, fn ? "loaded" : "NOT loaded");
        }
        InitOnceComplete(&once, 0, NULL);
    }
    return fn;
}

/* Decodes a BCPack request (optionally zlib-wrapped) into `destination`
 * (destination_size bytes). */
static HRESULT bcpack_payload(const ds_command *cmd, unsigned mode, void *destination) {
    const ds_request *r = &cmd->read;
    bcpack_decompress_fn decode = bcpack_decoder();
    if (!decode) return E_NOTIMPL;
    const void *source = r->source;
    void *raw = NULL, *inflated = NULL;
    HRESULT hr = S_OK;
    if (cmd->file) {
        raw = alloc(r->source_size);
        if (!raw) return E_OUTOFMEMORY;
        hr = positional_read(cmd->file, r->offset, raw, r->source_size);
        source = raw;
    }
    size_t packed_size = r->source_size;
    if (SUCCEEDED(hr) && (r->options & OPT_ZLIB)) {
        packed_size = r->intermediate_size;
        if (!packed_size || !(inflated = alloc(packed_size))) hr = packed_size ? E_OUTOFMEMORY : E_INVALIDARG;
        else if (!ds_inflate_zlib(source, r->source_size, inflated, packed_size)) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        else source = inflated;
    }
    if (SUCCEEDED(hr)) hr = decode(mode, destination, r->destination_size, source, packed_size);
    dealloc(inflated);
    dealloc(raw);
    static volatile LONG decoded, failed;
    if (SUCCEEDED(hr)) VS_LOG_ONCE_PER_POW2(decoded, DLL ": BCPack BC%u decoded #%ld (%zu -> %u bytes)", mode, decoded,
                                            packed_size, r->destination_size);
    else VS_LOG_ONCE_PER_POW2(failed, DLL ": BCPack BC%u decode failed %#lx #%ld", mode, (unsigned long)hr, failed);
    return hr;
}

static HRESULT execute_paged_read(const ds_command *cmd, unsigned bcpack, vs_texture_io_fn notify) {
    HMODULE xmem = GetModuleHandleA("xmem.dll");
    vispot_xmem_access_pages_fn access_pages = xmem
        ? (vispot_xmem_access_pages_fn)(void *)GetProcAddress(xmem, "VispotXMemAccessPages") : NULL;
    if (!access_pages) {
        static volatile LONG calls;
        VS_LOG_ONCE_PER_POW2(calls, "UNIMPL " DLL "!EnqueueRequest: physical xmem backend unavailable");
        return E_NOTIMPL;
    }

    const ds_request *r = &cmd->read;
    BYTE *payload = NULL;
    HRESULT hr = S_OK;
    BOOL zero_fill = bcpack && !bcpack_decoder();
    if (!zero_fill) {
        payload = alloc(r->destination_size);
        if (!payload) return E_OUTOFMEMORY;
        hr = bcpack ? bcpack_payload(cmd, bcpack, payload) : read_payload(cmd, payload);
    }
    if (SUCCEEDED(hr)) {
        page_write write = {
            .payload = payload, .count = destination_page_count(r), .size = r->destination_size,
            .first_offset = r->destination_page_offset, .notify = notify,
        };
        const uint64_t *frames = cmd->frames ? cmd->frames : &cmd->inline_frame;
        /* The title fills its page-list slot after EnqueueRequest, so the list
         * captured at enqueue can still name the previous request's pages
         * (garbage object pointers early in world loading). Re-read the list
         * now; use it when it differs and every page in it is accepted, else
         * keep the snapshot. A list that lived on the enqueuing thread's
         * stack may be gone, so it always keeps the snapshot.
         * Source: analysis/d3d12-loader-reference.md (re-read page lists at execution). */
        uint64_t local[8], *fresh = NULL;
        BOOL refreshed = FALSE;
        if (cmd->pages_final) {
            /* Diagnostics only: the slot changed again after Submit (reused
             * for a later request); the Submit snapshot stays in use. */
            uint64_t check[8];
            if (write.count <= ARRAYSIZE(check) &&
                ReadProcessMemory(GetCurrentProcess(), r->destination_pages, check, write.count * sizeof(*check), NULL) &&
                memcmp(check, frames, write.count * sizeof(*check)) != 0) {
                static volatile LONG reused;
                VS_LOG_ONCE_PER_POW2(reused, DLL ": paged request list changed after Submit #%ld (Submit snapshot used)",
                                     reused);
            }
        } else if (!cmd->pages_on_stack && r->destination_pages) {
            fresh = write.count <= ARRAYSIZE(local) ? local : alloc(write.count * sizeof(*fresh));
            if (fresh && ReadProcessMemory(GetCurrentProcess(), r->destination_pages, fresh,
                                           write.count * sizeof(*fresh), NULL) &&
                memcmp(fresh, frames, write.count * sizeof(*fresh)) != 0) {
                hr = access_pages(fresh, write.count, scatter_pages, &write);
                refreshed = SUCCEEDED(hr);
                static volatile LONG changed;
                VS_LOG_ONCE_PER_POW2(changed, DLL ": paged request list changed after enqueue #%ld (%s)", changed,
                                     refreshed ? "re-read list used" : "re-read list rejected, snapshot used");
            }
        }
        if (!refreshed) hr = access_pages(frames, write.count, scatter_pages, &write);
        if (fresh && fresh != local) dealloc(fresh);
    }
    dealloc(payload);
    return hr;
}

static HRESULT bcpack_zero_result(void) {
    char setting[2];
    if (GetEnvironmentVariableA("VISPOT_BCPACK_ZERO_OK", setting, sizeof setting) != 1 || setting[0] != '1')
        return E_NOTIMPL;

    static volatile LONG warnings;
    VS_LOG_ONCE_PER_POW2(warnings,
        "WARNING " DLL ": reporting success for a zero-filled BCPack request (VISPOT_BCPACK_ZERO_OK=1); asset data is missing");
    return S_OK;
}

static HRESULT execute_read(const ds_command *cmd) {
    const ds_request *r = &cmd->read;
    BOOL zlib = !!(r->options & OPT_ZLIB);
    unsigned bcpack = (r->options & OPT_BCPACK) >> 1;
    static volatile LONG compression_calls[2][16], unsupported_calls, bcpack_calls, reads, rpf_reads;
    if (zlib || bcpack) {
        VS_LOG_ONCE_PER_POW2(compression_calls[zlib][bcpack],
            DLL "!EnqueueRequest zlib=%d BCPack=%u source=%u destination=%u",
            zlib, bcpack, r->source_size, r->destination_size);
    }

    if (r->options & ~(UINT64)OPT_SUPPORTED) {
        VS_LOG_ONCE_PER_POW2(unsupported_calls,
            "UNIMPL " DLL "!EnqueueRequest options=%#llx zlib=%d BCPack=%u swizzle=%u pages=%d/%d",
            (unsigned long long)r->options, zlib, bcpack,
            (unsigned)((r->options & OPT_SWIZZLE) >> 5), !!(r->options & OPT_SOURCE_PAGES),
            !!(r->options & OPT_DEST_PAGES));
        return E_NOTIMPL;
    }
    if (!r->destination || !r->source || !r->source_size || !r->destination_size ||
        (!zlib && !bcpack && r->source_size != r->destination_size))
        return E_INVALIDARG;

    if (bcpack && !bcpack_decoder()) {
        VS_LOG_ONCE_PER_POW2(bcpack_calls,
            "UNIMPL " DLL "!EnqueueRequest BCPack=%u zlib=%d %ls+%#llx source=%u destination=%u",
            bcpack, zlib, cmd->file ? cmd->file->path : L"(memory)",
            (unsigned long long)r->offset, r->source_size, r->destination_size);
    }

    vs_texture_io_fn texture_io = vs_texture_io_callback();
    if (r->options & OPT_DEST_PAGES) {
        HRESULT hr = execute_paged_read(cmd, bcpack, texture_io);
        return SUCCEEDED(hr) && bcpack && !bcpack_decoder() ? bcpack_zero_result() : hr;
    }

    vs_texture_io copy = {.address = r->destination, .size = r->destination_size};
    if (bcpack && bcpack_decoder()) {
        if (texture_io) texture_io(&copy, VS_TEXTURE_IO_BEGIN);
        HRESULT hr = bcpack_payload(cmd, bcpack, r->destination);
        if (texture_io) texture_io(&copy, SUCCEEDED(hr) ? VS_TEXTURE_IO_COMPLETE : VS_TEXTURE_IO_FAILED);
        return hr;
    }
    if (bcpack) {
        /* Publish the zero fill in both strict and diagnostic modes. */
        if (texture_io) texture_io(&copy, VS_TEXTURE_IO_BEGIN);
        write_bytes(&copy, NULL, 0);
        if (texture_io) texture_io(&copy, VS_TEXTURE_IO_COMPLETE);
        return bcpack_zero_result();
    }
    if (texture_io) texture_io(&copy, VS_TEXTURE_IO_BEGIN);
    HRESULT hr = read_payload(cmd, r->destination);
    if (texture_io) texture_io(&copy, SUCCEEDED(hr) ? VS_TEXTURE_IO_COMPLETE : VS_TEXTURE_IO_FAILED);

    if (SUCCEEDED(hr) && cmd->file && vs_verbose()) {
        VS_LOG_ONCE_PER_POW2(reads, DLL "!Read(%ls, offset=%#llx, source=%u, destination=%u) -> S_OK",
            cmd->file->path, (unsigned long long)r->offset, r->source_size, r->destination_size);
        if (r->destination_size >= 4 && !memcmp(r->destination, "9FPR", 4)) {
            VS_LOG_ONCE_PER_POW2(rpf_reads, DLL "!Read(%ls, offset=%#llx) -> 9FPR",
                cmd->file->path, (unsigned long long)r->offset);
        }
    }
    return hr;
}

static void cleanup_command(const ds_command *cmd) {
    if (cmd->file_reserved) finish_file(cmd->file);
    if (cmd->file) file_release(cmd->file);
    switch (cmd->type) {
    case COMMAND_READ: dealloc(cmd->frames); break;
    case COMMAND_STATUS: status_release(cmd->status.array); break;
    case COMMAND_FENCE: ID3D12Fence_Release(cmd->signal.fence); break;
    case COMMAND_EVENT: CloseHandle(cmd->event); break;
    default: break;
    }
}

/* Caller holds the queue lock. Capture the first failure until retrieved. */
static void queue_error(ds_queue *self, const ds_command *cmd, HRESULT hr) {
    static volatile LONG calls;
    VS_LOG_ONCE_PER_POW2(calls, DLL "!queue command %u failed: %#lx",
                       (unsigned)cmd->type, (unsigned long)hr);
    if (SUCCEEDED(self->interval_result)) self->interval_result = hr;
    if (self->errors.count++ == 0) {
        self->errors.first.result = hr;
        self->errors.first.type = cmd->type == COMMAND_EVENT ? COMMAND_NONE : cmd->type;
        if (cmd->type == COMMAND_READ) {
            const ds_request *r = &cmd->read;
            self->errors.first.read.options = r->options;
            self->errors.first.read.destination = r->destination;
            self->errors.first.read.destination_size = r->destination_size;
            self->errors.first.read.source_size = r->source_size;
            self->errors.first.read.tag = r->tag;
            memcpy(self->errors.first.read.name, cmd->name, sizeof cmd->name);
            if (cmd->file) {
                wcscpy(self->errors.first.read.filename, cmd->file->path);
                self->errors.first.read.offset = r->offset;
            } else if (r->options & OPT_MEMORY) self->errors.first.read.source = r->source;
        } else if (cmd->type == COMMAND_STATUS) {
            self->errors.first.status.array = cmd->status.array;
            self->errors.first.status.index = cmd->status.index;
        } else if (cmd->type == COMMAND_FENCE) {
            self->errors.first.signal.fence = cmd->signal.fence;
            self->errors.first.signal.value = cmd->signal.value;
        }
    }
    SetEvent(self->error_event);
}

/* One callback per active queue preserves FIFO ordering. Independent queues
 * use the same CPU-sized pool and can progress concurrently. */
static void CALLBACK queue_worker(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work) {
    ds_queue *self = context;
    AcquireSRWLockExclusive(&self->lock);
    while (self->submitted) {
        ds_command cmd = self->commands[self->head];
        self->processing = TRUE;
        HRESULT hr = cmd.result;
        HRESULT interval = self->interval_result;
        BOOL closed = self->closed;
        ReleaseSRWLockExclusive(&self->lock);

        if (closed) {
            if (cmd.type == COMMAND_STATUS)
                InterlockedExchange(&cmd.status.array->values[cmd.status.index], QUEUE_CLOSED);
        } else if (cmd.type == COMMAND_READ && cmd.cancelled) {
            hr = S_OK;
        } else if (SUCCEEDED(hr)) {
            switch (cmd.type) {
            case COMMAND_READ:
                hr = execute_read(&cmd);
                break;
            case COMMAND_STATUS:
                InterlockedExchange(&cmd.status.array->values[cmd.status.index], interval);
                break;
            case COMMAND_FENCE:
                /* The graphics backend owns the fence. Only its standard
                 * ID3D12Fence ABI crosses this DLL boundary. */
                hr = ID3D12Fence_Signal(cmd.signal.fence, cmd.signal.value);
                break;
            case COMMAND_EVENT:
                if (!SetEvent(cmd.event)) hr = last_error();
                break;
            default: break;
            }
        }
        if (!closed && !cmd.cancelled && cmd.type == COMMAND_READ && trace_enabled())
            trace_read(&cmd, hr);

        AcquireSRWLockExclusive(&self->lock);
        if (cmd.type == COMMAND_STATUS || cmd.type == COMMAND_FENCE) self->interval_result = S_OK;
        if (!closed && FAILED(hr)) queue_error(self, &cmd, hr);
        ReleaseSRWLockExclusive(&self->lock);
        cleanup_command(&cmd);
        AcquireSRWLockExclusive(&self->lock);

        self->head = (self->head + 1) % self->desc.capacity;
        --self->count;
        --self->submitted;
        self->processing = FALSE;
        WakeAllConditionVariable(&self->changed);
    }
    self->running = FALSE;
    ReleaseSRWLockExclusive(&self->lock);
}

static BOOL CALLBACK init_pool(PINIT_ONCE once, void *unused, void **context) {
    DWORD workers = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!workers) return FALSE;
    pool = CreateThreadpool(NULL);
    if (!pool) return FALSE;
    SetThreadpoolThreadMaximum(pool, workers);
    VS_INFO(DLL "!I/O pool capacity %lu", workers);
    return TRUE;
}

static size_t auto_submit_threshold(const ds_queue *self) {
    return self->desc.capacity / 2;
}

static void dispatch_locked(ds_queue *self) {
    self->submitted = self->count;
    if (self->submitted && !self->running) {
        self->running = TRUE;
        SubmitThreadpoolWork(self->work);
    }
}

/* Re-snapshots a paged request's destination page list when the title
 * submits it: the title fills its page-list slot after EnqueueRequest and
 * before Submit, and reuses the slot for later requests after Submit, so the
 * list read at Submit is the one the console's DMA engine sees (it reads it
 * promptly). Reading it again when our worker gets to the request (which can
 * lag far behind) could pick up a later request's pages and write file data
 * over unrelated title memory. Lists on the enqueuing thread's stack keep
 * the enqueue snapshot. Caller holds the queue lock. */
static void snapshot_pages_at_submit(ds_command *cmd) {
    const ds_request *r = &cmd->read;
    if (cmd->type != COMMAND_READ || !(r->options & OPT_DEST_PAGES) || cmd->pages_on_stack || !r->destination_pages ||
        FAILED(cmd->result))
        return;
    size_t count = destination_page_count(r);
    uint64_t *frames = cmd->frames ? cmd->frames : &cmd->inline_frame;
    uint64_t local[8], *fresh = count <= ARRAYSIZE(local) ? local : alloc(count * sizeof(*fresh));
    if (!fresh) return;
    if (ReadProcessMemory(GetCurrentProcess(), r->destination_pages, fresh, count * sizeof(*fresh), NULL) &&
        memcmp(fresh, frames, count * sizeof(*fresh)) != 0) {
        memcpy(frames, fresh, count * sizeof(*fresh));
        cmd->pages_refreshed = TRUE;
    }
    if (fresh != local) dealloc(fresh);
    cmd->pages_final = TRUE;
}

static void submit_locked(ds_queue *self) {
    for (size_t i = self->submitted; i < self->count; ++i) {
        ds_command *cmd = &self->commands[(self->head + i) % self->desc.capacity];
        snapshot_pages_at_submit(cmd);
        if (!cmd->file || cmd->cancelled) continue;
        cmd->file_reserved = reserve_file(cmd->file);
        if (!cmd->file_reserved) cmd->result = FILE_CLOSED;
    }
    dispatch_locked(self);
}

static HRESULT enqueue(ds_queue *self, const ds_command *cmd) {
    AcquireSRWLockExclusive(&self->lock);
    while (!self->closed && self->count == (size_t)self->desc.capacity - 1)
        SleepConditionVariableSRW(&self->changed, &self->lock, INFINITE, 0);

    if (self->closed) {
        ReleaseSRWLockExclusive(&self->lock);
        return QUEUE_CLOSED;
    }
    if (cmd->type == COMMAND_STATUS)
        InterlockedExchange(&cmd->status.array->values[cmd->status.index], E_PENDING);
    size_t tail = (self->head + self->count) % self->desc.capacity;
    self->commands[tail] = *cmd;
    ++self->count;
    if (self->auto_submit && self->count - self->submitted >= auto_submit_threshold(self))
        submit_locked(self);
    ReleaseSRWLockExclusive(&self->lock);
    return S_OK;
}

static void enqueue_or_dispose(ds_queue *self, const ds_command *cmd) {
    HRESULT hr = enqueue(self, cmd);
    if (SUCCEEDED(hr)) return;

    AcquireSRWLockExclusive(&self->lock);
    queue_error(self, cmd, hr);
    ReleaseSRWLockExclusive(&self->lock);
    cleanup_command(cmd);
}

static void STDMETHODCALLTYPE queue_enqueue_read(ds_queue *self, const ds_request *request) {
    ds_command cmd = {.type = COMMAND_READ};
    if (!request) {
        cmd.result = E_POINTER;
    } else {
        cmd.read = *request;
        if (request->name) snprintf(cmd.name, sizeof cmd.name, "%s", request->name);
        BOOL memory = !!(request->options & OPT_MEMORY);
        if ((UINT64)memory != self->desc.source_type) {
            cmd.result = E_INVALIDARG;
        } else if (!memory) {
            ds_file *file = request->source;
            if (file && file->com.vtbl[2] == (void *)file_release) {
                vs_tr_addref(&file->com);
                cmd.file = file;
            } else cmd.result = E_INVALIDARG;
        }
        if (SUCCEEDED(cmd.result) && (request->options & OPT_DEST_PAGES) &&
            !(request->options & ~(UINT64)OPT_SUPPORTED))
            cmd.result = capture_destination_pages(&cmd);
    }
    enqueue_or_dispose(self, &cmd);
}

static void STDMETHODCALLTYPE queue_enqueue_status(ds_queue *self, ds_status *status, UINT32 index) {
    ds_command cmd = {.type = COMMAND_STATUS, .status = {status, index}};
    if (!status || status->com.vtbl[2] != (void *)status_release || index >= status->count) {
        AcquireSRWLockExclusive(&self->lock);
        queue_error(self, &cmd, E_INVALIDARG);
        ReleaseSRWLockExclusive(&self->lock);
        return;
    }
    vs_tr_addref(&status->com);
    enqueue_or_dispose(self, &cmd);
}

static void STDMETHODCALLTYPE queue_enqueue_signal(ds_queue *self, ID3D12Fence *fence, UINT64 value) {
    ds_command cmd = {.type = COMMAND_FENCE, .signal = {fence, value}};
    if (!fence) {
        AcquireSRWLockExclusive(&self->lock);
        queue_error(self, &cmd, E_INVALIDARG);
        ReleaseSRWLockExclusive(&self->lock);
        return;
    }
    ID3D12Fence_AddRef(fence);
    static volatile LONG calls;
    if (vs_verbose()) {
        MEMORY_BASIC_INFORMATION module;
        WCHAR path[MAX_PATH] = L"";
        if (VirtualQuery((const void *)fence->lpVtbl->Signal, &module, sizeof module))
            GetModuleFileNameW((HMODULE)module.AllocationBase, path, ARRAYSIZE(path));
        VS_LOG_ONCE_PER_POW2(calls, DLL "!EnqueueSignal fence=%p owner=%ls value=%llu",
            (void *)fence, path, (unsigned long long)value);
    }
    enqueue_or_dispose(self, &cmd);
}

static void STDMETHODCALLTYPE queue_enqueue_event(ds_queue *self, HANDLE event) {
    ds_command cmd = {.type = COMMAND_EVENT};
    if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &cmd.event,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
        HRESULT hr = last_error();
        AcquireSRWLockExclusive(&self->lock);
        queue_error(self, &cmd, hr);
        ReleaseSRWLockExclusive(&self->lock);
        return;
    }
    enqueue_or_dispose(self, &cmd);
}

static void STDMETHODCALLTYPE queue_submit(ds_queue *self) {
    AcquireSRWLockExclusive(&self->lock);
    if (!self->closed) submit_locked(self);
    ReleaseSRWLockExclusive(&self->lock);
}

static void STDMETHODCALLTYPE queue_cancel(ds_queue *self, UINT64 mask, UINT64 value) {
    AcquireSRWLockExclusive(&self->lock);
    /* The first command may already be running. Cancellation is best-effort. */
    for (size_t i = self->processing ? 1 : 0; i < self->count; ++i) {
        ds_command *cmd = &self->commands[(self->head + i) % self->desc.capacity];
        if (cmd->type == COMMAND_READ && (cmd->read.tag & mask) == value) cmd->cancelled = TRUE;
    }
    ReleaseSRWLockExclusive(&self->lock);
}

static void STDMETHODCALLTYPE queue_close(ds_queue *self) {
    AcquireSRWLockExclusive(&self->lock);
    if (self->closed) {
        while (!self->drained) SleepConditionVariableSRW(&self->changed, &self->lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&self->lock);
        return;
    }
    self->closed = TRUE;
    dispatch_locked(self);
    WakeAllConditionVariable(&self->changed);
    ReleaseSRWLockExclusive(&self->lock);

    WaitForThreadpoolWorkCallbacks(self->work, FALSE);
    CloseThreadpoolWork(self->work);

    AcquireSRWLockExclusive(&self->lock);
    dealloc(self->commands);
    self->commands = NULL;
    self->drained = TRUE;
    WakeAllConditionVariable(&self->changed);
    ReleaseSRWLockExclusive(&self->lock);
}

static ULONG STDMETHODCALLTYPE queue_release(ds_queue *self) {
    LONG refs = InterlockedDecrement(&self->com.refs);
    if (!refs) {
        queue_close(self);
        CloseHandle(self->error_event);
        track_child(FALSE);
        dealloc(self);
    }
    return refs;
}

static HANDLE STDMETHODCALLTYPE queue_error_event(ds_queue *self) {
    HANDLE copy;
    if (!DuplicateHandle(GetCurrentProcess(), self->error_event, GetCurrentProcess(), &copy,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) return NULL;
    return copy;
}

static void STDMETHODCALLTYPE queue_retrieve_error(ds_queue *self, ds_error_record *out) {
    if (!out) return;
    AcquireSRWLockExclusive(&self->lock);
    *out = self->errors;
    if (!out->count) out->first.type = COMMAND_NONE;
    memset(&self->errors, 0, sizeof self->errors);
    ResetEvent(self->error_event);
    ReleaseSRWLockExclusive(&self->lock);
}

static void STDMETHODCALLTYPE queue_query(ds_queue *self, ds_queue_info *info) {
    if (!info) return;
    AcquireSRWLockShared(&self->lock);
    *info = (ds_queue_info){
        .desc = self->desc,
        .empty = self->desc.capacity - 1 - self->count,
        .until_auto_submit = self->auto_submit
            ? auto_submit_threshold(self) - (self->count - self->submitted) : 0,
    };
    ReleaseSRWLockShared(&self->lock);
}

static void STDMETHODCALLTYPE queue_query1(ds_queue *self, ds_queue_info1 *info) {
    if (!info) return;
    ds_queue_info state;
    queue_query(self, &state);
    *info = (ds_queue_info1){
        .desc = {.desc = state.desc, .options = self->auto_submit ? 0 : OPT_NO_AUTO_SUBMIT},
        .empty = state.empty,
        .until_auto_submit = state.until_auto_submit,
    };
}

static HRESULT create_queue(const ds_queue_desc *desc, UINT64 options, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    HRESULT hr = check_iid(iid, &iid_queue2, "CreateQueue");
    if (FAILED(hr)) return hr;
    if (!desc || desc->source_type > 1 || desc->capacity < 2 ||
        desc->priority < -1 || desc->priority > 2 || (desc->source_type && desc->priority != 2) ||
        (options & ~(UINT64)OPT_NO_AUTO_SUBMIT))
        return E_INVALIDARG;
    if (!InitOnceExecuteOnce(&pool_once, init_pool, NULL, NULL)) return last_error();

    ds_queue *queue = alloc(sizeof *queue);
    if (!queue) return E_OUTOFMEMORY;
    queue->commands = alloc((size_t)desc->capacity * sizeof *queue->commands);
    if (!queue->commands) {
        dealloc(queue);
        return E_OUTOFMEMORY;
    }
    queue->error_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!queue->error_event) {
        hr = last_error();
        dealloc(queue->commands);
        dealloc(queue);
        return hr;
    }
    TP_CALLBACK_ENVIRON env;
    InitializeThreadpoolEnvironment(&env);
    SetThreadpoolCallbackPool(&env, pool);
    queue->work = CreateThreadpoolWork(queue_worker, queue, &env);
    if (!queue->work) {
        hr = last_error();
        CloseHandle(queue->error_event);
        dealloc(queue->commands);
        dealloc(queue);
        return hr;
    }

    init_object(&queue->com, &iid_queue2, "IDStorageQueueX2", (void *)queue_release);
    queue->com.slots[3] = (void *)queue_enqueue_read;
    queue->com.slots[4] = (void *)queue_enqueue_status;
    queue->com.slots[5] = (void *)queue_enqueue_signal;
    queue->com.slots[6] = (void *)queue_submit;
    queue->com.slots[7] = (void *)queue_cancel;
    queue->com.slots[8] = (void *)queue_close;
    queue->com.slots[9] = (void *)queue_error_event;
    queue->com.slots[10] = (void *)queue_retrieve_error;
    queue->com.slots[11] = (void *)queue_query;
    queue->com.slots[12] = (void *)queue_enqueue_event;
    queue->com.slots[13] = (void *)queue_query1;
    queue->desc = *desc;
    if (desc->name) {
        snprintf(queue->name, sizeof queue->name, "%s", desc->name);
        queue->desc.name = queue->name;
    }
    queue->auto_submit = !(options & OPT_NO_AUTO_SUBMIT);
    AcquireSRWLockExclusive(&settings_lock);
    BOOL staging_enabled = staging_size || desc->source_type;
    if (staging_enabled) ++live_files_and_queues;
    ReleaseSRWLockExclusive(&settings_lock);
    if (!staging_enabled) {
        CloseThreadpoolWork(queue->work);
        CloseHandle(queue->error_event);
        dealloc(queue->commands);
        dealloc(queue);
        return E_INVALIDARG;
    }
    VS_INFO(DLL "!CreateQueue source=%llu capacity=%u priority=%d auto-submit=%d -> %p",
        (unsigned long long)desc->source_type, (unsigned)desc->capacity, desc->priority,
        queue->auto_submit, (void *)queue);
    *out = queue;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE factory_create_queue(vs_tracer *self, const ds_queue_desc *desc,
                                                       const GUID *iid, void **out) {
    return create_queue(desc, 0, iid, out);
}

static HRESULT STDMETHODCALLTYPE factory_create_queue1(vs_tracer *self, const ds_queue_desc1 *desc,
                                                        const GUID *iid, void **out) {
    return create_queue(desc ? &desc->desc : NULL, desc ? desc->options : 0, iid, out);
}

static HRESULT STDMETHODCALLTYPE factory_staging_size(vs_tracer *self, UINT32 size) {
    if (size && (size < (16u << 20) || size > (32u << 20) || size % (4u << 20)))
        return E_INVALIDARG;

    AcquireSRWLockExclusive(&settings_lock);
    HRESULT hr = live_files_and_queues ? HRESULT_FROM_WIN32(ERROR_BUSY) : S_OK;
    if (SUCCEEDED(hr)) staging_size = size;
    ReleaseSRWLockExclusive(&settings_lock);
    VS_INFO(DLL "!SetStagingBufferSize(%u) -> %#lx", size, (unsigned long)hr);
    return hr;
}

static ULONG STDMETHODCALLTYPE factory_release(vs_tracer *self) {
    return InterlockedDecrement(&self->refs);
}

static BOOL CALLBACK init_factory(PINIT_ONCE once, void *unused, void **context) {
    init_object(&factory, &iid_factory, "IDStorageFactoryX2", (void *)factory_release);
    factory.refs = 0;
    factory.slots[3] = (void *)factory_create_queue;
    factory.slots[4] = (void *)factory_open_file;
    factory.slots[5] = (void *)factory_create_status;
    factory.slots[8] = (void *)factory_staging_size;
    factory.slots[10] = (void *)factory_create_queue1;
    return TRUE;
}

__declspec(dllexport) HRESULT WINAPI DStorageGetFactory(const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!InitOnceExecuteOnce(&init_once, init_factory, NULL, NULL)) return last_error();
    HRESULT hr = query_interface(&factory, iid, out);
    if (SUCCEEDED(hr)) VS_INFO(DLL "!DStorageGetFactory -> %p", (void *)&factory);
    return hr;
}
