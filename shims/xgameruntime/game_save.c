/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "runtime.h"
#include <wchar.h>
#include <wctype.h>

enum { ScidMax = 64, ContainerMax = 256, BlobNameMax = 65 };
enum { ProviderHandle = 0x56535052, ContainerHandle = 0x5653434e, UpdateHandle = 0x56535550 };
#define UPDATE_MAX (16u * 1024 * 1024)
#define CONTAINER_MAX (256u * 1024 * 1024)
#define INVALID_CONTAINER ((HRESULT)0x80830001L)
#define UPDATE_TOO_BIG ((HRESULT)0x80830005L)
#define BUFFER_TOO_SMALL ((HRESULT)0x80830007L)
#define BLOB_NOT_FOUND ((HRESULT)0x80830008L)

typedef struct {
    uint32_t kind;
    WCHAR path[XGR_PATH_CAP];
} SaveProvider;

typedef struct {
    uint32_t kind;
    WCHAR path[XGR_PATH_CAP];
} SaveContainer;

typedef struct Blob Blob;
struct Blob {
    Blob *next;
    char name[BlobNameMax + 1];
    uint32_t size;
    bool deleted;
    uint8_t data[];
};

typedef struct {
    uint32_t kind;
    SaveContainer container;
    Blob *changes;
    size_t bytes;
    bool submitted;
} SaveUpdate;

typedef struct {
    const char *name;
    uint32_t size;
    uint8_t *data;
} SaveBlob;

typedef struct {
    const void *user;
    bool sync;
    char scid[ScidMax + 1];
    SaveProvider *provider;
} SaveInitialization;

static const char initialize_identity;

static volatile LONG file_serial;

static bool safe_name(const char *name, size_t max, bool allow_slash) {
    if (!name || !*name || strlen(name) > max || *name == '.' || *name == '-') return false;
    if (name[strlen(name) - 1] == '.' || strstr(name, "..")) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= 'a' && *p <= 'z') || *p == '_' || *p == '-' || *p == '.' ||
            (allow_slash && *p == '/')) continue;
        return false;
    }
    return true;
}

static HRESULT ensure_directory(const WCHAR *path) {
    if (CreateDirectoryW(path, NULL)) return S_OK;
    DWORD error = GetLastError();
    if (error != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(error);
    DWORD flags = GetFileAttributesW(path);
    if (flags == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    return (flags & FILE_ATTRIBUTE_DIRECTORY) && !(flags & FILE_ATTRIBUTE_REPARSE_POINT)
        ? S_OK : E_ACCESSDENIED;
}

static HRESULT initialize(const void *user, const char *scid, bool sync, SaveProvider **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!runtime_is_local_user(user)) return E_HANDLE;
    if (!safe_name(scid, ScidMax, false)) return E_INVALIDARG;
    const WCHAR *dir;
    HRESULT hr = runtime_save_directory(&dir);
    if (FAILED(hr)) return hr;
    SaveProvider *provider = malloc(sizeof *provider);
    if (!provider) return E_OUTOFMEMORY;
    provider->kind = ProviderHandle;
    int n = swprintf(provider->path, XGR_PATH_CAP, L"%ls\\gdk-%hs", dir, scid);
    hr = (n < 0 || n >= XGR_PATH_CAP) ? E_INVALIDARG : ensure_directory(provider->path);
    if (FAILED(hr)) free(provider);
    else *out = provider;
    return hr;
}

static HRESULT initialize_provider(vs_tracer *iface, const void *user, const char *scid,
                                    bool sync, SaveProvider **out) {
    return initialize(user, scid, sync, out);
}

static HRESULT initialize_work(AsyncOp op, ProviderData *data) {
    SaveInitialization *init = data->context;
    switch (op) {
    case AsyncBegin:
        return async_schedule(data->async, 0);
    case AsyncWork: {
        HRESULT hr = initialize(init->user, init->scid, init->sync, &init->provider);
        async_complete(data->async, hr, sizeof(SaveProvider *));
        break;
    }
    case AsyncResult:
        *(SaveProvider **)data->buffer = init->provider;
        init->provider = NULL;
        break;
    case AsyncCleanup:
        free(init->provider);
        break;
    default:
        break;
    }
    return S_OK;
}

static HRESULT initialize_async(vs_tracer *iface, const void *user, const char *scid,
                                 bool sync, AsyncBlock *block) {
    if (!runtime_is_local_user(user)) return E_HANDLE;
    if (!safe_name(scid, ScidMax, false)) return E_INVALIDARG;
    SaveInitialization *init = calloc(1, sizeof *init);
    if (!init) return E_OUTOFMEMORY;
    init->user = user;
    init->sync = sync;
    strcpy(init->scid, scid);
    return async_begin_owned(block, init, &initialize_identity, initialize_work);
}

static HRESULT initialize_result(vs_tracer *iface, AsyncBlock *block, SaveProvider **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    return async_result(block, &initialize_identity, sizeof *out, out, NULL);
}

static void close_provider(vs_tracer *iface, SaveProvider *provider) {
    if (provider && provider->kind == ProviderHandle) free(provider);
}

static HRESULT quota(vs_tracer *iface, SaveProvider *provider, int64_t *out) {
    if (!provider || provider->kind != ProviderHandle || !out) return E_INVALIDARG;
    ULARGE_INTEGER available;
    if (!GetDiskFreeSpaceExW(provider->path, &available, NULL, NULL))
        return HRESULT_FROM_WIN32(GetLastError());
    *out = available.QuadPart > INT64_MAX ? INT64_MAX : (int64_t)available.QuadPart;
    return S_OK;
}

/* Encode a case-insensitive container identifier without interpreting separators.
 * Split long names into components that fit Wine's host filesystem. */
static HRESULT create_container(vs_tracer *iface, SaveProvider *provider,
                                 const char *name, SaveContainer **out) {
    if (!provider || provider->kind != ProviderHandle || !out) return E_INVALIDARG;
    *out = NULL;
    if (!safe_name(name, ContainerMax, true)) return INVALID_CONTAINER;
    size_t base = wcslen(provider->path), length = strlen(name);
    if (base + length * 2 + 16 >= XGR_PATH_CAP) return E_INVALIDARG;
    SaveContainer *container = malloc(sizeof *container);
    if (!container) return E_OUTOFMEMORY;
    container->kind = ContainerHandle;
    wcscpy(container->path, provider->path);
    WCHAR *pos = container->path + base;
    const WCHAR hex[] = L"0123456789abcdef";
    for (size_t i = 0; i < length; ++i) {
        if (!(i % 100)) *pos++ = L'\\';
        unsigned c = (unsigned char)name[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        *pos++ = hex[c >> 4];
        *pos++ = hex[c & 15];
    }
    wcscpy(pos, L".vsg");
    *out = container;
    return S_OK;
}

static void close_container(vs_tracer *iface, SaveContainer *container) {
    if (container && container->kind == ContainerHandle) free(container);
}

static HRESULT create_update(vs_tracer *iface, SaveContainer *container, const char *display_name,
                              SaveUpdate **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!container || container->kind != ContainerHandle || !display_name) return E_INVALIDARG;
    SaveUpdate *update = calloc(1, sizeof *update);
    if (!update) return E_OUTOFMEMORY;
    update->kind = UpdateHandle;
    update->container = *container;
    *out = update;
    return S_OK;
}

static void free_blobs(Blob *blobs) {
    while (blobs) {
        Blob *prev = blobs;
        blobs = blobs->next;
        free(prev);
    }
}

static Blob **find_blob(Blob **list, const char *name) {
    while (*list && _stricmp((*list)->name, name)) list = &(*list)->next;
    return list;
}

static void close_update(vs_tracer *iface, SaveUpdate *update) {
    if (!update || update->kind != UpdateHandle) return;
    free_blobs(update->changes);
    free(update);
}

static HRESULT change_blob(SaveUpdate *update, const char *name, const void *data,
                           size_t size, bool deleted) {
    if (!update || update->kind != UpdateHandle || update->submitted || !name || !*name || strlen(name) > BlobNameMax ||
        (size && !data)) return E_INVALIDARG;
    if (size > UPDATE_MAX - update->bytes) return UPDATE_TOO_BIG;
    Blob **entry = find_blob(&update->changes, name);
    if (*entry) return E_INVALIDARG;
    Blob *blob = calloc(1, sizeof *blob + size);
    if (!blob) return E_OUTOFMEMORY;
    strcpy(blob->name, name);
    blob->size = (uint32_t)size;
    blob->deleted = deleted;
    if (size) memcpy(blob->data, data, size);
    *entry = blob;
    update->bytes += size;
    return S_OK;
}

static HRESULT write_blob(vs_tracer *iface, SaveUpdate *update, const char *name,
                           const void *data, size_t size) {
    return change_blob(update, name, data, size, false);
}

static HRESULT delete_blob(vs_tracer *iface, SaveUpdate *update, const char *name) {
    return change_blob(update, name, NULL, 0, true);
}

static bool read_exact(HANDLE file, void *out, DWORD size) {
    DWORD actual;
    return ReadFile(file, out, size, &actual, NULL) && actual == size;
}

static bool write_exact(HANDLE file, const void *data, DWORD size) {
    DWORD actual;
    return WriteFile(file, data, size, &actual, NULL) && actual == size;
}

static const char magic[8] = "VISAVE1";

static HRESULT read_container(const WCHAR *path, Blob **out) {
    *out = NULL;
    HANDLE file = CreateFileW(path, GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? S_OK : HRESULT_FROM_WIN32(error);
    }
    LARGE_INTEGER size;
    char header[sizeof magic];
    HRESULT hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (!GetFileSizeEx(file, &size) || size.QuadPart < (LONGLONG)sizeof magic ||
        size.QuadPart > CONTAINER_MAX || !read_exact(file, header, sizeof header) ||
        memcmp(header, magic, sizeof magic)) goto end;

    size_t left = (size_t)size.QuadPart - sizeof magic;
    Blob **tail = out;
    while (left) {
        uint32_t meta[2];
        if (left < sizeof meta || !read_exact(file, meta, sizeof meta)) goto end;
        left -= sizeof meta;
        uint32_t name_size = meta[0], data_size = meta[1];
        if (!name_size || name_size > BlobNameMax || data_size > UPDATE_MAX ||
            name_size + data_size > left) goto end;
        Blob *blob = calloc(1, sizeof *blob + data_size);
        if (!blob) {
            hr = E_OUTOFMEMORY;
            goto end;
        }
        *tail = blob;
        tail = &blob->next;
        if (!read_exact(file, blob->name, name_size) || strlen(blob->name) != name_size ||
            !read_exact(file, blob->data, data_size)) goto end;
        blob->size = data_size;
        left -= name_size + data_size;
    }
    hr = S_OK;
end:
    CloseHandle(file);
    if (FAILED(hr)) {
        free_blobs(*out);
        *out = NULL;
    }
    return hr;
}

static HRESULT prepare_parent(WCHAR *path) {
    /* Only the hex-encoded levels after the provider root can be created here. */
    WCHAR *component = wcsrchr(path, L'\\');
    if (!component) return E_INVALIDARG;
    *component = 0;
    HRESULT hr = ensure_directory(path);
    if (hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
        hr = prepare_parent(path);
        if (SUCCEEDED(hr)) hr = ensure_directory(path);
    }
    *component = L'\\';
    return hr;
}

static HRESULT commit(const WCHAR *dest, Blob *blobs) {
    WCHAR *tmp = malloc(XGR_PATH_CAP * sizeof *tmp);
    if (!tmp) return E_OUTOFMEMORY;
    wcscpy(tmp, dest);
    HRESULT hr = prepare_parent(tmp);
    if (FAILED(hr)) {
        free(tmp);
        return hr;
    }

    LONG serial = InterlockedIncrement(&file_serial);
    int length = swprintf(tmp, XGR_PATH_CAP, L"%ls.%lu.%ld.tmp", dest, GetCurrentProcessId(), serial);
    if (length < 0 || length >= XGR_PATH_CAP) {
        free(tmp);
        return E_INVALIDARG;
    }
    HANDLE file = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        free(tmp);
        return hr;
    }
    size_t bytes = sizeof magic;
    bool ok = write_exact(file, magic, sizeof magic);
    for (Blob *blob = blobs; ok && blob; blob = blob->next) {
        uint32_t meta[2] = {(uint32_t)strlen(blob->name), blob->size};
        bytes += sizeof meta + meta[0] + meta[1];
        ok = bytes <= CONTAINER_MAX && write_exact(file, meta, sizeof meta) &&
             write_exact(file, blob->name, meta[0]) && write_exact(file, blob->data, meta[1]);
    }
    ok = ok && FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok) hr = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    else if (!MoveFileExW(tmp, dest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        hr = HRESULT_FROM_WIN32(GetLastError());
    if (FAILED(hr)) DeleteFileW(tmp);
    free(tmp);
    return hr;
}

static HANDLE lock_container(const WCHAR *path) {
    /* Wine shares named mutexes across processes in the same prefix. Hash
     * collisions can serialize unrelated writes but never mix their data. */
    uint64_t hash = UINT64_C(14695981039346656037);
    for (; *path; ++path) {
        hash ^= (uint16_t)towlower(*path);
        hash *= UINT64_C(1099511628211);
    }
    WCHAR name[48];
    swprintf(name, sizeof name / sizeof *name, L"Local\\VIspot.Save.%016llx",
             (unsigned long long)hash);
    HANDLE mutex = CreateMutexW(NULL, FALSE, name);
    if (!mutex) return NULL;
    DWORD wait = WaitForSingleObject(mutex, INFINITE);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) return mutex;
    DWORD error = GetLastError();
    CloseHandle(mutex);
    SetLastError(error);
    return NULL;
}

static HRESULT submit_update(vs_tracer *iface, SaveUpdate *update) {
    if (!update || update->kind != UpdateHandle || update->submitted) return E_INVALIDARG;
    update->submitted = true;
    Blob *current;
    HANDLE lock = lock_container(update->container.path);
    if (!lock) return HRESULT_FROM_WIN32(GetLastError());
    HRESULT hr = read_container(update->container.path, &current);
    if (SUCCEEDED(hr)) {
        while (update->changes) {
            Blob *change = update->changes;
            update->changes = change->next;
            Blob **match = find_blob(&current, change->name);
            if (*match) {
                Blob *previous = *match;
                *match = previous->next;
                free(previous);
            }
            if (change->deleted) free(change);
            else {
                change->next = current;
                current = change;
            }
        }
        hr = commit(update->container.path, current);
    }
    free_blobs(current);
    ReleaseMutex(lock);
    CloseHandle(lock);
    return hr;
}

static HRESULT pack_blobs(Blob *blobs, const char *const *names, uint32_t requested,
                          size_t capacity, SaveBlob *out, uint32_t *count, size_t *bytes) {
    size_t required = 0;
    uint32_t n = 0;
    Blob *blob = blobs;
    while (names ? n < requested : blob != NULL) {
        if (names) blob = names[n] ? *find_blob(&blobs, names[n]) : NULL;
        if (!blob) return BLOB_NOT_FOUND;
        size_t added = sizeof *out + strlen(blob->name) + 1 + blob->size;
        if (added > SIZE_MAX - required) return E_OUTOFMEMORY;
        required += added;
        ++n;
        blob = blob->next;
    }

    if (bytes) *bytes = required;
    *count = n;
    if (!out || !n) return S_OK;
    if (capacity < required) return BUFFER_TOO_SMALL;

    char *dst = (char *)(out + n);
    blob = blobs;
    for (uint32_t i = 0; i < n; ++i) {
        if (names) blob = *find_blob(&blobs, names[i]);
        out[i].name = dst;
        size_t length = strlen(blob->name) + 1;
        memcpy(dst, blob->name, length);
        dst += length;
        out[i].size = blob->size;
        out[i].data = (uint8_t *)dst;
        memcpy(dst, blob->data, blob->size);
        dst += blob->size;
        blob = blob->next;
    }
    return S_OK;
}

static HRESULT read_blob_data(vs_tracer *iface, SaveContainer *container, const char **names,
                              uint32_t *count, size_t capacity, SaveBlob *out) {
    if (!container || container->kind != ContainerHandle || !count || !out) return E_INVALIDARG;
    uint32_t requested = *count;
    *count = 0;
    Blob *blobs;
    HRESULT hr = read_container(container->path, &blobs);
    if (FAILED(hr)) return hr;
    uint32_t found;
    hr = pack_blobs(blobs, names, requested, capacity, out, &found, NULL);
    if (SUCCEEDED(hr)) *count = found;
    free_blobs(blobs);
    return hr;
}

static const char read_identity;

typedef struct {
    SaveContainer container;
    Blob *blobs;
    size_t result_bytes;
    uint32_t count;
    bool all;
    const char *names[];
} ReadRequest;

static HRESULT read_work(AsyncOp op, ProviderData *data) {
    ReadRequest *request = data->context;
    const char **names = request->all ? NULL : request->names;
    switch (op) {
    case AsyncBegin:
        return async_schedule(data->async, 0);
    case AsyncWork: {
        HRESULT hr = read_container(request->container.path, &request->blobs);
        uint32_t count;
        if (SUCCEEDED(hr))
            hr = pack_blobs(request->blobs, names, request->count, 0, NULL,
                            &count, &request->result_bytes);
        async_complete(data->async, hr, request->result_bytes + sizeof count);
        break;
    }
    case AsyncResult: {
        uint32_t count;
        HRESULT hr = pack_blobs(request->blobs, names, request->count, data->size,
                                data->buffer, &count, NULL);
        if (SUCCEEDED(hr))
            memcpy((char *)data->buffer + request->result_bytes, &count, sizeof count);
        return hr;
    }
    case AsyncCancel:
        async_complete(data->async, E_ABORT, 0);
        break;
    case AsyncCleanup:
        free_blobs(request->blobs);
        break;
    }
    return S_OK;
}

static HRESULT read_async(vs_tracer *iface, SaveContainer *container, const char **names,
                          uint32_t count, AsyncBlock *block) {
    if (!container || container->kind != ContainerHandle) return E_HANDLE;
    size_t name_count = names ? count : 0;
    const size_t slot_bytes = sizeof(const char *) + BlobNameMax + 1;
    if (name_count > (SIZE_MAX - sizeof(ReadRequest)) / slot_bytes) return E_OUTOFMEMORY;
    ReadRequest *request = calloc(1, sizeof *request + name_count * slot_bytes);
    if (!request) return E_OUTOFMEMORY;
    request->container = *container;
    request->all = !names;
    request->count = count;
    char *storage = (char *)(request->names + name_count);
    for (size_t i = 0; i < name_count; ++i) {
        if (!names[i] || !*names[i] || strlen(names[i]) > BlobNameMax) {
            free(request);
            return E_INVALIDARG;
        }
        request->names[i] = storage;
        strcpy(storage, names[i]);
        storage += BlobNameMax + 1;
    }
    return async_begin_owned(block, request, &read_identity, read_work);
}

static HRESULT read_result(vs_tracer *iface, AsyncBlock *block, size_t capacity,
                           SaveBlob *out, uint32_t *count) {
    if (!count || !out) return E_INVALIDARG;
    *count = 0;
    size_t used;
    HRESULT hr = async_result(block, &read_identity, capacity, out, &used);
    if (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)) return BUFFER_TOO_SMALL;
    if (SUCCEEDED(hr) && used >= sizeof *count)
        memcpy(count, (char *)out + used - sizeof *count, sizeof *count);
    return hr;
}

typedef struct {
    const char *name, *display_name;
    uint32_t blob_count;
    uint64_t total_size;
    int64_t modified; /* time_t */
    bool needs_sync;
} ContainerInfo;

typedef struct {
    const char *name;
    uint32_t size;
} BlobInfo;

typedef bool (*ContainerCallback)(const ContainerInfo *, void *);
typedef bool (*BlobCallback)(const BlobInfo *, void *);

static int hex_digit(WCHAR c) {
    return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
}

/* Walks the hex-encoded container files below one provider directory.
 * Names come back in their stored, lowercase form. Returns false once the
 * title's callback asks to stop. */
static bool enumerate_dir(WCHAR *path, char *name, size_t used, const char *prefix,
                          ContainerCallback callback, void *context) {
    size_t base = wcslen(path);
    if (base + 4 >= XGR_PATH_CAP) return true;
    wcscpy(path + base, L"\\*");
    WIN32_FIND_DATAW found;
    HANDLE find = FindFirstFileW(path, &found);
    path[base] = 0;
    if (find == INVALID_HANDLE_VALUE) return true;
    bool more = true;
    do {
        const WCHAR *entry = found.cFileName;
        size_t length = wcslen(entry);
        bool dir = found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        if (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        size_t digits = dir ? length : length > 4 && !_wcsicmp(entry + length - 4, L".vsg")
                                       ? length - 4 : 0;
        if (!digits || digits % 2 || used + digits / 2 > ContainerMax ||
            base + 1 + length >= XGR_PATH_CAP) continue;
        size_t at = used;
        bool valid = true;
        for (size_t i = 0; i < digits && valid; i += 2) {
            int hi = hex_digit(entry[i]), lo = hex_digit(entry[i + 1]);
            valid = hi >= 0 && lo >= 0 && (hi || lo);
            if (valid) name[at++] = (char)(hi << 4 | lo);
        }
        if (!valid) continue;
        name[at] = 0;
        path[base] = L'\\';
        wcscpy(path + base + 1, entry);
        if (dir) {
            more = enumerate_dir(path, name, at, prefix, callback, context);
        } else if (!_strnicmp(name, prefix, strlen(prefix))) {
            Blob *blobs;
            if (SUCCEEDED(read_container(path, &blobs))) {
                ContainerInfo info = {.name = name, .display_name = name};
                for (Blob *blob = blobs; blob; blob = blob->next) {
                    ++info.blob_count;
                    info.total_size += blob->size;
                }
                free_blobs(blobs);
                ULARGE_INTEGER time = {.LowPart = found.ftLastWriteTime.dwLowDateTime,
                                       .HighPart = found.ftLastWriteTime.dwHighDateTime};
                info.modified = time.QuadPart / 10000000 - 11644473600ll;
                more = callback(&info, context);
            }
        }
        path[base] = 0;
    } while (more && FindNextFileW(find, &found));
    FindClose(find);
    return more;
}

static HRESULT enumerate_by_name(vs_tracer *iface, SaveProvider *provider, const char *prefix,
                                 void *context, ContainerCallback callback) {
    if (!provider || provider->kind != ProviderHandle || !callback) return E_INVALIDARG;
    if (!prefix) prefix = "";
    WCHAR *path = malloc(XGR_PATH_CAP * sizeof *path);
    char *name = malloc(ContainerMax + 1);
    if (!path || !name) {
        free(path);
        free(name);
        return E_OUTOFMEMORY;
    }
    wcscpy(path, provider->path);
    enumerate_dir(path, name, 0, prefix, callback, context);
    VS_INFO("xgameruntime: XGameSaveEnumerateContainerInfoByName(\"%s\")", prefix);
    free(path);
    free(name);
    return S_OK;
}

static HRESULT enumerate_all(vs_tracer *iface, SaveProvider *provider, void *context,
                             ContainerCallback callback) {
    return enumerate_by_name(iface, provider, "", context, callback);
}

static HRESULT enumerate_blobs(vs_tracer *iface, SaveContainer *container, void *context,
                               BlobCallback callback) {
    if (!container || container->kind != ContainerHandle || !callback) return E_INVALIDARG;
    Blob *blobs;
    HRESULT hr = read_container(container->path, &blobs);
    if (FAILED(hr)) return hr;
    for (Blob *blob = blobs; blob; blob = blob->next) {
        BlobInfo info = {blob->name, blob->size};
        if (!callback(&info, context)) break;
    }
    free_blobs(blobs);
    return S_OK;
}

void install_saves(vs_tracer *iface) {
    iface->slots[3] = initialize_provider;
    iface->slots[4] = initialize_async;
    iface->slots[5] = initialize_result;
    iface->slots[6] = close_provider;
    iface->slots[9] = quota;
    iface->slots[11] = create_container;
    iface->slots[13] = enumerate_by_name;
    iface->slots[14] = enumerate_all;
    iface->slots[16] = enumerate_blobs;
    iface->slots[17] = close_container;
    iface->slots[20] = read_blob_data;
    iface->slots[21] = read_async;
    iface->slots[22] = read_result;
    iface->slots[23] = create_update;
    iface->slots[24] = close_update;
    iface->slots[27] = write_blob;
    iface->slots[28] = delete_blob;
    iface->slots[29] = submit_update;
}
