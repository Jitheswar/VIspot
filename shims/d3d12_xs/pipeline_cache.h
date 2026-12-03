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
 * <VKD3D_SHADER_CACHE_PATH>/store/<xx>/<key>.vkpc. */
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
/* async: write the entry on the store's writer thread (title threads; the
 * file may appear later, so callers that check pstore_exists pass 0). */
void pstore_end(const uint64_t key[2], pstore_ticket *t, HRESULT hr, ULONGLONG ms, int async);
void pstore_stats(char *buf, size_t n);
/* Mesh PSO corpus: one record per distinct deferred mesh request, kept as
 * <VKD3D_SHADER_CACHE_PATH>/corpus/<xx>/<dkey>.mjob for `vispot precompile`
 * (xx: top byte of the key; the store and corpus directories are sharded). */
const char *corpus_dir(void); /* "" when unavailable */
/* Returns a read-only mapping when its shader bytes match the input.
 * The runtime uses the current request's state. Release with pcache_free. */
void *corpus_map(uint64_t dkey, const void *rec, size_t len, size_t shader_offset);
/* Compute PSO corpus: <VKD3D_SHADER_CACHE_PATH>/corpus/<xx>/<dkey>.cjob. */
void corpus_put_cs(uint64_t dkey, const void *rec, size_t len);
/* Lists every corpus record with extension ext (".mjob"/".cjob") across the
 * shard directories into a HeapAlloc'd array (*paths, *n; NULL/0 on error).
 * Returns ERROR_SUCCESS or the Win32 enumeration error. */
DWORD corpus_collect(const char *ext, char (**paths)[MAX_PATH + 64], LONG *n);

/* Per-pipeline compute store (vkexec.c, default on, VISPOT_CS_PSTORE=0 off):
 * one VkPipelineCache per translated RDNA2 compute pipeline under
 * <VKD3D_SHADER_CACHE_PATH>/compute-store/<xx>/<key>.vkpc, keyed by translator ABI,
 * emitter revision, Vulkan driver identity (vendor/device/driver/UUID),
 * pipeline state (subgroup, flags, static samplers) and the full SPIR-V
 * bytecode. Reuses pipeline_cache.c atomic write and stale self-healing. */
typedef struct {
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t driver_version;
    uint8_t cache_uuid[16];
} pstore_driver_id;

typedef struct {
    uint32_t translator_abi;
    uint32_t emitter_rev;
    pstore_driver_id driver;
    uint32_t subgroup_size;
    uint32_t subgroup_ctl;
    uint32_t stage_flags;
    uint32_t sampler_heap;
    uint32_t nsamplers;
} pstore_cs_state;

int pstore_cs_enabled(void);
void pstore_cs_key(uint64_t key[2], const pstore_cs_state *state, const uint32_t *sampler_words,
                   const uint32_t *spirv_words, size_t spirv_word_count);
int pstore_cs_exists(const uint64_t key[2]);
int pstore_cs_begin(const uint64_t key[2], uint64_t *cache, int *hit, uint64_t *bytes);
void pstore_cs_end(const uint64_t key[2], uint64_t cache, int hit, int ok, int refresh, ULONGLONG ms, uint64_t *bytes);
void pstore_cs_stats(char *buf, size_t n);
/* Seconds since process creation (log timestamps). */
double vs_uptime_s(void);
#endif
