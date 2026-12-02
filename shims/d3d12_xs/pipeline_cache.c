/* Persistent backend pipeline cache (MIT OR Apache-2.0).
 *
 * Some translated pipelines take the NVIDIA backend 40-60 s to compile
 * (giant mesh programs), and the driver's own disk cache does not keep them:
 * every boot paid again. While vkd3d-proton's shader cache is enabled it
 * forces one global VkPipelineCache and never serializes driver binaries, so
 * D3D12 cached-PSO blobs carry nothing. Switching vkd3d to application-cache
 * mode (VKD3D_SHADER_CACHE_PATH=0, set here before the backend loads) gives
 * every PSO its own VkPipelineCache: ID3D12PipelineState::GetCachedBlob then
 * returns the driver binary, and a CachedPSO built from it skips the compile.
 *
 * d3d12_xs stores the blob of every pipeline that took at least
 * VISPOT_PIPELINE_CACHE_MIN_MS (default 250) to create, keyed by a hash of
 * its translated stages and state, under <VKD3D_SHADER_CACHE_PATH>/vispot/
 * (.cache/pipelines/vispot with run.sh), written atomically. The next boot
 * passes it back. vkd3d validates blobs (driver/device UUID, state hash); a
 * rejected blob is dropped and the pipeline compiles normally.
 *
 * OPT-IN (VISPOT_PIPELINE_CACHE=1). Measured on the Series S story boot:
 * application-cache mode also takes every ordinary pipeline away from the
 * NVIDIA driver's own disk cache. Mesh PSOs that took 1-3 ms then took
 * 23 ms to 3.6 s each, so only about 2,000 were created in 15 minutes
 * instead of about 13,000, and the setup menus came up late enough to put
 * the timed input script out of step. A per-PSO cache only for the giant
 * pipelines needs a vkd3d-proton change (it ties per-PSO caches to the
 * global mode); until then this stays off by default. */
#define COBJMACROS
#include "vispot_shim.h"
#include <d3d12.h>
#include <stdio.h>
#include "pipeline_cache.h"
#include "vkexec.h"

static char dir[MAX_PATH + 16]; /* "Z:/.../pipelines/vispot", empty when disabled */
static LONG min_ms = 250;
static volatile LONG hits, misses, stored, rejected;

void pcache_init(void) {
    static int done;
    if (done) return;
    done = 1;
    char v[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VISPOT_PIPELINE_CACHE", v, sizeof v);
    if (!(n == 1 && v[0] == '1')) return;
    n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", v, sizeof v);
    if (!n || n >= sizeof v - 16 || v[0] != '/') {
        vs_log("d3d12_xs: pipeline cache off (VKD3D_SHADER_CACHE_PATH is not a host path)");
        return;
    }
    char ms[16];
    if ((n = GetEnvironmentVariableA("VISPOT_PIPELINE_CACHE_MIN_MS", ms, sizeof ms)) && n < sizeof ms) min_ms = atol(ms);
    snprintf(dir, sizeof dir, "Z:%s/vispot", v);
    CreateDirectoryA(dir, NULL);
    /* Application-cache mode: per-PSO VkPipelineCache, serializable blobs. */
    SetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", "0");
    vs_log("d3d12_xs: pipeline cache %s (pipelines slower than %ld ms are kept)", dir, (long)min_ms);
}

int pcache_enabled(void) { return dir[0] != 0; }

static void path_for(const uint64_t key[2], char *out, size_t n) {
    snprintf(out, n, "%s/%016llx%016llx.bin", dir, (unsigned long long)key[0], (unsigned long long)key[1]);
}

static void *map_cache_file(const char *path, size_t *len) {
    *len = 0;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    void *data = NULL;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 31)) {
        HANDLE mapping = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
        if (mapping) {
            data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, (SIZE_T)size.QuadPart);
            CloseHandle(mapping);
            if (data) *len = (size_t)size.QuadPart;
        }
    }
    CloseHandle(f);
    return data;
}

void *pcache_load(const uint64_t key[2], size_t *len) {
    *len = 0;
    if (!dir[0]) return NULL;
    char path[MAX_PATH + 80];
    path_for(key, path, sizeof path);
    void *data = map_cache_file(path, len);
    if (data) InterlockedIncrement(&hits);
    else InterlockedIncrement(&misses);
    return data;
}

void pcache_free(void *blob) {
    if (blob) UnmapViewOfFile(blob);
}

void pcache_reject(const uint64_t key[2], HRESULT hr) {
    char path[MAX_PATH + 80];
    path_for(key, path, sizeof path);
    DeleteFileA(path);
    LONG k = InterlockedIncrement(&rejected);
    if (vs_should_log(k)) vs_log("d3d12_xs: cached pipeline blob rejected (%#lx) #%ld: recompiled", (unsigned long)hr, (long)k);
}

void pcache_store(const uint64_t key[2], ID3D12PipelineState *pso, ULONGLONG ms) {
    if (!dir[0] || !pso || (LONG64)ms < min_ms) return;
    ID3DBlob *blob = NULL;
    if (FAILED(ID3D12PipelineState_GetCachedBlob(pso, &blob)) || !blob) return;
    size_t len = ID3D10Blob_GetBufferSize(blob);
    if (len) {
        char path[MAX_PATH + 80], tmp[MAX_PATH + 112];
        path_for(key, path, sizeof path);
        snprintf(tmp, sizeof tmp, "%s.%lx.tmp", path, (unsigned long)GetCurrentThreadId());
        HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD w = 0;
        BOOL ok = f != INVALID_HANDLE_VALUE && WriteFile(f, ID3D10Blob_GetBufferPointer(blob), (DWORD)len, &w, NULL) &&
                  w == (DWORD)len;
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
            LONG k = InterlockedIncrement(&stored);
            if (vs_should_log(k))
                vs_log("d3d12_xs: pipeline cache: stored #%ld (%zu B, compiled in %llu ms); %ld hits, %ld misses so far",
                       (long)k, len, (unsigned long long)ms, (long)hits, (long)misses);
        } else {
            DeleteFileA(tmp);
        }
    }
    ID3D10Blob_Release(blob);
}

void pcache_key(uint64_t key[2], const D3D12_SHADER_BYTECODE *stages, unsigned nstages, const void *state,
                size_t state_len) {
    uint64_t a = 1469598103934665603ull, b = 0x9e3779b97f4a7c15ull;
    for (unsigned s = 0; s < nstages; s++) {
        const uint8_t *p = stages[s].pShaderBytecode;
        size_t n = p ? stages[s].BytecodeLength : 0;
        for (size_t i = 0; i < n; i++) {
            a = (a ^ p[i]) * 1099511628211ull;
            b = (b ^ p[i]) * 0x100000001b3ull + (b >> 29);
        }
        a = (a ^ n) * 1099511628211ull;
    }
    const uint8_t *q = state;
    for (size_t i = 0; i < state_len; i++) {
        a = (a ^ q[i]) * 1099511628211ull;
        b = (b ^ q[i]) * 0x100000001b3ull + (b >> 29);
    }
    key[0] = a;
    key[1] = b;
}

/* ---- per-pipeline store ------------------------------------------------
 *
 * Why: the NVIDIA driver's own disk cache (__GL_SHADER_DISK_CACHE_PATH) keeps
 * ordinary pipelines but not the giant translated mesh programs (0.3-3 MB of
 * SPIR-V): the same translated module compiled for 30-60 s again in
 * consecutive boots (e.g. eba76276b396180f, runs w6/w7), so story loading
 * queued thousands of mesh compiles every boot and the first cutscene skipped
 * its draws. Here every mesh pipeline gets its own VkPipelineCache (initial
 * data from its file when there is one), lent to vkd3d-proton for that one
 * creation through a CachedPSO marker blob. After a miss the cache data is
 * written to <dir>/<xx>/<key>.vkpc (atomic rename); a hit that still compiled
 * slowly (>= VISPOT_PSTORE_STALE_MS, 250) is rewritten, so a driver or
 * vkd3d-proton change heals itself. The key hashes the translated stages and
 * pointer-free state (pcache_key): run-stable, independent of creation order.
 * The driver validates the header (vendor, device, pipelineCacheUUID).
 * VISPOT_PSTORE=0 disables; it is also off in application-cache mode
 * (VISPOT_PIPELINE_CACHE=1) and when the backend lacks the marker patch. */
/* Sharded directories. Wine resolves a path whose last component does not
 * exist (every store miss, every new entry, every temporary file) by reading
 * the whole directory for a case-insensitive match, so with ~40k entries in
 * one flat directory each miss or write cost 100+ ms on the title's PSO
 * threads (cold boot: 32k graphics PSOs). Entries live in <dir>/<xx>/, xx the
 * key's top byte; flat entries from older builds are moved in once. */
static void shard_dirs(const char *d, const char *const *exts, int n_ext) {
    char p[MAX_PATH + 64];
    for (int i = 0; i < 256; i++) {
        snprintf(p, sizeof p, "%s/%02x", d, i);
        CreateDirectoryA(p, NULL);
    }
    long moved = 0;
    for (int e = 0; e < n_ext; e++) {
        snprintf(p, sizeof p, "%s/*%s", d, exts[e]);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(p, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            const char *f = fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || strlen(f) < 3 ||
                !strchr("0123456789abcdef", f[0]) || !strchr("0123456789abcdef", f[1]))
                continue;
            char from[MAX_PATH + 64], to[MAX_PATH + 72];
            snprintf(from, sizeof from, "%s/%s", d, f);
            snprintf(to, sizeof to, "%s/%.2s/%s", d, f, f);
            if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING)) moved++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (moved) vs_log("d3d12_xs: moved %ld flat entries of %s into shard directories", moved, d);
}
static char sdir[MAX_PATH + 16];
static LONG stale_ms = 250;
static LONG cs_stale_ms = 250;
static volatile LONG s_hits, s_misses, s_stale, s_rejected, s_failed;
static volatile LONG64 s_hit_ms, s_miss_ms;
static INIT_ONCE pstore_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK pstore_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    char v[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VISPOT_PSTORE", v, sizeof v);
    if (n == 1 && v[0] == '0') return TRUE;
    if (dir[0]) return TRUE; /* application-cache mode owns CachedPSO */
    HMODULE core = GetModuleHandleA("d3d12core.dll");
    UINT(WINAPI * marker_version)(void) =
        core ? (UINT(WINAPI *)(void))(void *)GetProcAddress(core, "vkd3d_vispot_cache_marker_version") : NULL;
    if (!marker_version || marker_version() != 1) {
        vs_log("d3d12_xs: pipeline store off (backend has no pipeline-cache marker support)");
        return TRUE;
    }
    uint64_t probe = 0;
    if (!vkx_pipeline_cache_create(NULL, 0, &probe)) {
        vs_log("d3d12_xs: pipeline store off (no backend VkDevice)");
        return TRUE;
    }
    vkx_pipeline_cache_destroy(probe);
    n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", v, sizeof v);
    if (!n || n >= sizeof v - 16 || v[0] != '/') {
        vs_log("d3d12_xs: pipeline store off (VKD3D_SHADER_CACHE_PATH is not a host path)");
        return TRUE;
    }
    char e[16];
    if ((n = GetEnvironmentVariableA("VISPOT_PSTORE_STALE_MS", e, sizeof e)) && n < sizeof e) stale_ms = atol(e);
    char d[MAX_PATH + 16];
    snprintf(d, sizeof d, "Z:%s/store", v);
    CreateDirectoryA(d, NULL);
    shard_dirs(d, (const char *const[]){".vkpc"}, 1);
    memcpy(sdir, d, sizeof sdir);
    vs_log("d3d12_xs: pipeline store %s (per-pipeline VkPipelineCache for mesh pipelines)", sdir);
    return TRUE;
}
int pstore_enabled(void) {
    InitOnceExecuteOnce(&pstore_once, pstore_init, NULL, NULL);
    return sdir[0] != 0;
}
static void spath(const uint64_t key[2], char *out, size_t n) {
    snprintf(out, n, "%s/%02x/%016llx%016llx.vkpc", sdir, (unsigned)(key[0] >> 56), (unsigned long long)key[0], (unsigned long long)key[1]);
}
static void *read_file(const char *path, size_t *len) {
    *len = 0;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    void *data = NULL;
    DWORD got = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 31) &&
        (data = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart)) &&
        ReadFile(f, data, (DWORD)size.QuadPart, &got, NULL) && got == (DWORD)size.QuadPart) {
        *len = got;
    } else if (data) {
        HeapFree(GetProcessHeap(), 0, data);
        data = NULL;
    }
    CloseHandle(f);
    return data;
}
static int write_atomic(const char *path, const void *data, size_t len) {
    char tmp[MAX_PATH + 112];
    snprintf(tmp, sizeof tmp, "%s.%lx.%lx.tmp", path, (unsigned long)GetCurrentProcessId(),
             (unsigned long)GetCurrentThreadId());
    HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w = 0;
    BOOL ok = f != INVALID_HANDLE_VALUE && WriteFile(f, data, (DWORD)len, &w, NULL) && w == (DWORD)len;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) return 1;
    DeleteFileA(tmp);
    return 0;
}
/* Store writer: a title thread that compiled a pipeline hands the entry to
 * one background thread instead of creating and renaming the file itself
 * (cold boots create ~32k graphics entries on the title's PSO threads, which
 * then sat in file-system waits). Bounded: past 64 MiB of pending data the
 * caller writes synchronously. */
typedef struct store_write {
    struct store_write *next;
    void *data;
    size_t len;
    ULONGLONG ms;
    int stale;
    char path[MAX_PATH + 80];
} store_write;
static CRITICAL_SECTION sw_lock;
static CONDITION_VARIABLE sw_cv = CONDITION_VARIABLE_INIT;
static store_write *sw_head, *sw_tail;
static LONG64 sw_bytes;
static BOOL sw_ok;
static INIT_ONCE sw_once = INIT_ONCE_STATIC_INIT;
static volatile LONG s_stored;
static volatile LONG64 s_bytes;
static void store_written(size_t len, ULONGLONG ms, int stale) {
    LONG k = InterlockedIncrement(&s_stored);
    InterlockedAdd64(&s_bytes, (LONG64)len);
    if (vs_should_log(k) || ms >= 10000)
        vs_log("d3d12_xs: pipeline store: stored #%ld (%zu KiB, compiled in %llu ms%s) at %.0f s", (long)k, len >> 10,
               (unsigned long long)ms, stale ? ", stale" : "", vs_uptime_s());
}
static DWORD WINAPI sw_thread(void *arg) {
    (void)arg;
    for (;;) {
        EnterCriticalSection(&sw_lock);
        while (!sw_head) SleepConditionVariableCS(&sw_cv, &sw_lock, INFINITE);
        store_write *w = sw_head;
        sw_head = w->next;
        if (!sw_head) sw_tail = NULL;
        LeaveCriticalSection(&sw_lock);
        if (write_atomic(w->path, w->data, w->len)) store_written(w->len, w->ms, w->stale);
        EnterCriticalSection(&sw_lock);
        sw_bytes -= (LONG64)w->len;
        LeaveCriticalSection(&sw_lock);
        HeapFree(GetProcessHeap(), 0, w->data);
        HeapFree(GetProcessHeap(), 0, w);
    }
    return 0;
}
static BOOL CALLBACK sw_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&sw_lock);
    HANDLE t = CreateThread(NULL, 0, sw_thread, NULL, 0, NULL);
    if (t) {
        sw_ok = TRUE;
        CloseHandle(t);
    }
    return TRUE;
}
/* Takes ownership of data. Returns 0 if the caller must write it itself. */
static int store_write_async(const char *path, void *data, size_t len, ULONGLONG ms, int stale) {
    InitOnceExecuteOnce(&sw_once, sw_init, NULL, NULL);
    if (!sw_ok) return 0;
    store_write *w = HeapAlloc(GetProcessHeap(), 0, sizeof *w);
    if (!w) return 0;
    *w = (store_write){NULL, data, len, ms, stale, {0}};
    snprintf(w->path, sizeof w->path, "%s", path);
    EnterCriticalSection(&sw_lock);
    if (sw_bytes + (LONG64)len > (64ll << 20)) {
        LeaveCriticalSection(&sw_lock);
        HeapFree(GetProcessHeap(), 0, w);
        return 0;
    }
    sw_bytes += (LONG64)len;
    if (sw_tail) sw_tail->next = w;
    else sw_head = w;
    sw_tail = w;
    LeaveCriticalSection(&sw_lock);
    WakeConditionVariable(&sw_cv);
    return 1;
}
int pstore_exists(const uint64_t key[2]) {
    if (!pstore_enabled()) return 0;
    char path[MAX_PATH + 80];
    spath(key, path, sizeof path);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}
int pstore_begin(const uint64_t key[2], pstore_ticket *t) {
    memset(t, 0, sizeof *t);
    if (!pstore_enabled()) return 0;
    char path[MAX_PATH + 80];
    spath(key, path, sizeof path);
    size_t len = 0;
    void *data = map_cache_file(path, &len);
    uint64_t cache = 0;
    if (data && vkx_pipeline_cache_create(data, len, &cache)) {
        t->hit = 1;
        t->file_len = len;
    } else if (data) {
        InterlockedIncrement(&s_rejected); /* driver refused the data: start empty, rewrite */
    }
    if (data) UnmapViewOfFile(data);
    if (!cache && !vkx_pipeline_cache_create(NULL, 0, &cache)) return 0;
    t->marker = (pstore_marker){0x43505356u /* "VSPC" */, 1, cache};
    return 1;
}
void pstore_end(const uint64_t key[2], pstore_ticket *t, HRESULT hr, ULONGLONG ms, int async) {
    if (!t->marker.cache) return;
    if (FAILED(hr)) {
        InterlockedIncrement(&s_failed);
    } else if (t->hit && (LONG64)ms < stale_ms) {
        InterlockedIncrement(&s_hits);
        InterlockedAdd64(&s_hit_ms, (LONG64)ms);
    } else {
        if (t->hit) InterlockedIncrement(&s_stale);
        else InterlockedIncrement(&s_misses);
        InterlockedAdd64(&s_miss_ms, (LONG64)ms);
        char path[MAX_PATH + 80];
        spath(key, path, sizeof path);
        if (async) {
            /* Title threads must not block on file I/O: copy and hand off. */
            size_t len = 0;
            void *data = vkx_pipeline_cache_data(t->marker.cache, &len);
            if (data && store_write_async(path, data, len, ms, t->hit)) data = NULL;
            else if (data && write_atomic(path, data, len)) store_written(len, ms, t->hit);
            if (data) HeapFree(GetProcessHeap(), 0, data);
        } else {
            /* Workers serialize straight into the mapped file (no heap copy). */
            size_t len = vkx_pipeline_cache_store(t->marker.cache, path);
            if (len) store_written(len, ms, t->hit);
        }
    }
    vkx_pipeline_cache_destroy(t->marker.cache);
    t->marker.cache = 0;
}
void pstore_stats(char *buf, size_t n) {
    LONG h = s_hits, m = s_misses;
    snprintf(buf, n, "store hits %ld (%.1f ms mean), misses %ld (%.0f ms mean), stale %ld, rejected %ld, failed %ld, "
             "stored %ld (%lld MiB)", (long)h, h ? (double)s_hit_ms / h : 0.0, (long)m,
             m + s_stale ? (double)s_miss_ms / (m + s_stale) : 0.0, (long)s_stale, (long)s_rejected, (long)s_failed,
             (long)s_stored, (long long)(s_bytes >> 20));
}
/* ---- mesh PSO corpus -------------------------------------------------- */
static char cdir[MAX_PATH + 16];
static BOOL corpus_recording;
static INIT_ONCE corpus_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK corpus_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    char v[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VISPOT_CORPUS", v, sizeof v);
    corpus_recording = n != 1 || v[0] != '0';
    n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", v, sizeof v);
    if (!n || n >= sizeof v - 16 || v[0] != '/') return TRUE;
    char d[MAX_PATH + 16];
    snprintf(d, sizeof d, "Z:%s/corpus", v);
    CreateDirectoryA(d, NULL);
    shard_dirs(d, (const char *const[]){".mjob", ".cjob"}, 2);
    memcpy(cdir, d, sizeof cdir);
    return TRUE;
}
const char *corpus_dir(void) {
    InitOnceExecuteOnce(&corpus_once, corpus_init, NULL, NULL);
    return cdir;
}
void corpus_put(uint64_t dkey, const void *rec, size_t len) {
    if (!corpus_dir()[0] || !corpus_recording) return;
    char path[MAX_PATH + 64];
    snprintf(path, sizeof path, "%s/%02x/%016llx.mjob", cdir, (unsigned)(dkey >> 56), (unsigned long long)dkey);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    static volatile LONG k;
    if (write_atomic(path, rec, len)) VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: mesh PSO corpus: recorded #%ld", k);
}

void corpus_put_cs(uint64_t dkey, const void *rec, size_t len) {
    if (!corpus_dir()[0] || !corpus_recording) return;
    char path[MAX_PATH + 64];
    snprintf(path, sizeof path, "%s/%02x/%016llx.cjob", cdir, (unsigned)(dkey >> 56), (unsigned long long)dkey);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    static volatile LONG k;
    if (write_atomic(path, rec, len)) VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: compute PSO corpus: recorded #%ld", k);
}

static DWORD corpus_each(const char *ext, void (*cb)(void *ctx, const char *path), void *ctx) {
    if (!corpus_dir()[0]) return ERROR_PATH_NOT_FOUND;
    for (int i = 0; i < 256; i++) {
        char pat[MAX_PATH + 64];
        snprintf(pat, sizeof pat, "%s/%02x/*%s", cdir, i, ext);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) continue;
            return e;
        }
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char path[2 * MAX_PATH + 32];
            if (snprintf(path, sizeof path, "%s/%02x/%s", cdir, i, fd.cFileName) < MAX_PATH + 64) cb(ctx, path);
        } while (FindNextFileA(h, &fd));
        DWORD e = GetLastError();
        FindClose(h);
        if (e != ERROR_NO_MORE_FILES) return e;
    }
    return ERROR_SUCCESS;
}

typedef struct {
    char (*paths)[MAX_PATH + 64];
    LONG n, cap;
    BOOL oom;
} corpus_list;
static void corpus_add(void *ctx, const char *path) {
    corpus_list *l = ctx;
    if (l->oom) return;
    if (l->n == l->cap) {
        LONG cap = l->cap ? l->cap * 2 : 1024;
        void *np = l->paths ? HeapReAlloc(GetProcessHeap(), 0, l->paths, (SIZE_T)cap * sizeof *l->paths)
                            : HeapAlloc(GetProcessHeap(), 0, (SIZE_T)cap * sizeof *l->paths);
        if (!np) { l->oom = TRUE; return; }
        l->paths = np;
        l->cap = cap;
    }
    snprintf(l->paths[l->n++], sizeof *l->paths, "%s", path);
}
DWORD corpus_collect(const char *ext, char (**paths)[MAX_PATH + 64], LONG *n) {
    corpus_list l = {0};
    DWORD e = corpus_each(ext, corpus_add, &l);
    if (e == ERROR_SUCCESS && l.oom) e = ERROR_NOT_ENOUGH_MEMORY;
    if (e != ERROR_SUCCESS && l.paths) {
        HeapFree(GetProcessHeap(), 0, l.paths);
        l.paths = NULL;
        l.n = 0;
    }
    *paths = l.paths;
    *n = l.n;
    return e;
}

/* ---- per-pipeline compute store (vkexec.c) ----------------------------- */
static char cs_sdir[MAX_PATH + 32];
static volatile LONG cs_hits, cs_misses, cs_stored, cs_stale, cs_rejected, cs_failed;
static volatile LONG64 cs_hit_ms, cs_miss_ms, cs_bytes;
static INIT_ONCE pstore_cs_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK pstore_cs_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    char v[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VISPOT_PSTORE", v, sizeof v);
    if (n == 1 && v[0] == '0') return TRUE;
    n = GetEnvironmentVariableA("VISPOT_CS_PSTORE", v, sizeof v);
    if (n == 1 && v[0] == '0') return TRUE;
    uint64_t probe = 0;
    if (!vkx_pipeline_cache_create(NULL, 0, &probe)) {
        vs_log("d3d12_xs: compute pipeline store off (no backend VkDevice)");
        return TRUE;
    }
    vkx_pipeline_cache_destroy(probe);
    n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", v, sizeof v);
    if (!n || n >= sizeof v - 32 || v[0] != '/') {
        vs_log("d3d12_xs: compute pipeline store off (VKD3D_SHADER_CACHE_PATH is not a host path)");
        return TRUE;
    }
    char e[16];
    if ((n = GetEnvironmentVariableA("VISPOT_PSTORE_STALE_MS", e, sizeof e)) && n < sizeof e) cs_stale_ms = atol(e);
    char d[MAX_PATH + 32];
    snprintf(d, sizeof d, "Z:%s/compute-store", v);
    CreateDirectoryA(d, NULL);
    shard_dirs(d, (const char *const[]){".vkpc"}, 1);
    memcpy(cs_sdir, d, sizeof cs_sdir);
    vs_log("d3d12_xs: compute pipeline store %s (per-pipeline VkPipelineCache for RDNA2 compute)", cs_sdir);
    return TRUE;
}

int pstore_cs_enabled(void) {
    InitOnceExecuteOnce(&pstore_cs_once, pstore_cs_init, NULL, NULL);
    return cs_sdir[0] != 0;
}

static void cs_spath(const uint64_t key[2], char *out, size_t n) {
    snprintf(out, n, "%s/%02x/%016llx%016llx.vkpc", cs_sdir, (unsigned)(key[0] >> 56), (unsigned long long)key[0], (unsigned long long)key[1]);
}

static void mix_bytes(uint64_t *a, uint64_t *b, const void *ptr, size_t len) {
    const uint8_t *p = (const uint8_t *)ptr;
    uint64_t x = *a, y = *b;
    for (size_t i = 0; i < len; i++) {
        x = (x ^ p[i]) * 1099511628211ull;
        y = (y ^ p[i]) * 0x100000001b3ull + (y >> 29);
    }
    x = (x ^ len) * 1099511628211ull;
    *a = x;
    *b = y;
}

void pstore_cs_key(uint64_t key[2], const pstore_cs_state *state, const uint32_t *sampler_words,
                   const uint32_t *spirv_words, size_t spirv_word_count) {
    uint64_t a = 1469598103934665603ull, b = 0x9e3779b97f4a7c15ull;
    static const char tag[] = "VSPC-CS-v1";
    mix_bytes(&a, &b, tag, sizeof tag - 1);
    /* Hash each field explicitly (no struct padding). */
    const uint32_t hdr[10] = {
        state->translator_abi, state->emitter_rev, state->driver.vendor_id, state->driver.device_id,
        state->driver.driver_version, state->subgroup_size, state->subgroup_ctl, state->stage_flags,
        state->sampler_heap, state->nsamplers,
    };
    mix_bytes(&a, &b, hdr, sizeof hdr);
    mix_bytes(&a, &b, state->driver.cache_uuid, sizeof state->driver.cache_uuid);
    if (state->nsamplers && sampler_words)
        mix_bytes(&a, &b, sampler_words, (size_t)state->nsamplers * 4 * sizeof(uint32_t));
    if (spirv_words && spirv_word_count)
        mix_bytes(&a, &b, spirv_words, spirv_word_count * sizeof(uint32_t));
    key[0] = a;
    key[1] = b;
}

int pstore_cs_exists(const uint64_t key[2]) {
    if (!pstore_cs_enabled()) return 0;
    char path[MAX_PATH + 96];
    cs_spath(key, path, sizeof path);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    /* Vulkan's version-one header contains four 32-bit fields and a 16-byte UUID. */
    uint8_t header[32];
    DWORD got = 0;
    LARGE_INTEGER size;
    const BOOL ok = GetFileSizeEx(f, &size) && size.QuadPart > (LONGLONG)sizeof header &&
                    ReadFile(f, header, sizeof header, &got, NULL);
    CloseHandle(f);
    return ok && vkx_pipeline_cache_header_valid(header, got);
}

int pstore_cs_begin(const uint64_t key[2], uint64_t *cache, int *hit) {
    *cache = 0;
    *hit = 0;
    if (!pstore_cs_enabled()) return 0;
    char path[MAX_PATH + 96];
    cs_spath(key, path, sizeof path);
    size_t len = 0;
    void *data = read_file(path, &len);
    uint64_t c = 0;
    if (data && len > 32 && vkx_pipeline_cache_create(data, len, &c)) {
        *hit = 1;
    } else if (data) {
        InterlockedIncrement(&cs_rejected);
    }
    if (data) HeapFree(GetProcessHeap(), 0, data);
    if (!c && !vkx_pipeline_cache_create(NULL, 0, &c)) return 0;
    *cache = c;
    return 1;
}

void pstore_cs_end(const uint64_t key[2], uint64_t cache, int hit, int ok, int refresh, ULONGLONG ms) {
    if (!cache) return;
    if (!ok) {
        InterlockedIncrement(&cs_failed);
        if (hit) {
            char path[MAX_PATH + 96];
            cs_spath(key, path, sizeof path);
            DeleteFileA(path);
        }
    } else if (hit && !refresh && (LONG64)ms < cs_stale_ms) {
        InterlockedIncrement(&cs_hits);
        InterlockedAdd64(&cs_hit_ms, (LONG64)ms);
    } else {
        if (hit) InterlockedIncrement(&cs_stale);
        else InterlockedIncrement(&cs_misses);
        InterlockedAdd64(&cs_miss_ms, (LONG64)ms);
        size_t len = 0;
        void *data = vkx_pipeline_cache_data(cache, &len);
        char path[MAX_PATH + 96];
        cs_spath(key, path, sizeof path);
        if (data && len > 32 && write_atomic(path, data, len)) {
            LONG k = InterlockedIncrement(&cs_stored);
            InterlockedAdd64(&cs_bytes, (LONG64)len);
            if (vs_should_log(k) || ms >= 10000)
                vs_log("d3d12_xs: compute store: stored #%ld (%zu KiB, compiled in %llu ms%s) at %.0f s", (long)k,
                       len >> 10, (unsigned long long)ms, hit ? ", stale" : "", vs_uptime_s());
        }
        if (data) HeapFree(GetProcessHeap(), 0, data);
    }
    vkx_pipeline_cache_destroy(cache);
}

void pstore_cs_stats(char *buf, size_t n) {
    LONG h = cs_hits, m = cs_misses;
    snprintf(buf, n, "cs-store hits %ld (%.1f ms mean), misses %ld (%.0f ms mean), stale %ld, rejected %ld, failed %ld, "
             "stored %ld (%lld MiB)", (long)h, h ? (double)cs_hit_ms / h : 0.0, (long)m,
             m + cs_stale ? (double)cs_miss_ms / (m + cs_stale) : 0.0, (long)cs_stale, (long)cs_rejected, (long)cs_failed,
             (long)cs_stored, (long long)(cs_bytes >> 20));
}

double vs_uptime_s(void) {
    static ULONGLONG start;
    if (!start) {
        FILETIME c, e, k, u;
        ULONGLONG now = GetTickCount64();
        if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
            FILETIME n;
            GetSystemTimeAsFileTime(&n);
            ULONGLONG ct = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
            ULONGLONG nt = ((ULONGLONG)n.dwHighDateTime << 32) | n.dwLowDateTime;
            start = now - (nt > ct ? (nt - ct) / 10000 : 0);
        } else {
            start = now;
        }
    }
    return (GetTickCount64() - start) / 1000.0;
}
