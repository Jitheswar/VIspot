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

void *pcache_load(const uint64_t key[2], size_t *len) {
    *len = 0;
    if (!dir[0]) return NULL;
    char path[MAX_PATH + 80];
    path_for(key, path, sizeof path);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        InterlockedIncrement(&misses);
        return NULL;
    }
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
    if (data) InterlockedIncrement(&hits);
    return data;
}

void pcache_free(void *blob) {
    if (blob) HeapFree(GetProcessHeap(), 0, blob);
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
