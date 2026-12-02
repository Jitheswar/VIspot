/* Persistent backend pipeline cache (pipeline_cache.c). */
#ifndef VISPOT_PIPELINE_CACHE_H
#define VISPOT_PIPELINE_CACHE_H
#include <d3d12.h>
#include <stdint.h>

void pcache_init(void); /* before the backend loads: selects vkd3d app-cache mode */
int pcache_enabled(void);
/* 128-bit key over the translated stages and the pointer-free state bytes. */
void pcache_key(uint64_t key[2], const D3D12_SHADER_BYTECODE *stages, unsigned nstages, const void *state,
                size_t state_len);
void *pcache_load(const uint64_t key[2], size_t *len); /* NULL on a miss; pcache_free */
void pcache_free(void *blob);
void pcache_reject(const uint64_t key[2], HRESULT hr);
void pcache_store(const uint64_t key[2], ID3D12PipelineState *pso, ULONGLONG compile_ms);

/* Per-pipeline store (default on): every backend mesh pipeline, and graphics
 * pipelines with large translated stages, compile into their own
 * VkPipelineCache, which is lent to vkd3d-proton for that one creation
 * (CachedPSO marker, third_party/vkd3d-proton patch) and kept as
 * <VKD3D_SHADER_CACHE_PATH>/store/<key>.vkpc. */
typedef struct {
    uint32_t magic, version; /* vkd3d-proton state.c vispot_cache_marker */
    uint64_t cache;
} pstore_marker;
typedef struct {
    pstore_marker marker;
    int hit;          /* the file existed and the driver accepted it */
    size_t file_len;
} pstore_ticket;
int pstore_enabled(void);
int pstore_exists(const uint64_t key[2]); /* a stored blob is on disk */
/* Returns 1 and fills t when this creation should use the store. */
int pstore_begin(const uint64_t key[2], pstore_ticket *t);
/* After the creation: stores new (or stale) blobs, frees the cache, counts. */
void pstore_end(const uint64_t key[2], pstore_ticket *t, HRESULT hr, ULONGLONG ms);
void pstore_stats(char *buf, size_t n);
/* Mesh PSO corpus: one record per distinct deferred mesh request, kept as
 * <VKD3D_SHADER_CACHE_PATH>/corpus/<dkey>.mjob for `vispot precompile`. */
const char *corpus_dir(void); /* "" when unavailable */
/* Returns a read-only mapping when its shader bytes match the input.
 * The runtime uses the current request's state. Release with pcache_free. */
void *corpus_map(uint64_t dkey, const void *rec, size_t len, size_t shader_offset);
/* Seconds since process creation (log timestamps). */
double vs_uptime_s(void);
#endif
