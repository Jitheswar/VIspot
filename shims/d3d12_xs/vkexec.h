/* d3d12_xs RDNA2 compute executor (MIT OR Apache-2.0), clean-room.
 *
 * Runs native RDNA2 (ACCC/FSPX) compute shaders translated by vispot-rdna2
 * (vispot_rdna2.dll, C ABI in crates/vispot-rdna2-capi) inside vkd3d-proton
 * command lists, through vkd3d-proton's DXVK interop interfaces. Binding
 * contract: crates/vispot-rdna2/src/abi.rs (TRANSLATOR_ABI 12). Design and
 * state interplay: analysis/rdna2-translator.md ("In-title execution").
 */
#ifndef D3D12_XS_VKEXEC_H
#define D3D12_XS_VKEXEC_H
#include <stdint.h>

/* descriptors.c hooks */
void vkx_init(void *real_device);
uint32_t vkx_vspv_flags(void);
/* Backend-device VkPipelineCache helpers (pipeline_cache.c); 0 = unavailable. */
int vkx_pipeline_cache_header_valid(const void *data, size_t len);
int vkx_pipeline_cache_create(const void *data, size_t len, uint64_t *cache);
size_t vkx_pipeline_cache_store(uint64_t cache, const char *path);
void *vkx_pipeline_cache_data(uint64_t cache, size_t *len); /* HeapAlloc copy */
void vkx_pipeline_cache_destroy(uint64_t cache);
typedef struct vkx_heap vkx_heap;
/* Shader-visible CBV_SRV_UAV shadow heap (gpu_start = backend GPU handle start). */
vkx_heap *vkx_heap_create(uint64_t gpu_start, uint32_t n, int sampler);
void vkx_graphics_heap(void *list, vkx_heap *heap);
void vkx_graphics_clear_heaps(void *list);
void vkx_graphics_set_pso(void *list, ID3D12PipelineState *pso);
int vkx_graphics_has_hybrid(void *list);
void vkx_graphics_reset(void *list);
int vkx_graphics_begin(void *list, ID3D12GraphicsCommandList *real);
void vkx_log_root_args(void *list, unsigned long long id, UINT x, UINT y, UINT z);
void vkx_graphics_end(void *list, ID3D12GraphicsCommandList *real);
/* View `id` created: kind 0 CBV, 1 SRV, 2 UAV, 3 sampler; (a, b, c) as desc_create_* got them. */
/* `extra`: buffer views start this many bytes past FirstElement * stride. */
void vkx_view_created(uint32_t id, int kind, const void *a, const void *b, const void *c, uint64_t extra);
/* Element size of a typed buffer view format (0 if unknown). */
uint32_t vkx_buffer_format_bytes(DXGI_FORMAT f);
void vkx_view_set_title_va(uint32_t id, uint64_t va); /* diagnostics: a CBV's title BufferLocation */
/* Shadow slot `index` of `h` now holds view `id`. */
void vkx_heap_slot(vkx_heap *h, uint32_t index, uint32_t id);

/* d3d12_xs.c hooks */
/* CreateComputePipelineStateX: returns a translated PSO object, or NULL (caller
 * makes an UNTRANSLATED placeholder; the reason has been logged). */
void *vkx_create_compute_pso(const void *code, size_t len);
/* Xbox-native compute PSO (device +0x218): the FSPX section bodies (HwState,
 * ShaderId, code, bindings) held separately; same result contract. */
void *vkx_create_compute_pso_parts(const void *hw, size_t hw_len, const void *id, size_t id_len, const void *code,
                                   size_t code_len, const void *bind, size_t bind_len);
/* Device +0x218 descriptor (u64 words, analysis/native-pso.md): validated by
 * vr2_native_compute_desc, the parts copied out of title memory (never to disk). */
void *vkx_create_compute_pso_native(const void *desc);
int vkx_is_pso(void *pso);
uint32_t vkx_pso_serial(void *pso);
uint64_t vkx_pso_code_id(void *pso);
/* Reason of the last vkx_dispatch / vkx_dispatch_indirect skip on this thread. */
const char *vkx_last_skip(void);
/* GPU crumbs: CPU-only record of skipped work (see vkexec.c). */
void vkx_crumb_skip(void *list, const char *why, uint64_t id, uint32_t serial, uint32_t x, uint32_t y, uint32_t z);
/* Reason of this thread's last vkx_create_compute_pso* rejection. */
const char *vkx_last_reject(void);
/* SetPipelineState on wrapped list `list` (pso: translated PSO or NULL).
 * Prioritizes a still-queued deferred compute PSO. */
void vkx_list_set_pso(void *list, void *pso);
void vkx_list_clear_pipelines(void *list, BOOL release);
void vkx_track_submission(void *queue, UINT count, void *const *lists);
void vkx_release_queue(void *queue);
void vkx_reap_pipelines(void);
/* Frees driver pipeline resources after an out-of-memory pipeline creation
 * (evicts idle compute pipelines); returns the bytes freed. */
uint64_t vkx_pipeline_relieve(uint64_t bytes);

typedef struct {
    uint64_t live, retained;
    uint64_t live_bytes, retained_bytes;
    uint64_t live_unestimated, retained_unestimated;
    uint64_t cache_loads, untracked;
    uint64_t lru_evicted, lru_restored, lru_failed; /* bounded pipeline LRU (story-loading 12.25) */
} vkx_compute_stats;
void WINAPI VispotD3D12ComputePipelineStats(vkx_compute_stats *stats);
void vkx_log_compute_pipelines(void);

/* Waits until the list's bound RDNA2 compute PSO finishes deferred compilation
 * (returns 1 if ready, 0 if failed/unbound). */
int vkx_list_wait_pso(void *list);
/* 1 if the list's bound RDNA2 compute PSO originated from native slot 67. */
int vkx_list_pso_is_native(void *list);
/* Code id (and serial) of the list's bound RDNA2 compute PSO, 0 if none. */
uint64_t vkx_list_pso_id(void *list, uint32_t *serial);
/* Dispatch with a translated PSO bound: waits if deferred compilation is still
 * pending, then records into the backend list. Returns 1 if executed, 0 if
 * skipped (missing binding/heap), -1 if deferred translation/compile failed. */
int vkx_dispatch(void *list, void *real_list, unsigned x, unsigned y, unsigned z);
/* DispatchX with D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS: x/y/z are
 * total thread counts (GDKX). Runs ceil(n / group size) groups with the lanes
 * at or past n masked (abi.rs ABI 10 PC_THREAD_LIMIT). Returns as vkx_dispatch. */
int vkx_dispatch_threads(void *list, void *real_list, unsigned x, unsigned y, unsigned z);
/* ExecuteIndirect with a single-argument dispatch signature on a translated
 * RDNA2 compute PSO. `args`/`count` are backend resources; the offsets are
 * already relative to them (placement shifts applied). */
typedef struct {
    ID3D12Resource *args, *count;
    uint64_t offset, count_offset;
    unsigned stride, max_commands;
} vkx_indirect;
int vkx_dispatch_indirect(void *list, void *real_list, const vkx_indirect *ind);
/* Offline precompile of recorded compute corpus (.cjob) + game compute shaders
 * into the per-pipeline compute store. Returns number of failures, or -1. */
int vkx_precompile(int threads);
int vkx_pipeline_probe(int limit, int keep);
/* Installs root-argument recorders (compute slots 31 SetComputeRootDescriptorTable,
 * 37 SetComputeRootConstantBufferView) into a wrapped list's vtable; they
 * record and forward to the backend. */
void vkx_hook_list_slots(void **slots, unsigned shift);
void vkx_raw_trace_submit(void);
/* ExecuteCommandLists of wrapped list `list`, after desc_sync: translates
 * the raw descriptor tables its recording reads (their contents at execute,
 * not at record). */
BOOL vkx_list_submit(void *list);
void vkx_list_cancel_submit(void *list);
uint64_t vkx_builder_va_cell(void *list);
void vkx_trace_tables(int on);
void vkx_fp_begin(int on);
void vkx_fp_end(uint64_t *tables, uint64_t *consts);
/* Title VA and size of the first buffer V# the last fingerprinted draw's raw
 * tables held (VISPOT_DRAW_FP; 0 when none). */
uint64_t vkx_fp_first_vsharp(uint32_t *bytes);
void vkx_probe_tables(int on);
/* GPU breadcrumbs (VISPOT_GPU_CRUMBS=1, diagnostics): brackets one dispatch or
 * draw on backend list `real` (kind: 0 compute, 1 slot-57 draw, 2 slot-86
 * draw, 3 mesh, 4 indirect, 5 other draw). begin returns 0 when off. */
int vkx_crumbs_on(void);
uint32_t vkx_crumb_begin(void *list, void *real, uint32_t kind, uint64_t id, uint32_t serial, uint32_t x, uint32_t y,
                         uint32_t z);
int vkx_indirect_peek_on(void);
void vkx_crumb_indirect(void *real, uint32_t crumb, UINT type, UINT stride,
                       ID3D12Resource *args, uint64_t off, uint64_t delta, uint64_t width,
                       ID3D12Resource *count, uint64_t count_off, uint64_t count_delta, uint64_t count_width);
void vkx_crumb_end(void *real, uint32_t crumb);
extern void *volatile vkx_probe_aux;
#endif
