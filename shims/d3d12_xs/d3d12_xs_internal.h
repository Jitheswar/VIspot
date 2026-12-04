/* d3d12_xs internal interfaces (MIT OR Apache-2.0). */
#ifndef D3D12_XS_INTERNAL_H
#define D3D12_XS_INTERNAL_H
/* Replaces struct-returning vtable slots of a backend object's vtable with
 * convention-detecting thunks (see abi.c). Idempotent per vtable slot. */
typedef struct {
    unsigned slot;
    int ret8; /* 1: aggregate <= 8 bytes returned in RAX by the title's C-style call */
} abi_slot;
int abi_patch_object(void *obj, const abi_slot *slots, unsigned nslots, const char *what);
void *abi_original(void **vtbl, unsigned slot);

/* title_hooks.c: runtime calls that hold the title (pipeline compiles) do not
 * tick its stall watchdog; see "Held calls". */
void title_hold_begin(void);
void title_hold_end(void);
void title_hold_worker(void);
int title_background_worker(void); /* title_hold_worker + VISPOT_COMPILE_NICE */
void title_install_sleep_hook(void);

/* d3d12_xs.c: backend object behind an Xbox wrapper. */
void *xobj_real(void *obj);

/* fence.c: Xbox fences (slot 12 = completed-value address). */
void *fence_wrap(void *real);
void *fence_unwrap(void *obj);
int fence_is_x(void *obj);
void cpuw_record(void *list, uint64_t va, uint64_t value, int size);
void cpuw_reset(void *list);
void cpuw_submit(void *backend_queue, UINT n, void *const *lists);

/* memory.c */
void mem_init(void *real_device);
uint64_t mem_translate_va(uint64_t va);
/* Bytes of backend memory behind title VA `va` up to the end of the range
 * that maps it (0 when unmapped): bounds raw V#s so the GPU never reads past
 * the memory that backs them (an unmapped device address stalls NVIDIA). */
uint64_t mem_backing_bytes(uint64_t va);
/* Snapshot of all live mapped GPU buffer ranges [lo, hi) for VISPOT_ADDR_CHECK=1. */
typedef struct { uint64_t lo, hi; } mem_gpu_range;
uint64_t mem_ranges_generation(void);
uint64_t mem_texture_generation(void);
size_t mem_snapshot_gpu_ranges(mem_gpu_range *out, size_t cap, uint64_t *gen_out);
uint64_t mem_translate_vertex_va(uint64_t va, UINT size);
const void *mem_cpu_view(uint64_t va, size_t n); /* diagnostics: title VA -> CPU bytes, or NULL */
void mem_sync_placements(void); /* before each submission: refresh placements over remapped memory */
#ifdef __d3d12_h__
/* ABI 11: sorted starts and exclusive ends. The snapshot retains
 * the shim-owned replacement buffers whose BDAs it exposes until the submission fence. */
typedef struct { uint64_t lo, hi, gpu; } mem_va_range;
typedef struct {
    uint32_t count;
    mem_va_range *ranges;
    size_t nrefs;
    ID3D12Resource **refs;
} mem_va_snapshot;
BOOL mem_snapshot_title_va(mem_va_snapshot *snapshot);
void mem_release_title_va(mem_va_snapshot *snapshot);
/* Backend buffer for resource-relative use of title resource `res` (itself
 * unless re-placed over remapped pages) and its backend start shift. */
uint64_t WINAPI VispotD3D12DeviceAddress(void *res);
ID3D12Resource *mem_buffer_backing(void *res, uint64_t *delta, uint64_t *width);
#include "../xg_xs/xg_xs.h"
HRESULT xg_texture_computer(const D3D12_RESOURCE_DESC *desc, VispotXGComputer **out);
BOOL tex_register(ID3D12Device *dev, ID3D12Resource *res, uint64_t va, const D3D12_RESOURCE_DESC *desc, BOOL reserved);
void tex_lock(void);
void tex_unlock(void);
int tex_lock_unless_held(void); /* 1: acquired (release with tex_unlock) */
int tex_lock_is_held(void);      /* this thread holds the texture lock */
BOOL tex_release_placement(ID3D12Resource *res, ULONG refs, BOOL staging);
void mem_release_staged_texture(ID3D12Resource *res);
void tex_watch_mapped(ID3D12Resource *res);
void tex_record_barriers(void **journal, UINT count, const D3D12_RESOURCE_BARRIER *barriers);
void tex_reset_journal(void **journal);
void tex_execute(ID3D12CommandQueue *queue, D3D12_COMMAND_LIST_TYPE type, UINT count,
                 ID3D12CommandList *const *lists, void *const *journals);
void tex_report(void);
void tex_residency_brief(void);
void tex_note_copy(void *res, BOOL written);
void tex_collect(void);
/* Title-memory reclaim (texture_upload.c): restore reclaimed title pages in a
 * range (any thread); GPU imports (memory.c, under tex_lock). */
void tex_reclaim_restore_range(const void *address, uint64_t size);
void tex_before_import(const void *base, uint64_t len);
void tex_note_import(const void *base, uint64_t len);
ID3D12Resource *mem_resource_at(uint64_t va, uint64_t *base);
void mem_desc_to_desktop(D3D12_RESOURCE_DESC *d);
DXGI_FORMAT mem_format_to_desktop(DXGI_FORMAT f);
D3D12_RESOURCE_ALLOCATION_INFO *WINAPI dev_get_alloc_info(D3D12_RESOURCE_ALLOCATION_INFO *ret, void *obj, UINT mask,
                                                         UINT n, const D3D12_RESOURCE_DESC *descs);
D3D12_RESOURCE_ALLOCATION_INFO *WINAPI dev_get_alloc_info1(D3D12_RESOURCE_ALLOCATION_INFO *ret, void *obj, UINT mask,
                                                          UINT n, const D3D12_RESOURCE_DESC *descs,
                                                          D3D12_RESOURCE_ALLOCATION_INFO1 *infos);
HRESULT WINAPI dev_create_committed_resource(void *obj, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS flags,
                                             const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
                                             const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out);
void WINAPI dev_get_copyable_footprints(void *obj, const D3D12_RESOURCE_DESC *desc, UINT first, UINT num, UINT64 base,
                                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows, UINT64 *row_sizes,
                                        UINT64 *total);
/* texture_upload.c residency (see residency.h) */
int tex_residency_on(void);
uint64_t tex_reserved_min(void);
BOOL tex_video_plane_desc(const D3D12_RESOURCE_DESC *desc); /* committed, never reserved */
uint32_t tex_slot_ref(void *res);
void tex_slot_unref(uint32_t serial);
/* descriptors.c */
void desc_init(void *real_device);
HRESULT desc_create_heap(const D3D12_DESCRIPTOR_HEAP_DESC *desc, void **out);
int desc_is_heap(void *obj);
void *desc_backend_heap(void *obj);
void desc_record_graphics_heap(void *list, void *obj);
void desc_create_cbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC *d, uint64_t h, uint64_t title_va);
void desc_create_srv(void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, uint64_t h, uint64_t extra);
void desc_create_uav(void *res, void *ctr, const D3D12_UNORDERED_ACCESS_VIEW_DESC *d, uint64_t h, uint64_t extra);
void desc_create_rtv(void *res, const D3D12_RENDER_TARGET_VIEW_DESC *d, uint64_t h);
void desc_create_dsv(void *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *d, uint64_t h);
void desc_create_sampler(const D3D12_SAMPLER_DESC *d, uint64_t h);
uint64_t desc_resolve_cpu(uint64_t h);
void *desc_resource_of_cpu(uint64_t h);
void *desc_view_resource(uint32_t id);
void desc_for_each_bindable(void (*fn)(void *res, void *ctx), void *ctx);
/* VA span touched by queue page-mapping updates (d3d12_xs.c); not imported as backend heaps. */
extern volatile uint64_t page_view_lo, page_view_hi;
uint32_t desc_format_of_cpu(uint64_t h);
uint32_t desc_raw_texture_index(uint64_t gpu_start, ID3D12Resource *res);
uint32_t desc_raw_view_index(uint64_t gpu_start, uint32_t id);
int desc_rec_id(const void *p, uint32_t *id);
int desc_shader_visible_deltas(uint64_t *out, int max);
BOOL d3d12_bvh_builder_ready(void);
void d3d12_xs_stats(void);
extern volatile LONG64 d3d12_present_count;
ID3D12Resource *mem_texture_at(uint64_t va);
void mem_log_budget(void);
/* Device-memory ledger (memory.c): live backend allocations by kind. */
enum { MEM_RT, MEM_DS, MEM_UAV, MEM_CPU_TEX, MEM_RESERVED_TEX, MEM_TITLE_COMMITTED, MEM_TITLE_HOST, MEM_TILE_POOL,
       MEM_STAGING, MEM_SHIM, MEM_KINDS };
void mem_ledger_add(void *object, int kind, uint64_t bytes);
uint64_t mem_resource_bytes(ID3D12Device *dev, ID3D12Resource *res);
int mem_texture_kind(const D3D12_RESOURCE_DESC *d);
void mem_ledger_committed(void *obj, const D3D12_HEAP_PROPERTIES *hp, void *out);
int mem_device_demand(uint64_t *demand, uint64_t *budget);
ID3D12Resource *mem_materialize_texture(void *device, uint64_t va, const D3D12_RESOURCE_DESC *desc);
void desc_log_views_of(void *res);
/* Xbox list WaitOnMemory (fence.c). */
void memwait_record(void *list, uint64_t va, int cmp, uint64_t ref, int size);
void memwait_before_submit(void *backend_queue, UINT n, void *const *lists);
void memsig_record(void *list, uint64_t va, uint64_t value, unsigned size);
void memsig_after_submit(void *backend_queue, UINT n, void *const *lists);
/* Resources the title has presented (present.c), for target tracing. */
int present_is_source(const void *res);
D3D12_GPU_DESCRIPTOR_HANDLE desc_resolve_gpu(D3D12_GPU_DESCRIPTOR_HANDLE h);
void desc_copy_simple(UINT n, uint64_t dst, uint64_t src);
void desc_copy(UINT ndst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst, const UINT *dsz, UINT nsrc,
               const D3D12_CPU_DESCRIPTOR_HANDLE *src, const UINT *ssz);
void desc_sync(void);
HRESULT WINAPI dev_create_placed_resource_x(void *obj, uint64_t va, const D3D12_RESOURCE_DESC *desc,
                                            UINT state, const D3D12_CLEAR_VALUE *clear,
                                            const GUID *iid, void **out);
#endif
#endif
