/* d3d12_xs.dll shim (MIT OR Apache-2.0), clean-room.
 *
 * D3D12.X -> desktop D3D12 (vkd3d-proton) translation layer.
 *
 * Evidence (analysis/d3d12x-surface.md, analysis/boot-trace.md):
 *  - D3D12XboxCreateDevice(NULL, params*, IID_ID3D12Device11, out) is called once.
 *  - The Xbox device vtable matches desktop ID3D12Device through slot 41
 *    (+0x40 CreateCommandQueue, +0x48 CreateCommandAllocator, +0x80
 *    CreateRootSignature, +0x148 CreateCommandSignature); later slots diverge.
 *  - Command lists record inline through a cursor at +0x18 bounded by +0x28/+0x30
 *    with vtable fallbacks when "full"; lists must therefore be Xbox-layout
 *    objects (vs_xobj.h) whose bounds force the fallback paths.
 *
 * Phase 1 (this file): real vkd3d-proton device wrapped in an Xbox-layout
 * object; desktop-compatible slots forward, Xbox-specific slots trace.
 */
#define COBJMACROS
#include "vispot_shim.h"
#include <d3d12.h>
#include "vs_xobj.h"
#include "d3d12_xs_internal.h"
#include "vkexec.h"
#include "present.h"
#include "pso_stream.h"
#include "native_gfx.h"
#include "pipeline_cache.h"
#include "bvh_builder.h"

/* Struct-returning slots: Xbox titles pass (ret, this, ...); see abi.c. */
VS_FWDSWAP(26) VS_FWDRET8(43)

typedef HRESULT(WINAPI *PFN_CreateDevice)(void *adapter, int fl, const GUID *riid, void **out);
typedef HRESULT(WINAPI *PFN_Serialize)(const void *desc, void **blob, void **err);
typedef HRESULT(WINAPI *PFN_CreateDeserializer)(const void *data, SIZE_T size, const GUID *riid,
                                                void **out);

static HMODULE backend;
static PFN_CreateDevice p_create_device;
static PFN_Serialize p_serialize_versioned;
static PFN_CreateDeserializer p_create_deserializer;

/* Backend ABI is optional. Stock vkd3d-proton must never be asked to
 * compile the Xbox intrinsics or execute a partial builder. */
typedef UINT (WINAPI *PFN_BuilderAbi)(void);
static BOOL builder_backend_ready;
static const GUID builder_root_key = {0x3a8668a1, 0x631f, 0x495a, {0xa2, 0x63, 0x53, 0x3c, 0x45, 0xb2, 0x72, 0xe6}};
static const GUID builder_pso_key = {0xd453baa4, 0xb4c3, 0x42ce, {0xbd, 0xdf, 0x33, 0xad, 0x75, 0x22, 0x50, 0x69}};
static SRWLOCK builder_lock = SRWLOCK_INIT;
static bvh_builder_batch builder_batch;
static ID3D12Device *builder_device;

static BOOL builder_requested(void) {
    char v[4];
    return GetEnvironmentVariableA("VISPOT_BVH_BUILDER", v, sizeof v) == 1 && v[0] == '1';
}

static BOOL builder_in_module(const void *caller) {
    HMODULE from = NULL, builder = GetModuleHandleW(L"XboxBvhBuilder.dll");
    return builder && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, caller, &from) && from == builder;
}

BOOL d3d12_bvh_builder_ready(void) {
    AcquireSRWLockShared(&builder_lock);
    BOOL ready = bvh_builder_ready(&builder_batch);
    ReleaseSRWLockShared(&builder_lock);
    return ready;
}

/* Loads the desktop D3D12 backend (vkd3d-proton's d3d12.dll in the prefix). */
static int load_backend(void) {
    pcache_init(); /* before vkd3d reads its configuration */
    static volatile LONG done;
    if (InterlockedCompareExchange(&done, 1, 0) == 0) {
        backend = LoadLibraryA("d3d12.dll");
        if (backend) {
            p_create_device = (PFN_CreateDevice)(void *)GetProcAddress(backend, "D3D12CreateDevice");
            p_serialize_versioned = (PFN_Serialize)(void *)GetProcAddress(
                backend, "D3D12SerializeVersionedRootSignature");
            p_create_deserializer = (PFN_CreateDeserializer)(void *)GetProcAddress(
                backend, "D3D12CreateRootSignatureDeserializer");
        }
        vs_log("d3d12_xs: backend d3d12.dll %p (CreateDevice=%p)", (void *)backend,
               (void *)p_create_device);
        InterlockedExchange(&done, 2);
    }
    while (done != 2) Sleep(0);
    return p_create_device != NULL;
}

/* Desktop device IIDs answered with the wrapper itself (ID3D12Device .. Device12). */
static const GUID device_iids[] = {
    {0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}}, /* Device */
    {0x77acce80, 0x638e, 0x4e65, {0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e}}, /* Device1 */
    {0x30baa41e, 0xb15b, 0x475c, {0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28}}, /* Device2 */
    {0x81dadc15, 0x2bad, 0x4392, {0x93, 0xc5, 0x10, 0x13, 0x45, 0xc4, 0xaa, 0x98}}, /* Device3 */
    {0xe865df17, 0xa9ee, 0x46f9, {0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5}}, /* Device4 */
    {0x8b4f173b, 0x2fea, 0x4b80, {0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d}}, /* Device5 */
    {0xc70b221b, 0x40e4, 0x4a17, {0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc}}, /* Device6 */
    {0x5c014b53, 0x68a1, 0x4b9b, {0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b}}, /* Device7 */
    {0x9218e6bb, 0xf944, 0x4f7e, {0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3}}, /* Device8 */
    {0x4c80e962, 0xf032, 0x4f60, {0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c}}, /* Device9 */
    {0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}}, /* Device10 */
    {0x5405c344, 0xd457, 0x444e, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}}, /* Device11 */
};

static int is_device_iid(const GUID *iid) {
    for (size_t i = 0; i < sizeof device_iids / sizeof device_iids[0]; i++)
        if (IsEqualGUID(iid, &device_iids[i])) return 1;
    return 0;
}

typedef HRESULT(WINAPI *PFN_QI)(void *self, const GUID *iid, void **out);
typedef ULONG(WINAPI *PFN_Release)(void *self);

static HRESULT WINAPI dev_query_interface(void *obj, const GUID *iid, void **out) {
    void *real = vs_real(obj);
    void **rv = *(void ***)real;
    void *res = NULL;
    HRESULT hr = ((PFN_QI)rv[0])(real, iid, &res);
    char g[40];
    vs_fmt_guid_ext(iid, g, sizeof g);
    if (SUCCEEDED(hr) && is_device_iid(iid)) {
        ((PFN_Release)(*(void ***)res)[2])(res);
        InterlockedIncrement(&vs_meta(obj)->refs);
        *out = obj;
        VS_INFO("d3d12_xs: device QI {%s} -> Xbox wrapper", g);
        return S_OK;
    }
    vs_log("d3d12_xs: device QI {%s} -> %#lx (real object %p)", g, (unsigned long)hr, res);
    *out = res;
    return hr;
}

/* ---- Command queues and lists ---------------------------------------------- */

/* Desktop ID3D12CommandQueue ends at slot 18 (GetDesc); Xbox adds slots
 * (+0xb8/+0xc0/+0x100 observed) which trace. */
#define QUEUE_FORWARD_SLOTS 19
/* Desktop ID3D12GraphicsCommandList8 ends at slot 81 (OMSetFrontAndBackStencilRef). */
/* Xbox command lists record inline at cursor +0x18 bounded by +0x28/+0x30, with
 * per-root-parameter headers at +0x344 and state copies up to ~+0x564. A zeroed
 * body makes cursor == bound == 0, so every inline writer takes its vtable
 * fallback. Body is generous so stray field writes stay inside our allocation. */
#define LIST_BODY 0x4000

typedef struct {
    D3D12_INDEX_BUFFER_VIEW ib;
    D3D12_VERTEX_BUFFER_VIEW vb_title, vb_backend;
    BOOL rectlist;
    int native_slot;
    uint32_t native_serial;
    ID3D12PipelineState *slot86;
    uint64_t slot86_id;  /* shader-bytes hash of the bound slot-86 PSO (run-stable) */
    void *rt0, *ds;      /* bound RTV 0 / DSV resources (VISPOT_DRAW_FP) */
    UINT num_rtvs;
    DXGI_FORMAT rtv[8], dsv;
    ID3D12PipelineState *native_bound;
    D3D12_VIEWPORT vp0;  /* first viewport / scissor (VISPOT_UI_PROBE) */
    D3D12_RECT sc0;
    UINT nvp, nsc;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    void *alloc;         /* wrapped command allocator of the open list (slot 148) */
    uint32_t ph_serial;  /* bound placeholder PSO serial (GPU crumbs' skipped records) */
    bvh_builder_pso builder;
} list_draw_state;

/* Keep shim state after the Xbox-visible command-list body. */
static list_draw_state *draw_state(void *list) {
    return (list_draw_state *)((char *)list + sizeof(void *) + LIST_BODY);
}

static void WINAPI list_set_descriptor_heaps(void *, UINT, void *const *);
static void WINAPI list_draw(void *, UINT, UINT, UINT, UINT);
static void WINAPI list_draw_indexed(void *, UINT, UINT, UINT, INT, UINT);
static void WINAPI list_dispatch(void *, UINT, UINT, UINT);
#define XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_L2 105 /* d3d12_xs.h: DISPATCH + direct D3D12XBOX_DISPATCH_FLAGS */
#define XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS 0x20u
#define XBOX_DISPATCH_FLAG_ENABLE_ORDERED_APPEND 0x8u
#define XBOX_DISPATCH_FLAG_W32 0x8000u
static void WINAPI list_dispatch_mesh(void *, UINT, UINT, UINT);
#define LIST_FLAG_UNTRANSLATED_PSO 1ull
#define LIST_FLAG_GRAPHICS_PSO 4ull
#define LIST_FLAG_PRESENT_RT 8ull /* a render target is a presented image (tracing) */
#define LIST_FLAG_NATIVE57 16ull  /* a slot-57 native graphics PSO is bound (resolved per draw) */
#define LIST_FLAG_RDNA2_PSO 2ull /* translated compute PSO (vkexec.c); dispatches run it */
#define LIST_FLAG_PENDING_PSO 32ull /* bound graphics PSO still compiling on a worker */
/* Placeholder PSO kinds (low byte of the placeholder's flags; 57/67 = native slots). */
enum { PH_KIND_GRAPHICS = 1, PH_KIND_COMPUTE = 2, PH_KIND_COMPUTE_X = 62, PH_KIND_BVH_BUILDER = 63, PH_KIND_STREAM = 86, PH_KIND_MESH = 87 };
/* Work statistics by kind (d3d12_xs_stats, every 600 presents). */
enum { ST_DRAW57, ST_DRAW57_SKIP, ST_DRAW86, ST_DRAW86_SKIP, ST_DRAW_BACKEND, ST_DRAW_PH_STREAM, ST_DRAW_PH_MESH,
       ST_DRAW_PH_OTHER, ST_DISP_RDNA2, ST_DISP_RDNA2_SKIP, ST_DISP_BACKEND, ST_DISP_PH67, ST_DISP_PH_OTHER,
       ST_IND, ST_IND_SKIP, ST_IND_MESH, ST_PENDING_DRAW, ST_PENDING_IND, ST_PENDING_BIND, ST_N };
static volatile LONG st[ST_N];
static char stream_why[8192][120]; /* slot-86 placeholder reasons by serial */
static void WINAPI list_set_pso(void *, void *);
static void WINAPI list_execute_indirect(void *, void *, UINT, void *, UINT64, void *, UINT64);
static void WINAPI list_om_set_render_targets(void *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE *);
static void WINAPI list_clear_dsv(void *, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT,
                                  const D3D12_RECT *);
static void WINAPI list_clear_rtv(void *, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT *, UINT, const D3D12_RECT *);
static void WINAPI list_clear_uav_uint(void *, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                       ID3D12Resource *, const UINT *, UINT, const D3D12_RECT *);
static void WINAPI list_clear_uav_float(void *, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                        ID3D12Resource *, const FLOAT *, UINT, const D3D12_RECT *);

static const char *list_type_name(int type) {
    switch (type) {
    case 0: return "ID3D12GraphicsCommandListX(direct)";
    case 1: return "ID3D12GraphicsCommandListX(bundle)";
    case 2: return "ID3D12GraphicsCommandListX(compute)";
    case 3: return "ID3D12GraphicsCommandListX(copy)";
    default: return "ID3D12GraphicsCommandListX";
    }
}

/* Wrapped lists are recognised by their vtable pointing into our own metadata. */
static int is_xlist(void *obj) {
    if (!obj) return 0;
    vs_xmeta *m = vs_meta(obj);
    return *(void ***)obj == m->slots && m->user == (void *)list_type_name;
}

static void WINAPI queue_execute(void *obj, UINT n, void *const *lists) {
    ID3D12CommandQueue *real = vs_real(obj);
    mem_sync_placements(); /* placements over pages the title remapped since */
    desc_sync(); /* title-written descriptor records -> backend shadow heaps */
    vkx_raw_trace_submit();
    ID3D12CommandList *stack[128];
    ID3D12CommandList **unwrapped = n <= 64 ? stack : HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n * 2 * sizeof(void *));
    if (!unwrapped) return;
    void **journals = (void **)(unwrapped + n);
    for (UINT i = 0; i < n; i++) {
        BOOL wrapped = is_xlist(lists[i]);
        unwrapped[i] = wrapped ? vs_real(lists[i]) : lists[i];
        journals[i] = wrapped ? vs_meta(lists[i])->texture_ops : NULL;
        if (wrapped && !vkx_list_submit(lists[i])) {
            for (UINT j = 0; j < i; j++)
                if (is_xlist(lists[j])) vkx_list_cancel_submit(lists[j]);
            if (unwrapped != stack) HeapFree(GetProcessHeap(), 0, unwrapped);
            vs_log("d3d12_xs: builder submission dropped before execution: title VA map unavailable");
            return;
        }
    }
    D3D12_COMMAND_QUEUE_DESC desc;
    real->lpVtbl->GetDesc(real, &desc);
    memwait_before_submit(real, n, lists); /* Xbox WaitOnMemory (slots 73/74) */
    tex_execute(real, desc.Type, n, unwrapped, journals);
    vkx_track_submission(obj, n, lists);
    memsig_after_submit(real, n, lists); /* fences for the values those waits read */
    cpuw_submit(real, n, lists); /* GPU-ordered writes into CPU memory (fence.c) */
    if (unwrapped != stack) HeapFree(GetProcessHeap(), 0, unwrapped);
}

/* Xbox ID3D12CommandQueue layout (title evidence): slot 10 ExecuteCommandLists,
 * 16 Signal(fence, value), 18 GetTimestampFrequency(&u64). Two Xbox-only methods
 * sit at 11/12, so desktop 11..18 (SetMarker..GetDesc) are Xbox 13..20. */
#define QSLOT(x) ((void **)*(void ***)vs_real(q))[x]
static void q_first(const char *what, void *q, uint64_t a, uint64_t b) {
    vs_log("d3d12_xs: queue %p %s first call (%#llx, %#llx)", q, what, (unsigned long long)a, (unsigned long long)b);
}
#define Q_ONCE(what, a, b) do { static volatile LONG o; if (!InterlockedExchange(&o, 1)) q_first(what, q, (uint64_t)(a), (uint64_t)(b)); } while (0)
static uint64_t WINAPI queue_x11(void *q, uint64_t a, uint64_t b) { Q_ONCE("Xbox slot 11 (UNIMPL)", a, b); return 0; }
static uint64_t WINAPI queue_x12(void *q, uint64_t a, uint64_t b) { Q_ONCE("Xbox slot 12 (UNIMPL)", a, b); return 0; }
static void WINAPI queue_set_marker(void *q, UINT m, const void *d, UINT n) {
    ((void(WINAPI *)(void *, UINT, const void *, UINT))QSLOT(11))(vs_real(q), m, d, n);
}
static void WINAPI queue_begin_event(void *q, UINT m, const void *d, UINT n) {
    ((void(WINAPI *)(void *, UINT, const void *, UINT))QSLOT(12))(vs_real(q), m, d, n);
}
static void WINAPI queue_end_event(void *q) { ((void(WINAPI *)(void *))QSLOT(13))(vs_real(q)); }
static HRESULT WINAPI queue_timestamp_freq(void *q, UINT64 *f) {
    HRESULT hr = ((HRESULT(WINAPI *)(void *, UINT64 *))QSLOT(16))(vs_real(q), f);
    Q_ONCE("GetTimestampFrequency(18)", hr, f ? *f : 0);
    return hr;
}
static HRESULT WINAPI queue_clock_calibration(void *q, UINT64 *g, UINT64 *c) {
    return ((HRESULT(WINAPI *)(void *, UINT64 *, UINT64 *))QSLOT(17))(vs_real(q), g, c);
}
/* GetDesc (20): title ABI ret = f(ret*, this). */
static D3D12_COMMAND_QUEUE_DESC *WINAPI queue_get_desc(D3D12_COMMAND_QUEUE_DESC *ret, void *q) {
    return ((D3D12_COMMAND_QUEUE_DESC * (WINAPI *)(void *, D3D12_COMMAND_QUEUE_DESC *))QSLOT(18))(vs_real(q), ret);
}

static HRESULT WINAPI queue_signal(void *q, void *f, UINT64 v) {
    void *r = vs_real(q);
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 6) vs_log("d3d12_xs: queue %p Signal(fence %p, %llu)", q, f, (unsigned long long)v);
    return ((HRESULT(WINAPI *)(void *, void *, UINT64))(*(void ***)r)[14])(r, fence_unwrap(f), v);
}
static HRESULT WINAPI queue_wait(void *q, void *f, UINT64 v) {
    void *r = vs_real(q);
    return ((HRESULT(WINAPI *)(void *, void *, UINT64))(*(void ***)r)[15])(r, fence_unwrap(f), v);
}

/* Queue +0xf8 (Xbox slot 31): GPU page-mapping update. Title evidence
 * (FUN_140f2c470): after mapping its streaming pool's CPU view with
 * XMemMapPhysicalPagesScatter it calls (count, records, pool, poolPages, 0).
 * The pool VA and its page count match the registration at device +0x250.
 * The destination is also CPU-visible (e.g. Bink writes into placed
 * textures there). Alias its 64 KiB pages to the pool's physical pages. */
enum { PAGE_MAP_CONSECUTIVE, PAGE_MAP_REPEAT, PAGE_MAP_UNMAP, PAGE_MAP_SKIP };
typedef struct { uint32_t kind, first, count; } page_map_range;
typedef struct { uint64_t va; uint32_t nranges, pad; const page_map_range *ranges; } page_map_record;
_Static_assert(sizeof(page_map_range) == 12 && sizeof(page_map_record) == 24, "Xbox page mapping ABI");
volatile uint64_t page_view_lo = UINT64_MAX, page_view_hi;
static HRESULT WINAPI queue_update_page_mappings(void *q, UINT count, const page_map_record *recs, uint8_t *pool,
                                                 UINT pool_pages, UINT flags) {
    static volatile LONG calls, failures;
    HMODULE xmem = GetModuleHandleA("xmem.dll");
    BOOL (WINAPI *alias)(void *, const void *, uint64_t) =
        xmem ? (void *)GetProcAddress(xmem, "VispotXMemAliasPages") : NULL;
    if (!alias) return E_NOTIMPL;

    const uint64_t page_size = 0x10000;
    if (count && !recs) return E_INVALIDARG;
    for (UINT i = 0; i < count; i++) {
        uint64_t va = recs[i].va;
        if (va % page_size || (recs[i].nranges && !recs[i].ranges)) return E_INVALIDARG;
        for (UINT k = 0; k < recs[i].nranges; k++) {
            const page_map_range *r = &recs[i].ranges[k];
            uint64_t size = r->count * page_size;
            if (r->kind > PAGE_MAP_SKIP || size > UINT64_MAX - va) return E_INVALIDARG;
            if (r->count && r->kind <= PAGE_MAP_REPEAT) {
                UINT pages = r->kind == PAGE_MAP_REPEAT ? 1 : r->count;
                if (!pool || (uintptr_t)pool % page_size || r->first >= pool_pages || pages > pool_pages - r->first ||
                    (r->first + (uint64_t)pages) * page_size > UINTPTR_MAX - (uintptr_t)pool)
                    return E_INVALIDARG;
            }
            va += size;
        }
    }

    uint64_t mapped = 0, repeated = 0, unmapped = 0, skipped = 0;
    HRESULT result = S_OK;
    for (UINT i = 0; i < count; i++) {
        uint8_t *va = (uint8_t *)(uintptr_t)recs[i].va;
        if (recs[i].va < page_view_lo) {
            /* Whole reservation containing the view, so later imports see it immediately. */
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery(va, &mbi, sizeof mbi) && mbi.AllocationBase) {
                uint64_t lo = (uint64_t)(uintptr_t)mbi.AllocationBase;
                if (lo < page_view_lo) page_view_lo = lo;
            } else page_view_lo = recs[i].va;
        }
        for (UINT k = 0; k < recs[i].nranges; k++) {
            const page_map_range *r = &recs[i].ranges[k];
            if (!r->count) continue;
            BOOL ok = TRUE;
            switch (r->kind) {
            case PAGE_MAP_CONSECUTIVE:
                ok = alias(va, pool + r->first * page_size, r->count);
                if (ok) mapped += r->count;
                break;
            case PAGE_MAP_REPEAT:
                for (UINT j = 0; j < r->count; j++) {
                    if (!alias(va + j * page_size, pool + r->first * page_size, 1)) {
                        ok = FALSE;
                        break;
                    }
                    ++repeated;
                }
                break;
            case PAGE_MAP_UNMAP:
                ok = alias(va, NULL, r->count);
                if (ok) unmapped += r->count;
                break;
            case PAGE_MAP_SKIP:
                skipped += r->count;
                break;
            }
            if (!ok) {
                result = E_FAIL;
                VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: page mapping at %p x%u failed (kind %u)",
                                    va, r->count, r->kind);
            }
            va += r->count * page_size;
        }
        if ((uint64_t)(uintptr_t)va > page_view_hi) page_view_hi = (uint64_t)(uintptr_t)va;
    }
    LONG n = InterlockedIncrement(&calls);
    if (vs_should_log(n))
        vs_log("d3d12_xs: queue page mappings #%ld: %u records, %llu consecutive, %llu repeated, %llu unmapped, %llu skipped"
               " (pool %p, %u pages, flags %#x)", n, count, (unsigned long long)mapped, (unsigned long long)repeated,
               (unsigned long long)unmapped, (unsigned long long)skipped, (void *)pool, pool_pages, flags);
    (void)q;
    return result;
}

static ULONG WINAPI queue_release(void *obj) {
    ULONG refs = ID3D12CommandQueue_Release((ID3D12CommandQueue *)vs_real(obj));
    if (!refs) vkx_release_queue(obj);
    return refs;
}

static void *wrap_queue(void *real) {
    void *q = vs_xobj_new("d3d12_xs.dll", "ID3D12CommandQueueX", real, QUEUE_FORWARD_SLOTS, 0x1000);
    if (q) {
        void **s = vs_meta(q)->slots;
        s[2] = (void *)queue_release;
        s[10] = (void *)queue_execute;
        s[11] = (void *)queue_x11;
        s[12] = (void *)queue_x12;
        s[13] = (void *)queue_set_marker;
        s[14] = (void *)queue_begin_event;
        s[15] = (void *)queue_end_event;
        s[16] = (void *)queue_signal;
        s[17] = (void *)queue_wait;
        s[18] = (void *)queue_timestamp_freq;
        s[19] = (void *)queue_clock_calibration;
        s[20] = (void *)queue_get_desc;
        s[31] = (void *)queue_update_page_mappings;
        present_queue_slots(s);
    }
    return q;
}

/* Xbox ID3D12CommandAllocator: desktop slots 0..8 plus slot 9, called right
 * after creation as alloc->f(callback, ctx). The callback allocates title memory
 * for command buffers (Xbox command memory lives in title memory). The backend
 * manages its own command memory, so the callback is recorded only. */
static char alloc_tag;
static int is_xalloc(void *obj) {
    if (!obj) return 0;
    vs_xmeta *m = vs_meta(obj);
    return *(void ***)obj == m->slots && m->user == (void *)&alloc_tag;
}
static void *unwrap_alloc(void *a) { return is_xalloc(a) ? vs_real(a) : a; }
static HRESULT WINAPI alloc_set_memory_callback(void *a, void *fn, void *ctx) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) == 1)
        vs_log("d3d12_xs: CommandAllocatorX[9] memory callback %p ctx %p recorded (backend owns command memory)", fn, ctx);
    return S_OK;
}
/* AllocateFromCommandAllocatorX memory (list slot 148): per-allocator bump
 * arena over committed title-visible chunks. On Xbox the returned pointer is
 * both the CPU write address and the GPU VA (XboxBvhBuilder.dll writes its
 * per-dispatch constants there and binds the address), so the chunks are
 * plain committed memory that mem_translate_va imports on first GPU use.
 * D3D12 resets an allocator only after the GPU finished its lists, so Reset
 * rewinds the arena; chunks stay mapped (and imported) for reuse. */
#define CMD_ARENA_CHUNK (2u << 20)
typedef struct cmd_chunk {
    struct cmd_chunk *next;
    uint8_t *base;
    size_t size;
} cmd_chunk;
typedef struct {
    cmd_chunk *head, *cur; /* cur: chunk being filled (NULL: none yet) */
    size_t used;           /* bytes used in cur */
} cmd_arena;
/* Kept in the wrapper metadata, never in the object body the title may touch. */
static cmd_arena *alloc_arena(void *a) { return vs_meta(a)->aux; }
static void *cmd_arena_alloc(cmd_arena *ar, size_t size, size_t align) {
    if (!align || (align & (align - 1))) align = 16;
    if (align > 65536) align = 65536;
    for (cmd_chunk *c = ar->cur ? ar->cur : ar->head; c; c = c->next) {
        size_t off = c == ar->cur ? (ar->used + align - 1) & ~(align - 1) : 0;
        if (off <= c->size && size <= c->size - off) {
            ar->cur = c;
            ar->used = off + size;
            return c->base + off;
        }
    }
    size_t bytes = size > CMD_ARENA_CHUNK ? (size + 0xffff) & ~(size_t)0xffff : CMD_ARENA_CHUNK;
    cmd_chunk *c = HeapAlloc(GetProcessHeap(), 0, sizeof *c);
    uint8_t *base = c ? VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
    if (!base) {
        if (c) HeapFree(GetProcessHeap(), 0, c);
        vs_log("d3d12_xs: AllocateFromCommandAllocatorX: out of memory for %#zx bytes", size);
        return NULL;
    }
    *c = (cmd_chunk){NULL, base, bytes};
    if (ar->cur) { c->next = ar->cur->next; ar->cur->next = c; }
    else { c->next = ar->head; ar->head = c; }
    ar->cur = c;
    ar->used = size;
    static volatile LONG64 total;
    static volatile LONG chunks;
    LONG64 t = InterlockedAdd64(&total, (LONG64)bytes);
    LONG k = InterlockedIncrement(&chunks);
    if (vs_should_log(k))
        vs_log("d3d12_xs: AllocateFromCommandAllocatorX chunk #%ld %p+%#zx (%.1f MiB in all)", (long)k, (void *)base,
               bytes, t / 1048576.0);
    return base;
}
static HRESULT WINAPI alloc_reset(void *a) {
    void *real = vs_real(a);
    HRESULT hr = ((HRESULT(WINAPI *)(void *))(*(void ***)real)[8])(real);
    if (SUCCEEDED(hr)) {
        cmd_arena *ar = alloc_arena(a);
        if (ar) { ar->cur = NULL; ar->used = 0; }
    }
    return hr;
}
static void *wrap_alloc(void *real) {
    void *a = vs_xobj_new("d3d12_xs.dll", "ID3D12CommandAllocatorX", real, 9, 0x1000);
    if (a) {
        vs_meta(a)->user = (void *)&alloc_tag;
        vs_meta(a)->slots[8] = (void *)alloc_reset;
        vs_meta(a)->slots[9] = (void *)alloc_set_memory_callback;
        vs_meta(a)->aux = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(cmd_arena));
    }
    return a;
}
typedef HRESULT(WINAPI *PFN_CreateAlloc)(void *dev, int type, const GUID *iid, void **out);
static HRESULT WINAPI dev_create_allocator(void *obj, int type, const GUID *iid, void **out) {
    void *real = vs_real(obj), *a = NULL;
    HRESULT hr = ((PFN_CreateAlloc)(*(void ***)real)[9])(real, type, iid, &a);
    if (FAILED(hr) || !out) { if (out) *out = NULL; return hr; }
    *out = wrap_alloc(a);
    return *out ? S_OK : E_OUTOFMEMORY;
}

static const GUID gfx_root_generation_key = {0xddbb9eeb, 0x43ea, 0x46c2, {0xb3, 0xaf, 0x9a, 0x6a, 0x7b, 0xbc, 0x28, 0xf1}};

static UINT builder_root_index(const void *blob, SIZE_T len) {
    ID3D12RootSignatureDeserializer *d = NULL;
    if (!p_create_deserializer || FAILED(p_create_deserializer(blob, len, &IID_ID3D12RootSignatureDeserializer,
                                                              (void **)&d))) return 0;
    const D3D12_ROOT_SIGNATURE_DESC *r = ID3D12RootSignatureDeserializer_GetRootSignatureDesc(d);
    UINT index = 0;
    if (r && r->NumParameters >= 2) {
        const D3D12_ROOT_PARAMETER *p = &r->pParameters[r->NumParameters - 2];
        const D3D12_ROOT_PARAMETER *limit = p + 1;
        if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV && p->ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
            p->Descriptor.RegisterSpace == BVH_BUILDER_SPACE && p->Descriptor.ShaderRegister == BVH_BUILDER_REGISTER &&
            limit->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
            limit->ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
            limit->Constants.RegisterSpace == BVH_THREAD_LIMIT_SPACE &&
            limit->Constants.ShaderRegister == BVH_THREAD_LIMIT_REGISTER &&
            limit->Constants.Num32BitValues == BVH_THREAD_LIMIT_WORDS)
            index = r->NumParameters - 1;
    }
    ID3D12RootSignatureDeserializer_Release(d);
    return index;
}

/* Device slot 16: CreateRootSignature. The title derives root signatures from
 * each shader's PRIV chunk; a failure discards the whole graphics program. */
static HRESULT WINAPI dev_create_root_signature(void *obj, UINT mask, const void *blob, SIZE_T len, const GUID *iid,
                                                void **out) {
    HRESULT hr = ID3D12Device_CreateRootSignature((ID3D12Device *)vs_real(obj), 0, blob, len, iid, out);
    if (SUCCEEDED(hr) && out && *out && blob && len <= UINT32_MAX) {
        ID3D12RootSignature *root = *out;
        UINT builder_root = builder_requested() ? builder_root_index(blob, len) : 0;
        if (builder_root) ID3D12RootSignature_SetPrivateData(root, &builder_root_key, sizeof builder_root, &builder_root);
        static volatile LONG64 next_generation;
        const uint64_t generation = InterlockedIncrement64(&next_generation);
        if (SUCCEEDED(ID3D12RootSignature_SetPrivateData(root, &pso_root_blob_key, (UINT)len, blob)))
            ID3D12RootSignature_SetPrivateData(root, &gfx_root_generation_key, sizeof generation, &generation);
    }
    static volatile LONG n, bad;
    LONG k = InterlockedIncrement(&n);
    if (FAILED(hr)) {
        LONG b = InterlockedIncrement(&bad);
        if (vs_should_log(b))
            vs_log("d3d12_xs: CreateRootSignature(%zu B, magic %.4s) failed %#lx [%ld of %ld failed]", (size_t)len,
                   blob && len >= 4 ? (const char *)blob : "?", (unsigned long)hr, b, k);
    } else if (vs_should_log(k)) {
        vs_log("d3d12_xs: CreateRootSignature #%ld ok (%zu B)", k, (size_t)len);
    }
    return hr;
}

static HRESULT WINAPI dev_create_fence(void *obj, UINT64 init, D3D12_FENCE_FLAGS flags, const GUID *iid, void **out) {
    ID3D12Fence *f = NULL;
    HRESULT hr = ID3D12Device_CreateFence((ID3D12Device *)vs_real(obj), init, flags, &IID_ID3D12Fence, (void **)&f);
    if (FAILED(hr) && (flags & D3D12_FENCE_FLAG_SHARED)) {
        /* Xbox titles ask for SHARED fences (title 0x141d0b2b0) with no
         * cross-process use; a backend refusal must not fail renderer init. */
        HRESULT first = hr;
        hr = ID3D12Device_CreateFence((ID3D12Device *)vs_real(obj), init, flags & ~D3D12_FENCE_FLAG_SHARED,
                                      &IID_ID3D12Fence, (void **)&f);
        vs_log("d3d12_xs: CreateFence(flags=%#x) -> %#lx; retried unshared -> %#lx", flags, (unsigned long)first,
               (unsigned long)hr);
    }
    if (FAILED(hr) || !out) {
        vs_log("d3d12_xs: CreateFence(init=%llu, flags=%#x) failed %#lx", (unsigned long long)init, flags,
               (unsigned long)hr);
        if (out) *out = NULL;
        return hr;
    }
    *out = fence_wrap(f);
    return S_OK;
}

static void WINAPI list_set_pso(void *obj, void *pso);
static void disable_inline_recording(void *obj) {
    char *body = obj;
    *(uint64_t *)(body + 0x18) = 0;
    *(uint64_t *)(body + 0x28) = 0;
    *(uint64_t *)(body + 0x30) = 0;
}

/* List slot 10: Reset(allocator, initialPSO). The initial PSO goes through
 * list_set_pso so placeholder/translated pipelines never reach the backend. */
static HRESULT WINAPI list_reset(void *obj, void *alloc, void *pso) {
    void *real = vs_real(obj);
    HRESULT hr = ((HRESULT(WINAPI *)(void *, void *, void *))(*(void ***)real)[10])(real, unwrap_alloc(alloc), NULL);
    cpuw_reset(obj);
    if (FAILED(hr)) return hr;
    tex_reset_journal(&vs_meta(obj)->texture_ops);
    disable_inline_recording(obj);
    vkx_graphics_reset(obj);
    vkx_list_clear_pipelines(obj, FALSE);
    *draw_state(obj) = (list_draw_state){0};
    draw_state(obj)->alloc = is_xalloc(alloc) ? alloc : NULL;
    vs_meta(obj)->flags &= ~(LIST_FLAG_GRAPHICS_PSO | LIST_FLAG_NATIVE57 | LIST_FLAG_PRESENT_RT);
    vs_meta(obj)->flags &= ~(LIST_FLAG_RDNA2_PSO | LIST_FLAG_UNTRANSLATED_PSO);
    if (pso) list_set_pso(obj, pso);
    return hr;
}

/* ---- Xbox ID3D12GraphicsCommandList layout (analysis/d3d12x-command-list.md) ----
 * 0..25 as desktop; Xbox inserts four methods before ResourceBarrier, so Xbox
 * 30..54 = desktop 26..50; ExecuteIndirect is 61 (desktop 59); 70 OMSetDepthBounds
 * (62), 126 RSSetShadingRate (77). Everything else is a logged stub until its
 * call site is identified. */
#define XL_SHIFT_FIRST 32
#define XL_SHIFT_LAST 54
#define XL_SHIFT 4

static void xl_once(const char *what, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    vs_log("d3d12_xs: list %s (%#llx, %#llx, %#llx, %#llx)", what, (unsigned long long)a, (unsigned long long)b,
           (unsigned long long)c, (unsigned long long)d);
}
#define XL_ONCE(what, a, b, c, d) do { static volatile LONG o; if (InterlockedIncrement(&o) <= 2) \
    xl_once(what, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d)); } while (0)

/* Slot 71: Write32BitValueBottomOfPipeX(va, value, flush, flags) - frame progress
 * markers the CPU polls. GPU-visible destinations get an ordered desktop
 * WriteBufferImmediate (MARKER_OUT); CPU-only memory is written at record time. */
static void WINAPI list_write32_bop(void *obj, uint64_t va, UINT value, UINT flush, UINT flags) {
    memsig_record(obj, va, value, 4); /* a later WaitOnMemory may read it (fence.c) */
    uint64_t gva = mem_translate_va(va);
    if (gva != va) {
        XL_ONCE("Write32BitValueBottomOfPipeX[71] (GPU)", va, value, flush, flags);
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER prm = {gva, value};
        D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        ID3D12GraphicsCommandList2_WriteBufferImmediate((ID3D12GraphicsCommandList2 *)vs_real(obj), 1, &prm, &mode);
        return;
    }
    XL_ONCE("Write32BitValueBottomOfPipeX[71] (CPU memory, applied on completion)", va, value, flush, flags);
    cpuw_record(obj, va, value, 4);
}
/* Slot 72: Write64BitValueBottomOfPipeX(Destination, Value, D3D12XBOX_FLUSH,
 * D3D12XBOX_WRITE_VALUE_BOP_FLAGS) (official d3d12_xs.h order). Flags NONE (0)
 * writes Value; GPU_TIMESTAMP (1) writes the GPU clock and SYSTEM_TIMESTAMP
 * (2) the system clock. Until 2026-11-28 every call wrote a CPU timestamp,
 * which turned the title's 64-bit progress values into huge numbers that
 * satisfy any later WaitOnMemory (>=) at once. Timestamps are ticks of the
 * queue timestamp frequency (1 GHz in the backend); the system clock is QPC. */
static void WINAPI list_write64_bop(void *obj, uint64_t va, uint64_t value, UINT flush, UINT flags) {
    static volatile LONG kinds[4];
    LONG n = InterlockedIncrement(&kinds[flags & 3]);
    if (vs_should_log(n) && n <= 4)
        vs_log("d3d12_xs: list Write64BitValueBottomOfPipeX[72] #%ld flags %u (va %#llx, value %#llx, flush %#x)", n,
               flags, (unsigned long long)va, (unsigned long long)value, flush);
    uint64_t v = value;
    if (!(flags & 3)) memsig_record(obj, va, value, 8); /* values, not timestamps */
    if (flags & 3) {
        LARGE_INTEGER c, f;
        QueryPerformanceCounter(&c);
        if (flags & 1) {
            QueryPerformanceFrequency(&f);
            v = (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
        } else {
            v = (uint64_t)c.QuadPart;
        }
    }
    uint64_t gva = mem_translate_va(va);
    if (gva != va) {
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p[2] = {{gva, (UINT)v}, {gva + 4, (UINT)(v >> 32)}};
        D3D12_WRITEBUFFERIMMEDIATE_MODE m[2] = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
        ID3D12GraphicsCommandList2_WriteBufferImmediate((ID3D12GraphicsCommandList2 *)vs_real(obj), 2, p, m);
    } else {
        cpuw_record(obj, va, v, 8);
    }
}
/* Slots 73/74: WaitOnMemory32/64(va, comparison, reference, flags), observed
 * as (va, 7, value, 1) = "wait until *va >= value" (D3D12 comparison codes).
 * Until 2026-11-27 slot 74 was misread as a 64-bit write, which clobbered the
 * title's progress counters and released dependent work early. See fence.c
 * memwait_*; source of the reading: analysis/victory-reference.md D1.1,
 * consistent with every logged call (comparison argument always 7). */
static void WINAPI list_wait64(void *obj, uint64_t va, UINT cmp, uint64_t ref, UINT flags) {
    XL_ONCE("WaitOnMemory64X[74]", va, cmp, ref, flags);
    memwait_record(obj, va, (int)cmp, ref, 8);
}
static void WINAPI list_wait32(void *obj, uint64_t va, UINT cmp, uint64_t ref, UINT flags) {
    XL_ONCE("WaitOnMemory32X[73]", va, cmp, ref, flags);
    memwait_record(obj, va, (int)cmp, ref, 4);
}
/* Slots 131/132: GFX10 cache control (GCR_CNTL-like words, base, range). The
 * backend tracks hazards through barriers; 131 also appears mid-list, so it
 * becomes a global UAV barrier there. */
/* Slots 131/132: SyncTopOfPipeX / SyncBottomOfPipeX(D3D12XBOX_SYNC_FLAGS,
 * D3D12XBOX_SYNC_CONTROL_FLAGS, base, size) (official d3d12_xs.h order). The
 * title uses them as its in-order execution/memory barriers: 132 with
 * VS/PS/CS partial flushes (0x200000/0x400000/0x100000), 131 with K/GL0/GL1/GL2
 * invalidations and GL2 writeback. Desktop D3D12 has no implicit ordering
 * between dispatches/draws, so each becomes a full global barrier: every
 * earlier write is complete and visible to every later access. Flags that do
 * no flush or invalidate are ignored. Opt-in with VISPOT_SYNC_X=1: in
 * 2026-11-28 boots it made the intermittent black UI more frequent (about 2
 * good of 9 against 2 of 2 without), so the default stays 131: UAV barrier,
 * 132: no-op until the ordering it exposes is understood. */
#define XSYNC_FLUSH_OR_INVALIDATE 0x7ffffffeu /* everything but ICACHE-only bit 0 */
static int sync_x_enabled(void) {
    static int on = -1;
    if (on < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_SYNC_X", v, sizeof v);
        on = n == 1 && v[0] == '1';
    }
    return on;
}
static void full_global_barrier(void *obj) {
    static const D3D12_GLOBAL_BARRIER g = {
        .SyncBefore = D3D12_BARRIER_SYNC_ALL, .SyncAfter = D3D12_BARRIER_SYNC_ALL,
        .AccessBefore = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                        D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_COPY_DEST |
                        D3D12_BARRIER_ACCESS_RESOLVE_DEST | D3D12_BARRIER_ACCESS_STREAM_OUTPUT,
        .AccessAfter = D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER |
                       D3D12_BARRIER_ACCESS_INDEX_BUFFER | D3D12_BARRIER_ACCESS_RENDER_TARGET |
                       D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE |
                       D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE |
                       D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT | D3D12_BARRIER_ACCESS_COPY_DEST |
                       D3D12_BARRIER_ACCESS_COPY_SOURCE,
    };
    const D3D12_BARRIER_GROUP group = {.Type = D3D12_BARRIER_TYPE_GLOBAL, .NumBarriers = 1, .pGlobalBarriers = &g};
    /* The backend list implements the latest interface in one vtable. */
    ID3D12GraphicsCommandList7_Barrier((ID3D12GraphicsCommandList7 *)vs_real(obj), 1, &group);
}
static void WINAPI list_cache_131(void *obj, UINT flags, UINT ctl, uint64_t base, uint64_t range) {
    XL_ONCE("SyncTopOfPipeX[131]", flags, ctl, base, range);
    if (!sync_x_enabled()) {
        D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
        ID3D12GraphicsCommandList_ResourceBarrier((ID3D12GraphicsCommandList *)vs_real(obj), 1, &b);
        return;
    }
    if (flags & XSYNC_FLUSH_OR_INVALIDATE) full_global_barrier(obj);
}
static void WINAPI list_cache_132(void *obj, UINT flags, UINT ctl, uint64_t base, uint64_t range) {
    XL_ONCE("SyncBottomOfPipeX[132]", flags, ctl, base, range);
    if (sync_x_enabled() && (flags & XSYNC_FLUSH_OR_INVALIDATE)) full_global_barrier(obj);
}
/* Slot 139: ResetX(allocator, 0, 0) for lists popped from the title's pool. */
static HRESULT WINAPI list_reset_x(void *obj, void *alloc, uint64_t a2, uint64_t a3) {
    XL_ONCE("ResetX[139]", alloc, a2, a3, 0);
    return list_reset(obj, alloc, NULL);
}

/* Root views and IA buffer views carry title GPU VAs: translate to backend VAs. */
typedef void(WINAPI *PFN_RootVA)(void *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
#define ROOT_VA(name, dslot) \
    static void WINAPI name(void *obj, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) { \
        void *r = vs_real(obj); ((PFN_RootVA)(*(void ***)r)[dslot])(r, p, mem_translate_va(va)); }
ROOT_VA(list_root_cs_srv, 39)
ROOT_VA(list_root_cs_uav, 41)
static void WINAPI list_ia_set_index_buffer(void *obj, const D3D12_INDEX_BUFFER_VIEW *v) {
    D3D12_INDEX_BUFFER_VIEW t;
    draw_state(obj)->ib = v ? *v : (D3D12_INDEX_BUFFER_VIEW){0};
    if (v) {
        t = *v;
        t.BufferLocation = mem_translate_vertex_va(t.BufferLocation, t.SizeInBytes);
        v = &t;
    }
    ID3D12GraphicsCommandList_IASetIndexBuffer((ID3D12GraphicsCommandList *)vs_real(obj), v);
}
static void WINAPI list_ia_set_vertex_buffers(void *obj, UINT first, UINT n, const D3D12_VERTEX_BUFFER_VIEW *v) {
    D3D12_VERTEX_BUFFER_VIEW t[32];
    if (n && first == 0) draw_state(obj)->vb_title = v ? v[0] : (D3D12_VERTEX_BUFFER_VIEW){0};
    if (v && n <= 32) {
        for (UINT i = 0; i < n; i++) {
            t[i] = v[i];
            t[i].BufferLocation = mem_translate_vertex_va(t[i].BufferLocation, t[i].SizeInBytes);
        }
        v = t;
    }
    if (n && first == 0) draw_state(obj)->vb_backend = v ? v[0] : (D3D12_VERTEX_BUFFER_VIEW){0};
    ID3D12GraphicsCommandList_IASetVertexBuffers((ID3D12GraphicsCommandList *)vs_real(obj), first, n, v);
}

static void WINAPI list_rs_set_viewports(void *obj, UINT n, const D3D12_VIEWPORT *v) {
    list_draw_state *st = draw_state(obj);
    st->nvp = n;
    if (n && v) st->vp0 = v[0];
    ID3D12GraphicsCommandList_RSSetViewports((ID3D12GraphicsCommandList *)vs_real(obj), n, v);
}
static void WINAPI list_rs_set_scissors(void *obj, UINT n, const D3D12_RECT *r) {
    list_draw_state *st = draw_state(obj);
    st->nsc = n;
    if (n && r) st->sc0 = r[0];
    ID3D12GraphicsCommandList_RSSetScissorRects((ID3D12GraphicsCommandList *)vs_real(obj), n, r);
}
static void WINAPI list_ia_set_topology(void *obj, D3D12_PRIMITIVE_TOPOLOGY topology) {
    draw_state(obj)->topology = topology;
    draw_state(obj)->rectlist = topology == 0x11;
    if (topology == 0x11) {
        static volatile LONG calls;
        if (InterlockedIncrement(&calls) == 1)
            vs_log("d3d12_xs: RECTLIST topology: expanded for slot-57 draws, else degraded to one triangle");
        /* Draws expand rectangles where possible (list_draw); else one triangle. */
        topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    ID3D12GraphicsCommandList_IASetPrimitiveTopology((ID3D12GraphicsCommandList *)vs_real(obj), topology);
}

/* Copies address placed buffers by resource offset: the backend buffer over
 * the pages mapped at the title VA now, and its start shift (memory.c). */
static void WINAPI list_copy_buffer_region(void *obj, ID3D12Resource *dst, UINT64 doff, ID3D12Resource *src, UINT64 soff,
                                           UINT64 n) {
    uint64_t dd = 0, sd = 0;
    dst = mem_buffer_backing(dst, &dd, NULL);
    src = mem_buffer_backing(src, &sd, NULL);
    ID3D12GraphicsCommandList_CopyBufferRegion((ID3D12GraphicsCommandList *)vs_real(obj), dst, doff + dd, src, soff + sd,
                                               n);
}
static void footprint_backing(D3D12_TEXTURE_COPY_LOCATION *l) {
    if (l->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) return;
    uint64_t delta = 0;
    l->pResource = mem_buffer_backing(l->pResource, &delta, NULL);
    l->PlacedFootprint.Offset += delta;
}
static void WINAPI list_copy_texture_region(void *obj, const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z,
                                            const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box) {
    D3D12_TEXTURE_COPY_LOCATION d = *dst, s = *src;
    if (present_is_source(d.pResource)) {
        static volatile LONG k;
        VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: present target written by CopyTextureRegion from %p", s.pResource);
    }
    if (d.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) tex_note_copy(d.pResource, TRUE);
    if (s.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) tex_note_copy(s.pResource, FALSE);
    footprint_backing(&d);
    footprint_backing(&s);
    ID3D12GraphicsCommandList_CopyTextureRegion((ID3D12GraphicsCommandList *)vs_real(obj), &d, x, y, z, &s, box);
}
/* Slot 85 = CopyTextureRegionX(dst, x, y, z, src, box, D3D12XBOX_COPY_FLAGS)
 * (official GDKX order): the desktop copy; the flags select Xbox copy-engine
 * behaviour with no Vulkan counterpart. It used to fall through to the
 * unimplemented trace, so the copy never happened (e.g. constants a title
 * compute pass reads; analysis/story-loading.md section 9). */
static void WINAPI list_copy_texture_region_x(void *obj, const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y,
                                              UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box,
                                              UINT flags) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 16) {
        D3D12_GPU_VIRTUAL_ADDRESS dva = 0, sva = 0;
        if (dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
            dva = ID3D12Resource_GetGPUVirtualAddress(dst->pResource) + dst->PlacedFootprint.Offset;
        if (src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
            sva = ID3D12Resource_GetGPUVirtualAddress(src->pResource) + src->PlacedFootprint.Offset;
        vs_log("d3d12_xs: CopyTextureRegionX #%ld dst %s %p va 0x%llx (%u,%u,%u) <- src %s %p va 0x%llx box %s flags 0x%x",
               (long)n, dst->Type ? "footprint" : "subresource", (void *)dst->pResource, (unsigned long long)dva, x, y,
               z, src->Type ? "footprint" : "subresource", (void *)src->pResource, (unsigned long long)sva,
               box ? "yes" : "no", flags);
    }
    list_copy_texture_region(obj, dst, x, y, z, src, box);
}
static void WINAPI list_copy_resource(void *obj, ID3D12Resource *dst, ID3D12Resource *src) {
    uint64_t dw = 0, sw = 0, dd = 0, sd = 0;
    ID3D12Resource *db = mem_buffer_backing(dst, &dd, &dw), *sb = mem_buffer_backing(src, &sd, &sw);
    ID3D12GraphicsCommandList *l = (ID3D12GraphicsCommandList *)vs_real(obj);
    if (present_is_source(dst)) {
        static volatile LONG k;
        VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: present target written by CopyResource from %p", src);
    }
    tex_note_copy(dst, TRUE);
    tex_note_copy(src, FALSE);
    if (dd || sd || db != dst || sb != src) /* never touch the shifted prefix */
        ID3D12GraphicsCommandList_CopyBufferRegion(l, db, dd, sb, sd, dw ? dw : sw);
    else
        ID3D12GraphicsCommandList_CopyResource(l, dst, src);
}
/* Slot 86 = CopyResourceX(dst, src, D3D12XBOX_COPY_FLAGS) (GDKX function
 * table order: CopyTextureRegionX 85, CopyResourceX 86). The title calls it
 * in story loading (game+0x4f4b52); it fell through to the unimplemented
 * trace, so those copies never happened. The flags select copy-engine
 * behaviour (HTILE/DCC handling) with no Vulkan counterpart. */
static void WINAPI list_copy_resource_x(void *obj, ID3D12Resource *dst, ID3D12Resource *src, UINT flags) {
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 16 || vs_should_log(k))
        vs_log("d3d12_xs: CopyResourceX #%ld dst %p <- src %p flags %#x", (long)k, (void *)dst, (void *)src, flags);
    list_copy_resource(obj, dst, src);
}

/* Slot 148 = AllocateFromCommandAllocatorX(size, alignment) (GDKX
 * ID3D12GraphicsCommandList8 table). XboxBvhBuilder.dll allocates its
 * per-dispatch constants here before each DispatchX; the unimplemented trace
 * returned 0x80004001 as the pointer, so those constants were written to a
 * garbage address and the BVH dispatches never ran. */
static void *WINAPI list_allocate_from_allocator_x(void *obj, UINT size, UINT align) {
    void *a = draw_state(obj)->alloc;
    void *p = a && alloc_arena(a) ? cmd_arena_alloc(alloc_arena(a), size, align) : NULL;
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (!p || k <= 4 || vs_should_log(k))
        vs_log("d3d12_xs: AllocateFromCommandAllocatorX #%ld (%#x bytes, align %#x, allocator %p) -> %p", (long)k, size,
               align, a, p);
    return p;
}

static BOOL disable_builder_batch(void) {
    AcquireSRWLockExclusive(&builder_lock);
    const BOOL first_failure = !builder_batch.failed;
    builder_batch.failed = 1;
    ReleaseSRWLockExclusive(&builder_lock);
    return first_failure;
}

static BOOL list_dispatch_builder(void *obj, UINT x, UINT y, UINT z, UINT flags) {
    const bvh_builder_pso *pso = &draw_state(obj)->builder;
    UINT index = pso->root;
    if (!index) return FALSE;
    if (!d3d12_bvh_builder_ready()) return TRUE;
    if (!x || !y || !z) return TRUE;
    /* The current converter implements 32-lane collectives. Without W32,
     * a larger group can require cross-subgroup exchange. */
    if (!(flags & XBOX_DISPATCH_FLAG_W32) && pso->group[0] * pso->group[1] * pso->group[2] > 32) {
        if (disable_builder_batch())
            vs_log("d3d12_xs: Xbox BVH builder disabled: unsupported wave mode for group %ux%ux%u, flags %#x",
                   pso->group[0], pso->group[1], pso->group[2], flags);
        return TRUE;
    }
    uint64_t cell = vkx_builder_va_cell(obj);
    if (!cell) {
        if (disable_builder_batch())
            vs_log("d3d12_xs: builder disabled: title VA control cell unavailable");
        return TRUE;
    }
    ID3D12GraphicsCommandList *real = vs_real(obj);
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(real, index - 1, cell);
    UINT limits[3] = {0};
    UINT groups[3] = {x, y, z};
    if (flags & XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS) {
        for (unsigned i = 0; i < ARRAYSIZE(groups); ++i) {
            limits[i] = groups[i];
            groups[i] = bvh_group_count(groups[i], pso->group[i]);
        }
    }
    for (unsigned i = 0; i < ARRAYSIZE(groups); ++i) {
        if (groups[i] > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
            vs_log("d3d12_xs: builder dispatch group count out of range (%u, %u, %u)", groups[0], groups[1], groups[2]);
            return TRUE;
        }
    }
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(real, index, ARRAYSIZE(limits), limits, 0);
    ID3D12GraphicsCommandList_Dispatch(real, groups[0], groups[1], groups[2]);
    return TRUE;
}

/* Slot 80 = DispatchX(x, y, z, D3D12XBOX_DISPATCH_FLAGS). Most flags are
 * wave-launch and L1 cache hints with no Vulkan counterpart; thread-count
 * dimensions need the bound shader's group size (not supported yet). */
static void crumb_skip(void *obj, const char *what, UINT x, UINT y, UINT z);
/* First DispatchX in each wave mode for each builder placeholder. */
static struct {
    uint64_t hash;
    uint32_t group[3];
} builder_trace[BVH_BUILDER_CREATIONS];
static void trace_builder_wave(void *obj, UINT flags) {
    const list_draw_state *state = draw_state(obj);
    if (state->native_slot != PH_KIND_BVH_BUILDER || !state->ph_serial ||
        state->ph_serial > ARRAYSIZE(builder_trace)) return;
    static volatile LONG seen[BVH_BUILDER_CREATIONS];
    UINT serial = state->ph_serial - 1;
    LONG mode = (flags & XBOX_DISPATCH_FLAG_W32) ? 1 : 2;
    if (!(InterlockedOr(&seen[serial], mode) & mode))
        vs_log("d3d12_xs: Xbox BVH builder DispatchX PSO %u fnv %016llx flags %#x W32 %d group %ux%ux%u",
               serial + 1, (unsigned long long)builder_trace[serial].hash, flags, mode == 1,
               builder_trace[serial].group[0], builder_trace[serial].group[1], builder_trace[serial].group[2]);
}

static void WINAPI list_dispatch_x(void *obj, UINT x, UINT y, UINT z, UINT flags) {
    static volatile LONG n, thread_dims, ordered;
    LONG k = InterlockedIncrement(&n);
    if (k <= 4 || vs_should_log(k))
        vs_log("d3d12_xs: DispatchX #%ld (%u, %u, %u) flags %#x", (long)k, x, y, z, flags);
    if (flags & XBOX_DISPATCH_FLAG_ENABLE_ORDERED_APPEND) {
        LONG t = InterlockedIncrement(&ordered);
        if (vs_should_log(t)) vs_log("d3d12_xs: DispatchX ENABLE_ORDERED_APPEND (no GDS ordering) #%ld", (long)t);
    }
    trace_builder_wave(obj, flags);
    if (list_dispatch_builder(obj, x, y, z, flags)) return;
    if (flags & XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS) {
        /* GDKX: x/y/z are total thread counts per dimension. */
        if (!x || !y || !z) return; /* no thread: the console launches nothing */
        if (vs_meta(obj)->flags & LIST_FLAG_RDNA2_PSO) {
            int rc = vkx_dispatch_threads(obj, vs_real(obj), x, y, z);
            if (rc > 0) InterlockedIncrement(&st[ST_DISP_RDNA2]);
            else if (rc == 0) InterlockedIncrement(&st[ST_DISP_RDNA2_SKIP]);
            else InterlockedIncrement(&st[vkx_list_pso_is_native(obj) ? ST_DISP_PH67 : ST_DISP_PH_OTHER]);
            if (rc <= 0) crumb_skip(obj, NULL, x, y, z);
            return;
        }
        /* An untranslated (failed) PSO's work is skipped like any other
         * dispatch of it; backend (desktop) PSOs have no group size or tail
         * masking here. */
        const BOOL failed = (vs_meta(obj)->flags & LIST_FLAG_UNTRANSLATED_PSO) != 0;
        LONG t = InterlockedIncrement(&thread_dims);
        if (vs_should_log(t))
            vs_log("d3d12_xs: %sDispatchX USE_THREAD_DIMENSIONS on %s PSO (%u, %u, %u) skipped #%ld",
                   failed ? "" : "UNIMPL ", failed ? "an untranslated (placeholder)" : "a backend", x, y, z, (long)t);
        crumb_skip(obj, "DispatchX USE_THREAD_DIMENSIONS (backend PSO)", x, y, z);
        return;
    }
    list_dispatch(obj, x, y, z);
}

static void WINAPI list_barrier(void *obj, UINT count, const D3D12_RESOURCE_BARRIER *barriers) {
    tex_record_barriers(&vs_meta(obj)->texture_ops, count, barriers);
    ID3D12GraphicsCommandList_ResourceBarrier((ID3D12GraphicsCommandList *)vs_real(obj), count, barriers);
}

/* Xbox slot 146 uses the desktop enhanced barrier group and record layouts. */
static void WINAPI list_enhanced_barrier(void *obj, UINT32 count, const D3D12_BARRIER_GROUP *groups) {
    if (!count) return;
    ID3D12GraphicsCommandList7 *real = NULL;
    HRESULT hr = ID3D12GraphicsCommandList_QueryInterface((ID3D12GraphicsCommandList *)vs_real(obj),
        &IID_ID3D12GraphicsCommandList7, (void **)&real);
    if (FAILED(hr)) {
        static volatile LONG failures;
        VS_LOG_ONCE_PER_POW2(failures, "UNIMPL d3d12_xs.dll!ID3D12GraphicsCommandListX::Barrier[146] backend %#lx",
                            (unsigned long)hr);
        return;
    }
    ID3D12GraphicsCommandList7_Barrier(real, count, groups);
    ID3D12GraphicsCommandList7_Release(real);
}

static ULONG WINAPI list_release(void *obj) {
    ULONG refs = ID3D12GraphicsCommandList_Release((ID3D12GraphicsCommandList *)vs_real(obj));
    if (!refs) {
        tex_reset_journal(&vs_meta(obj)->texture_ops);
        vkx_list_clear_pipelines(obj, TRUE);
    }
    return refs;
}

/* Official list slots 28-30 are BeginQuery/EndQuery/ResolveQueryData
 * (desktop 52-54). Desktop 28-30 (SetDescriptorHeaps, Set{Compute,Graphics}
 * RootSignature) land on the same slots when VIspot's own tests record
 * through desktop macros, so each call is told apart by its first argument:
 * a query heap (QueryInterface) or, for 28, a heap count. Forwarded as
 * desktop 28-30, the title's EndQuery set its query heap as the compute
 * root signature and its timestamps were never written (story-loading 12.27). */
static ID3D12QueryHeap *as_query_heap(void *p) {
    if ((uintptr_t)p < 0x10000) return NULL;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return NULL;
    ID3D12QueryHeap *q = NULL;
    if (FAILED(IUnknown_QueryInterface((IUnknown *)p, &IID_ID3D12QueryHeap, (void **)&q))) return NULL;
    return q;
}
static BOOL query_type_ok(UINT type) { return type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3; }
static void query_unsupported(const char *what, UINT type) {
    static volatile LONG n;
    if (vs_should_log(InterlockedIncrement(&n)))
        vs_log("UNIMPL d3d12_xs.dll!ID3D12GraphicsCommandListX::%s query type %u (dropped)", what, type);
}
typedef void (WINAPI *fwd3_fn)(void *, uint64_t, uint64_t, uint64_t);
typedef void (WINAPI *fwd6_fn)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static void WINAPI list_slot28(void *obj, uint64_t a, uint64_t b, uint64_t c) {
    ID3D12QueryHeap *q = a >= 0x10000 ? as_query_heap((void *)(uintptr_t)a) : NULL;
    if (!q) { ((fwd3_fn)vs_fwd_table[28])(obj, a, b, c); return; } /* desktop SetDescriptorHeaps */
    if (query_type_ok((UINT)b))
        ID3D12GraphicsCommandList_BeginQuery((ID3D12GraphicsCommandList *)vs_real(obj), q, (D3D12_QUERY_TYPE)b, (UINT)c);
    else query_unsupported("BeginQuery", (UINT)b);
    ID3D12QueryHeap_Release(q);
}
static void WINAPI list_slot29(void *obj, uint64_t a, uint64_t b, uint64_t c) {
    ID3D12QueryHeap *q = as_query_heap((void *)(uintptr_t)a);
    if (!q) { ((fwd3_fn)vs_fwd_table[29])(obj, a, b, c); return; } /* desktop SetComputeRootSignature */
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 4) vs_log("d3d12_xs: list EndQuery #%ld (heap %p type %u index %u)", k, (void *)q, (UINT)b, (UINT)c);
    if (query_type_ok((UINT)b))
        ID3D12GraphicsCommandList_EndQuery((ID3D12GraphicsCommandList *)vs_real(obj), q, (D3D12_QUERY_TYPE)b, (UINT)c);
    else query_unsupported("EndQuery", (UINT)b);
    ID3D12QueryHeap_Release(q);
}
static void WINAPI list_slot30(void *obj, uint64_t a, uint64_t b, uint64_t c, uint64_t count, uint64_t dst,
                               uint64_t offset) {
    ID3D12QueryHeap *q = as_query_heap((void *)(uintptr_t)a);
    if (!q) { ((fwd6_fn)vs_fwd_table[30])(obj, a, b, c, count, dst, offset); return; } /* SetGraphicsRootSignature */
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 4)
        vs_log("d3d12_xs: list ResolveQueryData #%ld (heap %p type %u start %u count %u dst %p +%#llx)", k, (void *)q,
               (UINT)b, (UINT)c, (UINT)count, (void *)(uintptr_t)dst, (unsigned long long)offset);
    uint64_t delta = 0;
    ID3D12Resource *buf = dst ? mem_buffer_backing((ID3D12Resource *)(uintptr_t)dst, &delta, NULL) : NULL;
    if (buf && query_type_ok((UINT)b))
        ID3D12GraphicsCommandList_ResolveQueryData((ID3D12GraphicsCommandList *)vs_real(obj), q, (D3D12_QUERY_TYPE)b,
                                                   (UINT)c, (UINT)count, buf, offset + delta);
    else query_unsupported("ResolveQueryData", (UINT)b);
    ID3D12QueryHeap_Release(q);
}

static void *wrap_list(void *real, int type) {
    void *l = vs_xobj_new("d3d12_xs.dll", list_type_name(type), real, 26, LIST_BODY + sizeof(list_draw_state));
    if (l) {
        disable_inline_recording(l);
        vs_xmeta *m = vs_meta(l);
        m->user = (void *)list_type_name; /* tag for is_xlist */
        for (unsigned x = XL_SHIFT_FIRST; x <= XL_SHIFT_LAST; x++) m->slots[x] = vs_fwd_table[x - XL_SHIFT];
        m->slots[2] = (void *)list_release;
        m->slots[10] = (void *)list_reset;
        m->slots[12] = (void *)list_draw;
        m->slots[13] = (void *)list_draw_indexed;
        m->slots[14] = (void *)list_dispatch;
        m->slots[15] = (void *)list_copy_buffer_region;
        m->slots[16] = (void *)list_copy_texture_region;
        m->slots[17] = (void *)list_copy_resource;
        m->slots[20] = (void *)list_ia_set_topology;
        m->slots[21] = (void *)list_rs_set_viewports;
        m->slots[22] = (void *)list_rs_set_scissors;
        m->slots[25] = (void *)list_set_pso;
        /* Official D3D12GraphicsCommandList order (GDKX d3d12_xs.h): 26 ResourceBarrier,
         * 27 ExecuteBundle, 28-31 BeginQuery/EndQuery/ResolveQueryData/SetPredication
         * (desktop 52-55), 32-54 = desktop 28-50, 55 DiscardResource (desktop 51),
         * 56-58 SetMarker/BeginEvent/EndEvent (same as desktop). See
         * analysis/d3d12x-command-list.md "Official slot map". */
        m->slots[26] = (void *)list_barrier;
        m->slots[27] = vs_fwd_table[27];
        /* 28-30 (queries) are told apart from desktop 28-30, which VIspot's own
         * tests record through desktop macros on this wrapper. 31 SetPredication
         * stays forwarded as desktop 31 (the title has not called it). */
        m->slots[28] = (void *)list_slot28;
        m->slots[29] = (void *)list_slot29;
        m->slots[30] = (void *)list_slot30;
        m->slots[55] = vs_fwd_table[51];
        for (unsigned x = 56; x <= 58; x++) m->slots[x] = vs_fwd_table[x];
        m->slots[28 + XL_SHIFT] = (void *)list_set_descriptor_heaps;
        m->slots[46 + XL_SHIFT] = (void *)list_om_set_render_targets;
        m->slots[47 + XL_SHIFT] = (void *)list_clear_dsv;       /* official 51 ClearDepthStencilView */
        m->slots[48 + XL_SHIFT] = (void *)list_clear_rtv;       /* official 52 ClearRenderTargetView */
        m->slots[49 + XL_SHIFT] = (void *)list_clear_uav_uint;  /* official 53 */
        m->slots[50 + XL_SHIFT] = (void *)list_clear_uav_float; /* official 54 */
        m->slots[39 + XL_SHIFT] = (void *)list_root_cs_srv;
        m->slots[41 + XL_SHIFT] = (void *)list_root_cs_uav;
        m->slots[43 + XL_SHIFT] = (void *)list_ia_set_index_buffer;
        m->slots[44 + XL_SHIFT] = (void *)list_ia_set_vertex_buffers;
        m->slots[61] = (void *)list_execute_indirect;
        m->slots[70] = vs_fwd_table[62];  /* OMSetDepthBounds */
        m->slots[71] = (void *)list_write32_bop;
        m->slots[72] = (void *)list_write64_bop;
        m->slots[73] = (void *)list_wait32;
        m->slots[85] = (void *)list_copy_texture_region_x;
        m->slots[86] = (void *)list_copy_resource_x;
        m->slots[80] = (void *)list_dispatch_x;
        m->slots[148] = (void *)list_allocate_from_allocator_x;
        m->slots[74] = (void *)list_wait64;
        m->slots[126] = vs_fwd_table[77]; /* RSSetShadingRate */
        m->slots[129] = (void *)list_dispatch_mesh;
        m->slots[131] = (void *)list_cache_131;
        m->slots[132] = (void *)list_cache_132;
        m->slots[139] = (void *)list_reset_x;
        m->slots[146] = (void *)list_enhanced_barrier;
        vkx_hook_list_slots(m->slots, XL_SHIFT); /* compute root arguments (vkexec.c) */
    }
    return l;
}

typedef HRESULT(WINAPI *PFN_CreateQueue)(void *dev, const void *desc, const GUID *iid, void **out);
typedef HRESULT(WINAPI *PFN_CreateList)(void *dev, UINT mask, int type, void *alloc, void *pso,
                                        const GUID *iid, void **out);

static HRESULT WINAPI dev_create_queue(void *obj, const void *desc, const GUID *iid, void **out) {
    void *real = vs_real(obj), *q = NULL;
    HRESULT hr = ((PFN_CreateQueue)(*(void ***)real)[8])(real, desc, iid, &q);
    if (FAILED(hr) || !out) { if (out) *out = NULL; return hr; }
    *out = wrap_queue(q);
    VS_INFO("d3d12_xs: CreateCommandQueue(type=%d) -> %p", desc ? *(const int *)desc : -1, *out);
    return *out ? S_OK : E_OUTOFMEMORY;
}

static HRESULT WINAPI dev_create_list(void *obj, UINT mask, int type, void *alloc, void *pso,
                                      const GUID *iid, void **out) {
    void *real = vs_real(obj), *l = NULL;
    HRESULT hr = ((PFN_CreateList)(*(void ***)real)[12])(real, mask, type, unwrap_alloc(alloc), NULL, iid, &l);
    if (FAILED(hr) || !out) { if (out) *out = NULL; return hr; }
    *out = wrap_list(l, type);
    if (*out) draw_state(*out)->alloc = is_xalloc(alloc) ? alloc : NULL;
    if (*out && pso) list_set_pso(*out, pso);
    return *out ? S_OK : E_OUTOFMEMORY;
}

void *xobj_real(void *obj) { return vs_real(obj); }

static void hexlog(const char *what, const void *p, size_t n) {
    char line[3 * 64 + 1];
    size_t m = n > 64 ? 64 : n;
    for (size_t i = 0; i < m; i++) snprintf(line + 3 * i, 4, "%02x ", ((const uint8_t *)p)[i]);
    vs_log("d3d12_xs: %s [%zu]: %s", what, m, m ? line : "");
}

/* Xbox device +0x180 (slot 48): (desc, riid, out) with IID_ID3D12CommandQueue -
 * an extended CreateCommandQueue. The leading 16 bytes are assumed to be the
 * desktop D3D12_COMMAND_QUEUE_DESC (Type, Priority, Flags, NodeMask); the raw
 * descriptor is logged until its Xbox extension is understood. */
static HRESULT WINAPI dev_create_queue_x(void *obj, const uint8_t *desc, const GUID *iid, void **out) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 4) hexlog("CreateCommandQueueX desc", desc, 32);
    D3D12_COMMAND_QUEUE_DESC qd;
    memcpy(&qd, desc, sizeof qd);
    qd.NodeMask = 0;
    if ((unsigned)qd.Type > 3) qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Flags &= D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    return dev_create_queue(obj, &qd, &IID_ID3D12CommandQueue, out);
}

/* Xbox device +0x248 (slot 73): (desc, allocator, initialState, riid, out),
 * riid = c3827890-4024-474c-98cf-645b51dc4874 (Xbox graphics command list).
 * Type is assumed at +0 of the descriptor (logged). */
static HRESULT WINAPI dev_create_list_x(void *obj, const uint8_t *desc, void *alloc, void *pso,
                                        const GUID *iid, void **out) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 4) hexlog("CreateCommandListX desc", desc, 32);
    uint32_t type;
    memcpy(&type, desc, 4);
    if (type > 3) type = 0;
    void *real = vs_real(obj), *l = NULL;
    HRESULT hr = ID3D12Device_CreateCommandList((ID3D12Device *)real, 0, (D3D12_COMMAND_LIST_TYPE)type,
                                                unwrap_alloc(alloc), NULL, &IID_ID3D12GraphicsCommandList, &l);
    if (FAILED(hr) || !out) {
        vs_log("d3d12_xs: CreateCommandListX(type=%u) backend failed %#lx", type, (unsigned long)hr);
        if (out) *out = NULL;
        return hr;
    }
    *out = wrap_list(l, (int)type);
    if (*out) draw_state(*out)->alloc = is_xalloc(alloc) ? alloc : NULL;
    if (*out && pso) list_set_pso(*out, pso);
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* Element size of a buffer view: the structure stride, 4 for raw views, the
 * format's size for typed views (4 if unknown). */
static UINT buffer_view_stride(UINT structure, int raw, DXGI_FORMAT f) {
    if (structure) return structure;
    if (raw) return 4;
    UINT b = vkx_buffer_format_bytes(f);
    return b ? b : 4;
}

/* ---- Unidentified Xbox device methods: dump arguments ------------------- */
/* Device +0x230 (slot 70): CreateShaderResourceViewX(resourceDesc, srvDescX, handle).
 * srvDescX = desktop D3D12_SHADER_RESOURCE_VIEW_DESC (40 B) + u64 GPU VA at +40
 * A texture view of title memory can precede any explicit resource creation. */
static void WINAPI dev_create_srv_x(void *obj, const D3D12_RESOURCE_DESC *rdesc, const uint8_t *srvx,
                                    D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d;
    uint64_t va;
    memcpy(&d, srvx, sizeof d);
    memcpy(&va, srvx + sizeof d, sizeof va);
    uint64_t base = 0;
    BOOL buffer = d.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
                  d.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN;
    ID3D12Resource *res = buffer ? mem_resource_at(va, &base) : mem_texture_at(va);
    if (!res && !buffer) res = mem_materialize_texture(obj, va, rdesc);
    if (!res) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 8) {
            D3D12_RESOURCE_DESC resource = {0};
            if (rdesc) ReadProcessMemory(GetCurrentProcess(), rdesc, &resource, sizeof resource, NULL);
            vs_log("d3d12_xs: CreateShaderResourceViewX: no resource at VA %#llx (view %d fmt %d, resource %d %llux%u "
                   "fmt %d samples %u layout %#x, caller %p)", (unsigned long long)va, d.ViewDimension, d.Format,
                   resource.Dimension, (unsigned long long)resource.Width, resource.Height, resource.Format,
                   resource.SampleDesc.Count, resource.Layout, __builtin_return_address(0));
        }
        return;
    }
    uint64_t extra = 0;
    if (d.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        /* The view starts at `va`, any number of bytes into its buffer: a
         * whole number of elements in FirstElement, the rest in `extra`
         * (the RDNA2 V# base). Truncating it moved structured views of the
         * title's transient ring up to stride-1 bytes too low, onto other
         * data (Xid 109: story-loading.md section 12.4). */
        UINT stride = buffer_view_stride(d.Buffer.StructureByteStride, !!(d.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW),
                                         d.Format);
        uint64_t delta = 0;
        res = mem_buffer_backing(res, &delta, NULL);
        uint64_t off = va - base + delta;
        d.Buffer.FirstElement += off / stride;
        extra = off % stride;
    }
    desc_create_srv(res, &d, h.ptr, extra);
}

/* Device slot 71: CreatePlacedRawUnorderedAccessViewX(pResourceDesc,
 * D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC*, DestDescriptor) (GDKX d3d12_xs.h:
 * the desktop UAV desc followed by ResourceLocation, CounterResourceLocation
 * and MemoryType). A UAV straight from a GPU VA, without a resource object.
 * Unimplemented, the descriptor kept stale contents and the title's stores
 * through it went elsewhere (story-loading 12.27). */
typedef struct {
    D3D12_UNORDERED_ACCESS_VIEW_DESC view;
    uint64_t location, counter_location;
    UINT memory_type;
} xbox_uav_desc;
_Static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) == 40, "D3D12_UNORDERED_ACCESS_VIEW_DESC");
_Static_assert(offsetof(xbox_uav_desc, location) == 40 && offsetof(xbox_uav_desc, counter_location) == 48 &&
               offsetof(xbox_uav_desc, memory_type) == 56, "D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC");
static volatile LONG raw_uav_calls;
static void WINAPI dev_create_uav_x(void *obj, const D3D12_RESOURCE_DESC *rdesc, const xbox_uav_desc *x,
                                    D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!x) return;
    xbox_uav_desc u = *x;
    D3D12_UNORDERED_ACCESS_VIEW_DESC d = u.view;
    const uint64_t va = u.location, cva = u.counter_location;
    const BOOL buffer = d.ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    const LONG k = InterlockedIncrement(&raw_uav_calls);
    if (k <= 64 || vs_should_log(k))
        vs_log("d3d12_xs: CreatePlacedRawUnorderedAccessViewX #%ld: dim %d fmt %d va %#llx counter %#llx memtype %u "
               "first %llu num %u stride %u flags %#x -> %#llx", k, d.ViewDimension, d.Format,
               (unsigned long long)va, (unsigned long long)cva, u.memory_type,
               buffer ? (unsigned long long)d.Buffer.FirstElement : 0ull, buffer ? d.Buffer.NumElements : 0,
               buffer ? d.Buffer.StructureByteStride : 0, buffer ? (unsigned)d.Buffer.Flags : 0u,
               (unsigned long long)h.ptr);
    uint64_t base = 0, extra = 0;
    ID3D12Resource *res = buffer ? mem_resource_at(va, &base) : mem_texture_at(va);
    if (!res && !buffer) res = mem_materialize_texture(obj, va, rdesc);
    if (!res) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 8)
            vs_log("d3d12_xs: CreatePlacedRawUnorderedAccessViewX: no resource at VA %#llx (view %d fmt %d, caller %p)",
                   (unsigned long long)va, d.ViewDimension, d.Format, __builtin_return_address(0));
        return;
    }
    ID3D12Resource *ctr = NULL;
    if (buffer) {
        UINT stride = buffer_view_stride(d.Buffer.StructureByteStride, !!(d.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW),
                                         d.Format);
        uint64_t delta = 0;
        res = mem_buffer_backing(res, &delta, NULL);
        uint64_t off = va - base + delta;
        d.Buffer.FirstElement += off / stride;
        extra = off % stride;
        if (cva) {
            uint64_t cbase = 0, cdelta = 0;
            ctr = mem_resource_at(cva, &cbase);
            if (ctr) {
                ctr = mem_buffer_backing(ctr, &cdelta, NULL);
                d.Buffer.CounterOffsetInBytes += cva - cbase + cdelta;
            }
        }
        if (!ctr) d.Buffer.CounterOffsetInBytes = 0;
    }
    desc_create_uav(res, ctr, &d, h.ptr, extra);
}

/* ---- Argument probes for unidentified Xbox device slots ---------------- */
static __attribute__((unused)) void dump_arg(const char *tag, uint64_t v) {
    MEMORY_BASIC_INFORMATION mbi;
    if (v > 0x10000 && VirtualQuery((void *)(uintptr_t)v, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
        !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        hexlog(tag, (const void *)(uintptr_t)v, 64);
}
#define PROBE_SLOT(K)                                                                                     \
    static HRESULT WINAPI dev_probe_##K(void *obj, uint64_t a, uint64_t b, uint64_t c, uint64_t s0,        \
                                        uint64_t s1, uint64_t s2) {                                       \
        static volatile LONG n;                                                                           \
        if (InterlockedIncrement(&n) <= 3) {                                                              \
            vs_log("UNIMPL d3d12_xs.dll!{ID3D12DeviceX}[" #K "] (%#llx, %#llx, %#llx | %#llx %#llx %#llx) " \
                   "caller=%p", (unsigned long long)a, (unsigned long long)b, (unsigned long long)c,        \
                   (unsigned long long)s0, (unsigned long long)s1, (unsigned long long)s2,                  \
                   __builtin_return_address(0));                                                          \
            dump_arg("  [" #K "] *a", a);                                                                 \
            dump_arg("  [" #K "] *b", b);                                                                 \
            dump_arg("  [" #K "] *c", c);                                                                 \
        }                                                                                                 \
        return E_NOTIMPL;                                                                                 \
    }

/* Device +0x250 (slot 74): observed (va, pageCount, ptr | flags, pageCount,
 * bytes) right after the title maps 99,776 physical pages (6.2 GiB) at va:
 * registers title memory for GPU use. VIspot memory is already importable on
 * demand (memory.c), so this is accepted and logged. */
static HRESULT WINAPI dev_register_memory_x(void *obj, uint64_t va, uint64_t pages, void *p, uint64_t s0,
                                            uint64_t s1, uint64_t s2) {
    vs_log("d3d12_xs: +0x250 register memory va=%#llx pages=%llu (%llu MiB) flags=%#llx", (unsigned long long)va,
           (unsigned long long)pages, (unsigned long long)(s2 >> 20), (unsigned long long)s0);
    return S_OK;
}

/* ---- Pipelines -------------------------------------------------------------
 * Titles ship native RDNA2 shaders (ACCC / stripped DXIL), which the backend
 * cannot compile. Until vispot-rdna2 emits SPIR-V, such pipelines become
 * explicit UNTRANSLATED placeholders: binding one on a list makes the list skip
 * (and count) its draws/dispatches. Shader bytes are never written to disk;
 * only a hash and size are logged. */
static volatile LONG skipped_work;

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static HRESULT WINAPI ph_qi(void *o, const GUID *iid, void **out) { *out = o; return S_OK; }
static ULONG WINAPI ph_addref(void *o) { return (ULONG)InterlockedIncrement(&vs_meta(o)->refs); }
static ULONG WINAPI ph_release(void *o) { LONG r = InterlockedDecrement(&vs_meta(o)->refs); return r > 0 ? (ULONG)r : 0; }
static void *ph_pso_slots[VS_XSLOTS];

static int is_placeholder_pso(void *o) {
    return o && *(void ***)o == ph_pso_slots;
}

static INIT_ONCE ph_pso_vtbl_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK ph_pso_vtbl_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    vs_xobj_init_vtable(ph_pso_slots, 0);
    ph_pso_slots[0] = (void *)ph_qi;
    ph_pso_slots[1] = (void *)ph_addref;
    ph_pso_slots[2] = (void *)ph_release;
    return TRUE;
}

static void *placeholder_pso(const char *kind, const void *code, size_t len) {
    /* vs_xobj_new_shared and the metadata offset align the object. The title
     * loads 32 bytes at +0x10 before deciding to take the list's vtable fallback. */
    _Static_assert(VS_XMETA_SIZE % 16 == 0, "Xbox PSO alignment");
    InitOnceExecuteOnce(&ph_pso_vtbl_once, ph_pso_vtbl_init, NULL, NULL);
    void *p = vs_xobj_new_shared("d3d12_xs.dll", "ID3D12PipelineStateX(untranslated)", NULL, ph_pso_slots,
                                 0x30 - sizeof(void *));
    if (!p) return NULL;
    vs_xmeta *m = vs_meta(p);
    m->def_ret = S_OK;
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (vs_should_log(k) && code && len)
        vs_log("d3d12_xs: UNTRANSLATED %s pipeline #%ld (shader %zu B, fnv %016llx): work using it is skipped",
               kind, k, len, (unsigned long long)fnv1a(code, len));
    return p;
}

/* Device +0x1f0 (slot 62): Xbox compute PSO creation, observed in
 * XboxBvhBuilder.dll as (desc, 0, 0, riid, out) with desc laid out like
 * D3D12_COMPUTE_PIPELINE_STATE_DESC (root signature, CS bytecode ptr/len).
 * Real DXIL (BVH builder) compiles in the backend; native RDNA2 shaders get
 * a placeholder until vispot-rdna2 emits SPIR-V. */
static HRESULT builder_create_pso(ID3D12Device *dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC *d,
                                  UINT index, const GUID *iid, void **out) {
    HRESULT hr = E_NOTIMPL;
    AcquireSRWLockExclusive(&builder_lock);
    const BOOL was_failed = builder_batch.failed;
    if (!builder_device) {
        builder_device = dev;
        HMODULE core = GetModuleHandleA("d3d12core.dll");
        PFN_BuilderAbi abi = core ? (void *)GetProcAddress(core, "VispotBvhBuilderAbi") : NULL;
        builder_backend_ready = abi && abi() == 1;
    }
    bvh_builder_pso metadata = {.root = index};
    if (dev == builder_device && !builder_batch.failed && builder_backend_ready && index &&
        builder_dxil_group(d->CS.pShaderBytecode, d->CS.BytecodeLength, metadata.group) && builder_batch.created < BVH_BUILDER_CREATIONS) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC c = *d;
        c.NodeMask = 0;
        hr = ID3D12Device_CreateComputePipelineState(dev, &c, iid ? iid : &IID_ID3D12PipelineState, out);
        if (SUCCEEDED(hr)) {
            ID3D12PipelineState *pso = *out;
            hr = ID3D12PipelineState_SetPrivateData(pso, &builder_pso_key, sizeof metadata, &metadata);
            if (SUCCEEDED(hr)) {
                bvh_builder_shader shader = {
                    .hash = fnv1a(d->CS.pShaderBytecode, d->CS.BytecodeLength), .bytes = (uint32_t)d->CS.BytecodeLength,
                };
                memcpy(shader.checksum, (const uint8_t *)d->CS.pShaderBytecode + 4, sizeof shader.checksum);
                bvh_builder_add(&builder_batch, &shader);
                if (builder_batch.failed) hr = E_FAIL;
            }
            if (FAILED(hr)) { ID3D12PipelineState_Release(pso); *out = NULL; }
        }
    }
    if (FAILED(hr) && dev == builder_device) bvh_builder_add(&builder_batch, NULL);
    if (!was_failed && builder_batch.failed) {
        vs_log("d3d12_xs: Xbox BVH builder disabled after %u/%u PSOs (hr %#lx, root %u, backend ABI %s)",
               builder_batch.created, BVH_BUILDER_CREATIONS, (unsigned long)hr, index,
               builder_backend_ready ? "available" : "unavailable");
    }
    if (bvh_builder_ready(&builder_batch)) vs_log("d3d12_xs: Xbox BVH builder ready (%u distinct PSOs)", builder_batch.unique);
    ReleaseSRWLockExclusive(&builder_lock);
    return hr;
}

static HRESULT WINAPI dev_create_compute_pso_x(void *obj, const D3D12_COMPUTE_PIPELINE_STATE_DESC *d, void *a,
                                               void *b, const GUID *iid, void **out) {
    if (!out || !d) return E_INVALIDARG;
    if (a || b) vs_log("d3d12_xs: CreateComputePipelineStateX extra args %p %p", a, b);
    *out = NULL;
    UINT index = 0, bytes = sizeof index;
    if (d->pRootSignature)
        ID3D12RootSignature_GetPrivateData(d->pRootSignature, &builder_root_key, &bytes, &index);
    if (index || builder_in_module(__builtin_return_address(0))) {
        if (builder_requested() && SUCCEEDED(builder_create_pso(vs_real(obj), d, index, iid, out))) return S_OK;
        *out = placeholder_pso("XboxBvhBuilder", d->CS.pShaderBytecode, d->CS.BytecodeLength);
        if (*out) {
            static volatile LONG serial;
            LONG n = InterlockedIncrement(&serial);
            vs_meta(*out)->flags = PH_KIND_BVH_BUILDER;
            if (n > 0 && n <= (LONG)ARRAYSIZE(builder_trace) && d->CS.pShaderBytecode) {
                builder_trace[n - 1].hash = fnv1a(d->CS.pShaderBytecode, d->CS.BytecodeLength);
                uint32_t group[3];
                if (builder_dxil_group(d->CS.pShaderBytecode, d->CS.BytecodeLength, group))
                    memcpy(builder_trace[n - 1].group, group, sizeof group);
                vs_meta(*out)->flags |= (uint64_t)n << 8;
            }
        }
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT hr = E_NOTIMPL;
    char v[4];
    if (GetEnvironmentVariableA("VISPOT_XPSO_BACKEND", v, sizeof v) == 1 && v[0] == '1') {
        D3D12_COMPUTE_PIPELINE_STATE_DESC c = *d;
        c.NodeMask = 0;
        hr = ID3D12Device_CreateComputePipelineState((ID3D12Device *)vs_real(obj), &c,
                                                     iid ? iid : &IID_ID3D12PipelineState, out);
    }
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 4 || FAILED(hr))
        vs_log("d3d12_xs: CreateComputePipelineStateX(cs %zu B) backend -> %#lx", (size_t)d->CS.BytecodeLength,
               (unsigned long)hr);
    if (SUCCEEDED(hr)) return hr;
    if ((*out = vkx_create_compute_pso(d->CS.pShaderBytecode, d->CS.BytecodeLength))) return S_OK; /* RDNA2 */
    *out = placeholder_pso("compute(+0x1f0)", d->CS.pShaderBytecode, d->CS.BytecodeLength);
    if (*out) vs_meta(*out)->flags = PH_KIND_COMPUTE_X;
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI dev_create_compute_pso(void *obj, const D3D12_COMPUTE_PIPELINE_STATE_DESC *d, const GUID *iid,
                                             void **out) {
    HRESULT hr = ID3D12Device_CreateComputePipelineState((ID3D12Device *)vs_real(obj), d, iid, out);
    if (SUCCEEDED(hr) || !out) return hr;
    *out = placeholder_pso("compute", d->CS.pShaderBytecode, d->CS.BytecodeLength);
    if (*out) vs_meta(*out)->flags = PH_KIND_COMPUTE;
    return *out ? S_OK : E_OUTOFMEMORY;
}
/* The title reads 32 bytes of inline PSO state and uses the fallback list
 * slots when the packet buffer is full. Keep these bytes zero, as for stubs. */
static void *gfx_pso_slots[VS_XSLOTS], *gfx_pso_pending_slots[VS_XSLOTS];
static int is_graphics_pso(void *o) {
    if (!o) return 0;
    void **slots = *(void ***)o;
    return slots == gfx_pso_slots || slots == gfx_pso_pending_slots;
}

static HRESULT WINAPI gfx_pso_qi(void *obj, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object) &&
        !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable) &&
        !IsEqualGUID(iid, &IID_ID3D12PipelineState))
        return E_NOINTERFACE;
    *out = obj;
    ph_addref(obj);
    return S_OK;
}

static ULONG WINAPI gfx_pso_release(void *obj) {
    vs_xmeta *m = vs_meta(obj);
    LONG refs = InterlockedDecrement(&m->refs);
    if (!refs) {
        if (m->real) ID3D12PipelineState_Release((ID3D12PipelineState *)m->real);
        vs_xobj_free(m);
    }
    return (ULONG)refs;
}

static INIT_ONCE gfx_pso_vtbl_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK gfx_pso_vtbl_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    vs_xobj_init_vtable(gfx_pso_slots, 9);
    gfx_pso_slots[0] = (void *)gfx_pso_qi;
    gfx_pso_slots[1] = (void *)ph_addref;
    gfx_pso_slots[2] = (void *)gfx_pso_release;
    vs_xobj_init_vtable(gfx_pso_pending_slots, 0);
    gfx_pso_pending_slots[0] = (void *)gfx_pso_qi;
    gfx_pso_pending_slots[1] = (void *)ph_addref;
    gfx_pso_pending_slots[2] = (void *)gfx_pso_release;
    return TRUE;
}

static void *wrap_graphics_pso(ID3D12PipelineState *pso) {
    /* A pending wrapper (pso NULL, backend compile deferred) forwards nothing:
     * ID3D12Object calls such as SetName return S_OK until it is ready. */
    InitOnceExecuteOnce(&gfx_pso_vtbl_once, gfx_pso_vtbl_init, NULL, NULL);
    void *obj = vs_xobj_new_shared("d3d12_xs.dll",
                                   pso ? "ID3D12PipelineStateX(graphics)" : "ID3D12PipelineStateX(compiling)",
                                   pso, pso ? gfx_pso_slots : gfx_pso_pending_slots, 0x30 - sizeof(void *));
    if (!obj) return NULL;
    vs_xmeta *m = vs_meta(obj);
    if (!pso) m->def_ret = S_OK;
    return obj;
}

/* Rendezvous of a deferred backend compile (pso_stream.c) with the pending
 * wrapper handed to the title: whichever arrives second attaches the
 * backend PSO and drops the job's wrapper reference. */
typedef struct {
    void *wrapper;
    ID3D12PipelineState *pso;
    volatile LONG arrivals;
    char why[160]; /* failure reason (pso NULL) */
} pending_pso;
/* aux of a pending wrapper whose deferred job failed (not translated): its
 * work is skipped as untranslated, not as still compiling. */
#define PENDING_FAILED ((void *)1)
/* Threads waiting for a pending wrapper to settle (attach or failure). */
static SRWLOCK pending_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE pending_cv = CONDITION_VARIABLE_INIT;
static void pending_attach(pending_pso *p) {
    if (p->pso) InterlockedExchangePointer(&vs_meta(p->wrapper)->real, p->pso);
    else {
        static volatile LONG failed;
        LONG k = InterlockedIncrement(&failed);
        vs_log("d3d12_xs: FAILED deferred graphics PSO %016llx (#%ld): %s; its draws will be skipped",
               (unsigned long long)vs_meta(p->wrapper)->flags, (long)k, p->why[0] ? p->why : "unknown");
        InterlockedExchangePointer(&vs_meta(p->wrapper)->aux, PENDING_FAILED);
    }
    AcquireSRWLockExclusive(&pending_lock);
    ReleaseSRWLockExclusive(&pending_lock);
    WakeAllConditionVariable(&pending_cv);
    gfx_pso_release(p->wrapper);
    HeapFree(GetProcessHeap(), 0, p);
}
static void pending_ready(void *ctx, ID3D12PipelineState *pso) {
    pending_pso *p = ctx;
    p->pso = pso;
    if (!pso) snprintf(p->why, sizeof p->why, "%s", pso_stream_failure());
    if (InterlockedIncrement(&p->arrivals) == 2) pending_attach(p);
}
/* 1: the backend PSO is attached; -1: its job failed; 0: still compiling. */
static int pending_state(void *pso) {
    if (InterlockedCompareExchangePointer(&vs_meta(pso)->real, NULL, NULL)) return 1;
    return InterlockedCompareExchangePointer(&vs_meta(pso)->aux, NULL, NULL) == PENDING_FAILED ? -1 : 0;
}
/* Bound on a draw's wait for a still-compiling graphics PSO:
 * VISPOT_GFX_PSO_WAIT_MS (default 300,000; giant backend compiles take up to
 * ~100 s). Only a compile that never finishes reaches it. */
static DWORD gfx_pso_wait_limit(void) {
    static volatile LONG v = -1;
    LONG r = v;
    if (r < 0) {
        char e[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_GFX_PSO_WAIT_MS", e, sizeof e);
        long x = n && n < sizeof e ? strtol(e, NULL, 10) : 0;
        r = x > 0 ? (LONG)x : 300000;
        InterlockedExchange(&v, r);
    }
    return (DWORD)r;
}
/* The title bound a graphics PSO whose backend compile is deferred: its draws
 * must not be skipped, so the bind waits for the compile (as a dispatch does
 * for a compute PSO). A job still queued is compiled here; the title watchdog
 * is held meanwhile. Returns pending_state() after the wait (0: timed out). */
static volatile LONG gfx_pso_waits;
static volatile LONG64 gfx_pso_wait_ms, gfx_pso_wait_max;
static int pending_wait(void *pso, void *job) {
    int st = pending_state(pso);
    if (st) return st;
    const ULONGLONG t0 = GetTickCount64();
    const DWORD limit = gfx_pso_wait_limit();
    const uint64_t id = vs_meta(pso)->flags;
    title_hold_begin();
    BOOL ran = job && pso_stream_run_now(job);
    ULONGLONG next_note = 10000;
    AcquireSRWLockShared(&pending_lock);
    while (!(st = pending_state(pso))) {
        const ULONGLONG el = GetTickCount64() - t0;
        if (el >= limit) break;
        if (el >= next_note) {
            vs_log("d3d12_xs: draw still waiting %llu s for graphics PSO %016llx (bound %lu s)",
                   (unsigned long long)(el / 1000), (unsigned long long)id, (unsigned long)(limit / 1000));
            next_note += 10000;
        }
        DWORD slice = (DWORD)(limit - el < 1000 ? limit - el : 1000);
        SleepConditionVariableSRW(&pending_cv, &pending_lock, slice, CONDITION_VARIABLE_LOCKMODE_SHARED);
    }
    ReleaseSRWLockShared(&pending_lock);
    title_hold_end();
    const LONG64 ms = (LONG64)(GetTickCount64() - t0);
    LONG w = InterlockedIncrement(&gfx_pso_waits);
    InterlockedAdd64(&gfx_pso_wait_ms, ms);
    for (LONG64 o = gfx_pso_wait_max; ms > o; o = gfx_pso_wait_max)
        if (InterlockedCompareExchange64(&gfx_pso_wait_max, ms, o) == o) break;
    if (!st)
        vs_log("d3d12_xs: TIMEOUT: graphics PSO %016llx still compiling after %lld ms (VISPOT_GFX_PSO_WAIT_MS): "
               "this bind's work is skipped", (unsigned long long)id, (long long)ms);
    else if (ms >= 100 || vs_should_log(w))
        vs_log("d3d12_xs: draw waited %lld ms for graphics PSO %016llx (%s, %s) at %.0f s [waits %ld, mean %.0f, "
               "max %lld ms]", (long long)ms, (unsigned long long)id, ran ? "compiled inline" : "worker",
               st > 0 ? "ready" : "failed", vs_uptime_s(), (long)w, (double)gfx_pso_wait_ms / w,
               (long long)gfx_pso_wait_max);
    return st;
}

/* Hash the shader bytes and decoded state, excluding call-scoped pointers.
 * The root COM identity is significant within one process. */
static uint64_t stream_hash(ID3D12Device *dev, const xbox_gfx_pso *x, uint64_t generation, uint64_t *shader_hash) {
    uint64_t stages[XPSO_STAGES * 2] = {0};
    for (unsigned i = 0; i < XPSO_STAGES; ++i) {
        stages[2 * i] = x->stage[i].BytecodeLength;
        if (x->stage[i].pShaderBytecode)
            stages[2 * i + 1] = fnv1a(x->stage[i].pShaderBytecode, x->stage[i].BytecodeLength);
    }
    *shader_hash = fnv1a((const uint8_t *)stages, sizeof stages);
    xbox_gfx_pso state;
    memcpy(&state, x, sizeof state);
    memset(state.stage, 0, sizeof state.stage);
    state.input_layout.pInputElementDescs = NULL;
    uint64_t hash[5] = {(uintptr_t)dev, *shader_hash, fnv1a((const uint8_t *)&state, sizeof state), 0, generation};
    if (x->input_layout.pInputElementDescs && x->input_layout.NumElements <= 32) {
        for (UINT i = 0; i < x->input_layout.NumElements; ++i) {
            const D3D12_INPUT_ELEMENT_DESC *e = &x->input_layout.pInputElementDescs[i];
            const UINT fields[] = {e->SemanticIndex, e->Format, e->InputSlot, e->AlignedByteOffset,
                e->InputSlotClass, e->InstanceDataStepRate};
            hash[3] = hash[3] * 1099511628211ull ^ fnv1a((const uint8_t *)fields, sizeof fields);
            if (e->SemanticName)
                hash[3] = hash[3] * 1099511628211ull ^
                    fnv1a((const uint8_t *)e->SemanticName, strlen(e->SemanticName));
        }
    }
    return fnv1a((const uint8_t *)hash, sizeof hash);
}

/* A bounded process-local stream cache. Backend COM objects have one cache
 * reference, and callers receive independent Xbox wrappers on a hit. */
typedef struct {
    uint64_t key;
    ID3D12PipelineState *pso;
    char failure[384];
} gfx_cache_entry;
static gfx_cache_entry gfx_cache[1024];
static SRWLOCK gfx_cache_lock = SRWLOCK_INIT;

static HRESULT cached_graphics(ID3D12Device *dev, const xbox_gfx_pso *x, uint64_t key,
                               ID3D12PipelineState **out, const char **reason,
                               char failure[384], BOOL *hit, pending_pso *pending) {
    if (!key) return pso_stream_create_graphics_async(dev, x, out, reason, pending_ready, pending);
    gfx_cache_entry *entry = &gfx_cache[key % (sizeof gfx_cache / sizeof *gfx_cache)];
    AcquireSRWLockShared(&gfx_cache_lock);
    if (entry->key == key) {
        *hit = TRUE;
        *out = entry->pso;
        if (*out) ID3D12PipelineState_AddRef(*out);
        else {
            memcpy(failure, entry->failure, sizeof entry->failure);
            *reason = failure;
        }
        ReleaseSRWLockShared(&gfx_cache_lock);
        return *out ? S_OK : E_NOTIMPL;
    }
    ReleaseSRWLockShared(&gfx_cache_lock);

    HRESULT hr = pso_stream_create_graphics_async(dev, x, out, reason, pending_ready, pending);
    if (hr == S_FALSE) return hr; /* compiling on a worker: not cached */
    /* Backend failures and process configuration errors may be transient. */
    if (FAILED(hr) && (hr != E_NOTIMPL || strncmp(*reason, "emit: ", 6))) return hr;
    AcquireSRWLockExclusive(&gfx_cache_lock);
    ID3D12PipelineState *evicted = entry->pso;
    entry->key = key;
    entry->pso = *out;
    if (*out) ID3D12PipelineState_AddRef(*out);
    else snprintf(entry->failure, sizeof entry->failure, "%s", *reason);
    ReleaseSRWLockExclusive(&gfx_cache_lock);
    if (evicted) ID3D12PipelineState_Release(evicted);
    return hr;
}

/* Test hook (tests/win/d3d12_pending_pso.c): VISPOT_TEST_DEFER_GFX_MS=<ms>
 * builds slot-86 PSOs as plain desktop pipelines from their portable stages
 * and hands them to the pending wrapper <ms> later from another thread, as a
 * deferred backend compile would; VISPOT_TEST_DEFER_GFX_FAIL=1 hands over a
 * failure instead. Exercises the bind-time wait without a native mesh
 * compile. Unset (always, outside the test), it costs one cached check. */
typedef struct {
    pending_pso *p;
    ID3D12PipelineState *pso;
    DWORD ms;
} test_defer;
static DWORD WINAPI test_defer_thread(void *arg) {
    test_defer *t = arg;
    Sleep(t->ms);
    pending_pso *p = t->p;
    p->pso = t->pso;
    if (!p->pso) snprintf(p->why, sizeof p->why, "VISPOT_TEST_DEFER_GFX_FAIL");
    HeapFree(GetProcessHeap(), 0, t);
    if (InterlockedIncrement(&p->arrivals) == 2) pending_attach(p);
    return 0;
}
static DWORD test_defer_ms(void) {
    static volatile LONG v = -1;
    LONG r = v;
    if (r < 0) {
        char e[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_TEST_DEFER_GFX_MS", e, sizeof e);
        long x = n && n < sizeof e ? strtol(e, NULL, 10) : 0;
        r = x > 0 ? (LONG)x : 0;
        InterlockedExchange(&v, r);
    }
    return (DWORD)r;
}
static HRESULT test_defer_create(ID3D12Device *dev, const xbox_gfx_pso *x, pending_pso *pending, DWORD ms,
                                 const char **reason) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g;
    pso_stream_to_desktop(x, &g);
    ID3D12PipelineState *pso = NULL;
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(dev, &g, &IID_ID3D12PipelineState, (void **)&pso);
    if (FAILED(hr)) {
        *reason = "VISPOT_TEST_DEFER_GFX_MS: desktop create failed";
        return hr;
    }
    if (GetEnvironmentVariableA("VISPOT_TEST_DEFER_GFX_FAIL", NULL, 0)) {
        ID3D12PipelineState_Release(pso);
        pso = NULL;
    }
    test_defer *t = HeapAlloc(GetProcessHeap(), 0, sizeof *t);
    if (!t) {
        if (pso) ID3D12PipelineState_Release(pso);
        return E_OUTOFMEMORY;
    }
    *t = (test_defer){pending, pso, ms};
    HANDLE th = CreateThread(NULL, 0, test_defer_thread, t, 0, NULL);
    if (!th) {
        if (pso) ID3D12PipelineState_Release(pso);
        HeapFree(GetProcessHeap(), 0, t);
        return E_OUTOFMEMORY;
    }
    CloseHandle(th);
    return S_FALSE;
}

/* VISPOT_PSO_DUMP=<id>[,<id>...] (diagnostics): writes the native stages of
 * slot-86 PSOs with those run-stable shader ids (the id DispatchMesh logs) to
 * .cache/pso-dump/<id>-<stage>.bin for offline translation. Small samples only. */
int id_listed(const char *var, uint64_t id) {
    char list[512];
    DWORD n = GetEnvironmentVariableA(var, list, sizeof list);
    if (!n || n >= sizeof list) return 0;
    for (char *p = list; *p;) {
        char *end;
        unsigned long long v = strtoull(p, &end, 16);
        if (end == p) break;
        if (v == id) return 1;
        p = *end ? end + 1 : end;
    }
    return 0;
}
void pso_dump_stages(const xbox_gfx_pso *x, uint64_t id) {
    static const char *const kind[XPSO_STAGES] = {"vs", "ps", "ds", "hs", "gs"};
    char dir[MAX_PATH], path[MAX_PATH + 64];
    DWORD n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", dir, sizeof dir);
    if (!n || n >= sizeof dir - 64 || dir[0] != '/') return;
    snprintf(path, sizeof path, "Z:%s/../pso-dump", dir);
    CreateDirectoryA(path, NULL);
    for (unsigned i = 0; i < XPSO_STAGES; ++i) {
        if (!x->stage[i].pShaderBytecode || !x->stage[i].BytecodeLength) continue;
        snprintf(path, sizeof path, "Z:%s/../pso-dump/%016llx-%s.bin", dir, (unsigned long long)id, kind[i]);
        HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f == INVALID_HANDLE_VALUE) continue;
        DWORD w;
        WriteFile(f, x->stage[i].pShaderBytecode, (DWORD)x->stage[i].BytecodeLength, &w, NULL);
        CloseHandle(f);
    }
    vs_log("d3d12_xs: dumped native stages of PSO id %016llx (mesh %d)", (unsigned long long)id, x->mesh);
}

/* Device +0x2b0 (slot 86): Scarlett graphics stream with native VS/PS. */
static _Thread_local int trace_variant_fallback;
static HRESULT WINAPI dev_create_pso_stream_x(void *obj, const D3D12_PIPELINE_STATE_STREAM_DESC *d, const GUID *iid,
                                              void **out) {
    if (!out || !d) return E_INVALIDARG;
    *out = NULL;
    xbox_gfx_pso x;
    const char *reason = "unrecognized stream";
    static volatile LONG decoded, translated, fallback;
    HRESULT hr = E_NOTIMPL;
    uint64_t stream = 0, shaders = 0;
    BOOL cache_hit = FALSE;
    char failure[384];
    BOOL trace = GetEnvironmentVariableA("VISPOT_PSO_STREAM_TRACE", NULL, 0) != 0;
    if (pso_stream_decode(d->pPipelineStateSubobjectStream, d->SizeInBytes, &x)) {
        LONG k = InterlockedIncrement(&decoded);
        if (k <= 8 || vs_should_log(k)) {
            char line[1024];
            pso_stream_describe(&x, line, sizeof line);
            vs_log("d3d12_xs: graphics PSO stream #%ld%s: %s", k, trace_variant_fallback ? " (after slot 55)" : "", line);
        }
        uint64_t generation = 0;
        UINT gen_size = sizeof generation;
        if (x.root_signature)
            ID3D12RootSignature_GetPrivateData((ID3D12RootSignature *)x.root_signature,
                                               &gfx_root_generation_key, &gen_size, &generation);
        BOOL dump = GetEnvironmentVariableA("VISPOT_PSO_DUMP", NULL, 0) != 0;
        if (trace || generation || dump) stream = stream_hash(vs_real(obj), &x, generation, &shaders);
        if (dump && id_listed("VISPOT_PSO_DUMP", shaders)) pso_dump_stages(&x, shaders);
        ID3D12PipelineState *pso = NULL;
        pending_pso *pending = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *pending);
        if (!pending) return E_OUTOFMEMORY;
        const DWORD defer_ms = test_defer_ms();
        hr = defer_ms ? test_defer_create(vs_real(obj), &x, pending, defer_ms, &reason)
                      : cached_graphics(vs_real(obj), &x, generation ? stream : 0, &pso, &reason, failure,
                                        &cache_hit, pending);
        if (trace && cache_hit) vs_log("d3d12_xs: slot 86 stream cache hit %016llx", (unsigned long long)stream);
        if (hr == S_FALSE) {
            /* Deferred backend compile: a pending wrapper now, attached later. */
            void *wrapper = wrap_graphics_pso(NULL);
            if (!wrapper) { /* the job still arrives: give it a wrapper of its own to drop */
                pending->wrapper = wrap_graphics_pso(NULL);
                if (InterlockedIncrement(&pending->arrivals) == 2) pending_attach(pending);
                return E_OUTOFMEMORY;
            }
            vs_meta(wrapper)->flags = shaders;
            vs_meta(wrapper)->aux = pending; /* identifies its job at first bind */
            ph_addref(wrapper); /* the job's reference */
            pending->wrapper = wrapper;
            if (InterlockedIncrement(&pending->arrivals) == 2) pending_attach(pending);
            hr = gfx_pso_qi(wrapper, iid ? iid : &IID_ID3D12PipelineState, out);
            gfx_pso_release(wrapper);
            trace_variant_fallback = 0;
            return hr;
        }
        HeapFree(GetProcessHeap(), 0, pending);
        if (SUCCEEDED(hr)) {
            void *wrapper = wrap_graphics_pso(pso);
            if (!wrapper) {
                ID3D12PipelineState_Release(pso);
                return E_OUTOFMEMORY;
            }
            vs_meta(wrapper)->flags = shaders; /* run-stable id (VISPOT_DRAW_FP) */
            hr = gfx_pso_qi(wrapper, iid ? iid : &IID_ID3D12PipelineState, out);
            gfx_pso_release(wrapper);
            trace_variant_fallback = 0;
            if (SUCCEEDED(hr)) {
                LONG n = InterlockedIncrement(&translated);
                if (vs_should_log(n) || GetEnvironmentVariableA("VISPOT_PSO_STREAM_TRACE", NULL, 0))
                    vs_log("d3d12_xs: slot 86 backend graphics PSO #%ld stream=%016llx shaders=%016llx", n,
                           (unsigned long long)stream, (unsigned long long)shaders);
            }
            return hr;
        }
    }
    LONG n = InterlockedIncrement(&fallback);
    if (vs_should_log(n) || GetEnvironmentVariableA("VISPOT_PSO_STREAM_TRACE", NULL, 0))
        vs_log("d3d12_xs: slot 86 graphics placeholder #%ld stream=%016llx shaders=%016llx: %s (%#lx)",
               n, (unsigned long long)stream, (unsigned long long)shaders, reason, (unsigned long)hr);
    trace_variant_fallback = 0;
    *out = placeholder_pso("stream(+0x2b0)", NULL, 0);
    if (*out) {
        LONG k = n < (LONG)(sizeof stream_why / sizeof *stream_why) ? n : 0;
        if (k) snprintf(stream_why[k], sizeof stream_why[k], "%s", reason);
        vs_meta(*out)->flags = (uint64_t)(strstr(reason, "mesh") ? PH_KIND_MESH : PH_KIND_STREAM) | (uint64_t)k << 8;
    }
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* Device slot 55 requests a variant of an existing PSO. The title tests the
 * output pointer and builds a complete slot 86 stream if no variant exists. */
static HRESULT WINAPI dev_create_pso_x55(void *obj, void *base, UINT count, const void *overrides, const GUID *iid,
                                         void **out) {
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (GetEnvironmentVariableA("VISPOT_PSO_STREAM_TRACE", NULL, 0)) trace_variant_fallback = 1;
    static volatile LONG calls;
    VS_LOG_ONCE_PER_POW2(calls, "UNIMPL d3d12_xs.dll!CreatePipelineStateX[55] (%u overrides): requesting full stream", count);
    return E_NOTIMPL;
}

/* Device +0x218 (slot 67): Xbox pipeline creation (desc, IID_ID3D12PipelineState, out);
 * desc layout not yet confirmed (graphics PSO with native shaders): placeholder. */
/* Xbox native pipelines (device slots 57 / 67). Layout probe: logs the caller,
 * the descriptor and the blocks it points to (first calls only). */
static void hexlog_all(const char *what, const void *p, size_t n) {
    char tag[64];
    for (size_t o = 0; o < n; o += 64) {
        snprintf(tag, sizeof tag, "%.40s+%#x", what, (unsigned)o);
        hexlog(tag, (const uint8_t *)p + o, n - o < 64 ? n - o : 64);
    }
}
static void hex16(const uint8_t d[16], char out[33]) {
    for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}
/* First draw of each distinct slot-57 PSO into the present target: what it is. */
static void xnative_describe_present_draw(void *obj) {
    uint32_t k = draw_state(obj)->native_serial;
    static volatile LONG seen[NGFX_MAX / 32];
    const uint64_t *q = ngfx_desc(k);
    if (!q || (InterlockedOr(&seen[k / 32], 1L << (k % 32)) & (1L << (k % 32)))) return;
    uint8_t vd[16] = {0}, pd[16] = {0};
    char vs[33], ps[33];
    /* q[5..8] PS, q[9..12] VS (analysis/native-pso.md). */
    hex16(ngfx_code_digest(q[9], q[10], vd) ? vd : (uint8_t[16]){0}, vs);
    hex16(ngfx_code_digest(q[5], q[6], pd) ? pd : (uint8_t[16]){0}, ps);
    vs_log("d3d12_xs: present-target slot-57 PSO #%u: state %#llx B, VS %#llx B digest %s (bind %#llx B), PS %#llx B digest %s (bind %#llx B)",
           k, (unsigned long long)q[2], (unsigned long long)q[10], vs, (unsigned long long)q[12], (unsigned long long)q[6], ps,
           (unsigned long long)q[8]);
    if (GetEnvironmentVariableA("VISPOT_NATIVE_PROBE", NULL, 0)) {
        static const char *names[] = {"state", "iface", "psbind", "vsbind"};
        static const int idx[] = {1, 3, 7, 11};
        for (int i = 0; i < 4; i++)
            if (q[idx[i]] && q[idx[i] + 1] <= 0x1000) hexlog_all(names[i], (const void *)(uintptr_t)q[idx[i]], (size_t)q[idx[i] + 1]);
    }
}
static volatile LONG xnative_binds[2], xnative_dispatch[2], xnative_draw[2];
static void xnative_probe(int slot, const void *d, void *ret) {
    /* VISPOT_NATIVE_PROBE=1: dump the first descriptors and their metadata
     * blocks (never the code) for reverse engineering. */
    static volatile LONG n[2];
    if (!d || !GetEnvironmentVariableA("VISPOT_NATIVE_PROBE", NULL, 0) || InterlockedIncrement(&n[slot == 57]) > 12) return;
    vs_log("d3d12_xs: native PSO slot %d caller=%p", slot, ret);
    hexlog_all("  desc", d, slot == 57 ? 0xa0 : 0x48);
    const uint64_t *q = d;
    /* metadata blocks only (pairs ptr,size); code blocks (5, 9) are not logged */
    for (int i = 1; i < 18; i += 2) {
        if (i == 5 || i == 9 || !q[i] || q[i + 1] > 0x1000) continue;
        char tag[48];
        snprintf(tag, sizeof tag, "  q[%d]", i);
        hexlog_all(tag, (const void *)(uintptr_t)q[i], (size_t)q[i + 1]);
    }
}
static volatile LONG xnative_made[2], xnative_failed[2];
static char xnative_why[4096][96];
static HRESULT native_pso(ID3D12Device *dev, int slot, const void *d, void **out, void *ret) {
    if (!out) return E_INVALIDARG;
    xnative_probe(slot, d, ret);
    if (d && slot == 67 && (*out = vkx_create_compute_pso_native(d))) {
        LONG k = InterlockedIncrement(&xnative_made[0]);
        if (vs_should_log(k))
            vs_log("d3d12_xs: native PSO slot 67 translated #%ld [placeholders %ld]", k, (long)xnative_failed[0]);
        return S_OK;
    }
    LONG k = InterlockedIncrement(&xnative_failed[slot == 57]);
    if (vs_should_log(k)) {
        if (slot == 57)
            vs_log("d3d12_xs: native graphics PSO #%ld registered for draw-time translation", k);
        else
            vs_log("d3d12_xs: native PSO slot 67 placeholder #%ld [translated %ld]", k, (long)xnative_made[0]);
    }
    *out = placeholder_pso(slot == 67 ? "native(+0x218)" : "native(+0x1c8)", NULL, 0);
    /* flags: slot | placeholder serial << 8; the reason is kept for bind diagnostics. */
    if (*out) vs_meta(*out)->flags = (uint64_t)slot | (uint64_t)k << 8;
    if (slot == 57 && d && dev) ngfx_record(dev, (uint32_t)k, d);
    if (slot == 67 && k < (LONG)(sizeof xnative_why / sizeof *xnative_why))
        snprintf(xnative_why[k], sizeof xnative_why[k], "%s", vkx_last_reject());
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI dev_create_pso_x67(void *obj, const void *d, const GUID *iid, void **out) {
    return native_pso(vs_real(obj), 67, d, out, __builtin_return_address(0));
}
static HRESULT WINAPI dev_create_pso_x57(void *obj, const void *d, const GUID *iid, void **out) {
    return native_pso(vs_real(obj), 57, d, out, __builtin_return_address(0));
}

/* Device slot 41 CreateCommandSignature: Xbox adds indirect argument types the
 * backend rejects (observed type 105). Such signatures become placeholders and
 * ExecuteIndirect with them is skipped and counted. */
static const char placeholder_sig_tag[] = "placeholder-sig";
static int is_placeholder_sig(void *o) {
    return o && *(void ***)o == vs_meta(o)->slots && vs_meta(o)->user == (void *)placeholder_sig_tag;
}
static const GUID draw_only_signature_key = {0x40956b09, 0xce2f, 0x4abd, {0xb9, 0x75, 0xd1, 0x92, 0xc4, 0x54, 0x89, 0xa2}};

/* Single-argument signatures: {argument type, byte stride, DispatchL2 flags}
 * (backend signatures: private data; placeholders: sig_info). */
static const GUID indirect_signature_key = {0x53c6f5ce, 0x7cc0, 0x4ff9, {0xbc, 0x21, 0x95, 0x63, 0x5c, 0xd3, 0x1c, 0xce}};
typedef struct { UINT type, stride, flags; } sig_info;
static int signature_info(void *sig, sig_info *out) {
    if (!sig) return 0;
    if (is_placeholder_sig(sig)) {
        const sig_info *i = vs_meta(sig)->aux;
        if (!i) return 0;
        *out = *i;
        return 1;
    }
    UINT size = sizeof *out;
    return SUCCEEDED(ID3D12CommandSignature_GetPrivateData((ID3D12CommandSignature *)sig, &indirect_signature_key,
                                                           &size, out)) && size == sizeof *out;
}

static HRESULT WINAPI dev_create_command_signature(void *obj, const D3D12_COMMAND_SIGNATURE_DESC *d, void *rs,
                                                   const GUID *iid, void **out) {
    HRESULT hr = ID3D12Device_CreateCommandSignature((ID3D12Device *)vs_real(obj), d, rs, iid, out);
    sig_info info = {0};
    if (d && d->NumArgumentDescs == 1 && d->pArgumentDescs) {
        info.type = d->pArgumentDescs[0].Type;
        info.stride = d->ByteStride;
        /* DispatchL2.Flags: the union after Type (d3d12_xs.h D3D12_INDIRECT_ARGUMENT_DESC). */
        if (info.type == XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_L2)
            info.flags = ((const UINT *)&d->pArgumentDescs[0])[1];
    }
    if (SUCCEEDED(hr)) {
        if (out && *out && info.stride)
            ID3D12CommandSignature_SetPrivateData((ID3D12CommandSignature *)*out, &indirect_signature_key,
                                                  sizeof info, &info);
        if (out && *out && d && d->NumArgumentDescs == 1 &&
            (d->pArgumentDescs[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ||
             d->pArgumentDescs[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ||
             d->pArgumentDescs[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
            /* 1 = draw, 2 = mesh dispatch (stride logged at first use). */
            const UINT draw_only = d->pArgumentDescs[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH ? 2 : 1;
            if (draw_only == 2)
                vs_log("d3d12_xs: CreateCommandSignature(mesh dispatch, stride=%u)", d->ByteStride);
            ID3D12CommandSignature_SetPrivateData((ID3D12CommandSignature *)*out, &draw_only_signature_key,
                                                  sizeof draw_only, &draw_only);
        }
        return hr;
    }
    if (!out || !d) return hr;
    char types[128] = "";
    size_t o = 0;
    for (UINT i = 0; i < d->NumArgumentDescs && o + 8 < sizeof types; i++)
        o += (size_t)snprintf(types + o, sizeof types - o, "%u ", d->pArgumentDescs[i].Type);
    vs_log("d3d12_xs: CreateCommandSignature(stride=%u, types=[%s]) backend -> %#lx: placeholder", d->ByteStride,
           types, (unsigned long)hr);
    void *p = vs_xobj_new("d3d12_xs.dll", "ID3D12CommandSignatureX(placeholder)", NULL, 0, 0x100);
    if (!p) return E_OUTOFMEMORY;
    vs_meta(p)->user = (void *)placeholder_sig_tag;
    if (info.stride) { /* e.g. DISPATCH_L2: executable for translated RDNA2 compute PSOs */
        sig_info *keep = HeapAlloc(GetProcessHeap(), 0, sizeof *keep);
        if (keep) *keep = info;
        vs_meta(p)->aux = keep;
        vs_log("d3d12_xs: placeholder signature %p: type %u stride %u flags %#x", p, info.type, info.stride,
               info.flags);
    }
    vs_meta(p)->slots[0] = (void *)ph_qi;
    vs_meta(p)->slots[1] = (void *)ph_addref;
    vs_meta(p)->slots[2] = (void *)ph_release;
    vs_meta(p)->def_ret = S_OK;
    *out = p;
    return S_OK;
}

static HRESULT WINAPI dev_create_graphics_pso(void *obj, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d,
                                              const GUID *iid, void **out) {
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState((ID3D12Device *)vs_real(obj), d, iid, out);
    if (SUCCEEDED(hr) || !out) return hr;
    *out = placeholder_pso("graphics", d->VS.pShaderBytecode, d->VS.BytecodeLength);
    if (*out) vs_meta(*out)->flags = PH_KIND_GRAPHICS;
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* List: SetPipelineState (25) and the work it gates (12 Draw, 13 DrawIndexed,
 * 14 Dispatch, 59 ExecuteIndirect). */
static void WINAPI list_set_pso(void *obj, void *pso) {
    vs_xmeta *m = vs_meta(obj);
    m->flags &= ~(LIST_FLAG_GRAPHICS_PSO | LIST_FLAG_NATIVE57 | LIST_FLAG_PENDING_PSO);
    list_draw_state *state = draw_state(obj);
    state->native_bound = NULL;
    state->native_slot = 0;
    state->native_serial = 0;
    state->ph_serial = 0;
    state->builder.root = 0;
    state->slot86 = NULL;
    vkx_graphics_set_pso(obj, NULL);
    /* The separate vkexec compute PSOs only run through list_dispatch. */
    if (vkx_is_pso(pso)) {
        static volatile LONG binds;
        VS_LOG_ONCE_PER_POW2(binds, "d3d12_xs: RDNA2 compute PSO #%u bound", vkx_pso_serial(pso));
        m->flags |= LIST_FLAG_RDNA2_PSO | LIST_FLAG_UNTRANSLATED_PSO;
        vkx_list_set_pso(obj, pso);
        return;
    }
    if (m->flags & LIST_FLAG_RDNA2_PSO) { m->flags &= ~LIST_FLAG_RDNA2_PSO; vkx_list_set_pso(obj, NULL); }
    if (is_placeholder_pso(pso)) {
        m->flags |= LIST_FLAG_UNTRANSLATED_PSO;
        int ns = (int)(vs_meta(pso)->flags & 0xff);
        uint32_t serial = (uint32_t)(vs_meta(pso)->flags >> 8);
        state->native_slot = ns;
        state->native_serial = ns == 57 ? serial : 0;
        state->ph_serial = serial;
        if (ns == 57) m->flags |= LIST_FLAG_NATIVE57;
        if (ns == 57 || ns == 67) {
            LONG k = InterlockedIncrement(&xnative_binds[ns == 57]);
            if (vs_should_log(k)) vs_log("d3d12_xs: native PSO slot %d bound #%ld (caller %p)", ns, k, __builtin_return_address(0));
            /* First bind of each distinct slot-67 placeholder: why it is one. */
            static volatile LONG seen[4096 / 32];
            if (ns == 67 && serial < 4096 && !(InterlockedOr(&seen[serial / 32], 1L << (serial % 32)) & (1L << (serial % 32))))
                vs_log("d3d12_xs: native PSO slot 67 placeholder #%u bound: %s", serial, xnative_why[serial]);
        }
        if ((ns == PH_KIND_STREAM || ns == PH_KIND_MESH) && serial && serial < 8192) {
            static volatile LONG seen86[8192 / 32];
            if (!(InterlockedOr(&seen86[serial / 32], 1L << (serial % 32)) & (1L << (serial % 32))))
                vs_log("d3d12_xs: slot 86 placeholder #%u bound: %s", serial, stream_why[serial]);
        }
        return;
    }
    if (pso && builder_requested() && !is_graphics_pso(pso)) {
        bvh_builder_pso metadata;
        UINT bytes = sizeof metadata;
        if (SUCCEEDED(ID3D12PipelineState_GetPrivateData((ID3D12PipelineState *)pso, &builder_pso_key, &bytes, &metadata)) &&
            bytes == sizeof metadata && metadata.root) {
            state->builder = metadata;
            m->flags |= LIST_FLAG_UNTRANSLATED_PSO; /* only the dedicated dispatch path may run */
            ID3D12GraphicsCommandList_SetPipelineState((ID3D12GraphicsCommandList *)m->real, pso);
            return;
        }
    }
    if (is_graphics_pso(pso) && !vs_real(pso)) {
        /* Backend compile deferred to a worker: wait for it (compiling it
         * here if still queued). Only a failed compile, or one past the
         * wait bound, skips its work. */
        int ready = pending_state(pso);
        void *job = NULL;
        if (!ready) {
            job = InterlockedCompareExchangePointer(&vs_meta(pso)->aux, NULL, NULL);
            if (job != PENDING_FAILED) job = InterlockedCompareExchangePointer(&vs_meta(pso)->aux, NULL, job);
            else job = NULL;
            ready = pending_wait(pso, job);
        }
        if (ready <= 0) {
            m->flags |= LIST_FLAG_UNTRANSLATED_PSO;
            state->native_slot = PH_KIND_MESH;
        }
        if (ready < 0) {
            static volatile LONG failed_binds;
            LONG k = InterlockedIncrement(&failed_binds);
            if (vs_should_log(k))
                vs_log("d3d12_xs: FAILED deferred graphics PSO %016llx bound #%ld: work skipped",
                       (unsigned long long)vs_meta(pso)->flags, (long)k);
            return;
        }
        if (!ready) {
            m->flags |= LIST_FLAG_PENDING_PSO;
            LONG pb = InterlockedIncrement(&st[ST_PENDING_BIND]);
            if (vs_should_log(pb))
                vs_log("d3d12_xs: graphics PSO %016llx still compiling past the wait bound at bind #%ld at %.0f s: "
                       "work skipped (so far %ld draws, %ld indirect)", (unsigned long long)vs_meta(pso)->flags,
                       (long)pb, vs_uptime_s(), (long)st[ST_PENDING_DRAW], (long)st[ST_PENDING_IND]);
            return;
        }
    }
    m->flags &= ~LIST_FLAG_UNTRANSLATED_PSO;
    if (is_graphics_pso(pso)) {
        state->slot86 = vs_real(pso);
        state->slot86_id = vs_meta(pso)->flags;
        static volatile LONG binds;
        VS_LOG_ONCE_PER_POW2(binds, "d3d12_xs: slot 86 graphics PSO bind (list=%p)", obj);
        m->flags |= LIST_FLAG_GRAPHICS_PSO;
        pso = vs_real(pso);
        vkx_graphics_set_pso(obj, pso);
    }
    ID3D12GraphicsCommandList_SetPipelineState((ID3D12GraphicsCommandList *)m->real, pso);
}
static void xnative_count(void *obj, int draw) {
    int ns = draw_state(obj)->native_slot;
    if (ns != 57 && ns != 67) return;
    volatile LONG *c = draw ? &xnative_draw[ns == 57] : &xnative_dispatch[ns == 57];
    LONG k = InterlockedIncrement(c);
    if (vs_should_log(k)) vs_log("d3d12_xs: native PSO slot %d %s skipped #%ld", ns, draw ? "draw" : "dispatch", k);
}
static int skip_work(void *obj) {
    if (!(vs_meta(obj)->flags & LIST_FLAG_UNTRANSLATED_PSO)) return 0;
    LONG n = InterlockedIncrement(&skipped_work);
    if (vs_should_log(n)) vs_log("d3d12_xs: skipped %ld draws/dispatches with untranslated pipelines", n);
    return 1;
}
/* GPU crumbs: record skipped work (CPU only) so a hang report lists what
 * VIspot dropped before the stuck item of the same list. */
static void crumb_skip(void *obj, const char *what, UINT x, UINT y, UINT z) {
    if (!vkx_crumbs_on()) return;
    const list_draw_state *st = draw_state(obj);
    uint64_t f = vs_meta(obj)->flags, id = 0;
    uint32_t serial = 0;
    const char *why = what;
    if (f & LIST_FLAG_RDNA2_PSO) {
        id = vkx_list_pso_id(obj, &serial);
        if (!why) why = vkx_last_skip();
        if (!why) why = "RDNA2 work skipped";
    } else if (f & LIST_FLAG_GRAPHICS_PSO) {
        id = st->slot86_id;
    } else if (f & LIST_FLAG_UNTRANSLATED_PSO) {
        serial = st->ph_serial;
        if (!why && st->native_slot == 67 && serial < 4096 && xnative_why[serial][0]) why = xnative_why[serial];
        if (!why) why = st->native_slot == 57 ? "slot-57 placeholder" : st->native_slot == 67 ? "slot-67 placeholder"
                                                                                                  : "placeholder PSO";
        if (st->native_slot == 57) id = ngfx_stable_id(serial);
    }
    vkx_crumb_skip(obj, why ? why : "skipped", id, serial, x, y, z);
}
static int skip_draw_inner(void *obj);
static int skip_draw_native(void *obj);
/* VISPOT_DRAW_FP=<first present>: fingerprint every draw of 3 frames. */
static _Thread_local int fp_draw;
static _Thread_local int fp_force; /* VISPOT_MESH_TRACE: table dump of this draw */
static _Thread_local uint64_t fp_tables_h, fp_consts_h;
/* VISPOT_UI_PROBE=<present#>: bisect where the interface target (a
 * 3840x2160 RGBA8 non-present render target, locked to the first one drawn
 * from that present on) loses its content. Frame A is the first frame with a
 * draw into it: probes after its ClearRenderTargetView, after UI draws 1 and
 * 2 (RECTLIST-expanded draws count), the frame's UI draw count, and a state
 * dump of UI draws 1-4 (frame B: 1-2). Frame B (the next present):
 * after its last UI draw (frame A's count; the count is logged again) and
 * before the composite (first present-target draw). Copies go into
 * readbacks inside the title's lists; each reports its non-zero texels 30
 * presents later. */
enum { UIP_CLEAR, UIP_DRAW1, UIP_DRAW2, UIP_DRAWLAST, UIP_COMPOSITE, UIP_N };
static const char *const uip_name[UIP_N] = {"after clear", "after UI draw 1", "after UI draw 2", "after last UI draw",
                                            "before composite"};
static volatile LONG64 uip_frame_a = -1; /* present count of frame A */
static volatile LONG uip_count_a, uip_count_b;
static void *volatile ui_rt;
static void *volatile ui_locked; /* the interface target the armed probes follow */
/* Host-visible memory is nearly exhausted by the title's own heaps (a second
 * full 33 MB readback fails with E_OUTOFMEMORY), so each probe copies
 * UIP_BANDS evenly spaced bands of UIP_BAND_ROWS full-width rows. */
enum { UIP_BANDS = 8, UIP_BAND_ROWS = 16 };
static struct {
    ID3D12Resource *rb;
    UINT pitch, width;
    LONG64 at;
} uip[UIP_N];
static volatile LONG uip_taken[UIP_N];
static LONG64 ui_probe_at(void) {
    static LONG64 at = -2;
    if (at == -2) {
        char v[24];
        DWORD n = GetEnvironmentVariableA("VISPOT_UI_PROBE", v, sizeof v);
        at = n && n < sizeof v ? _atoi64(v) : -1;
    }
    return at;
}
static int ui_probe_frame(void) { /* armed from that present on; each point fires once */
    LONG64 at = ui_probe_at();
    return at >= 0 && d3d12_present_count >= at;
}
static int ui_is_interface(void *res) {
    if (!res || present_is_source(res)) return 0;
    D3D12_RESOURCE_DESC d;
    ((ID3D12Resource *)res)->lpVtbl->GetDesc((ID3D12Resource *)res, &d);
    return d.Width == 3840 && d.Height == 2160 && d.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
}
static void ui_probe_note_rt(void *res) {
    if (ui_probe_at() >= 0 && ui_is_interface(res)) ui_rt = res;
}
static void ui_probe_report(void) {
    for (int k = 0; k < UIP_N; k++) {
        if (!uip[k].rb || d3d12_present_count < uip[k].at + 30) continue;
        BYTE *data = NULL;
        D3D12_RANGE r = {0, (SIZE_T)uip[k].pitch * UIP_BAND_ROWS * UIP_BANDS};
        if (SUCCEEDED(ID3D12Resource_Map(uip[k].rb, 0, &r, (void **)&data)) && data) {
            uint64_t rgb = 0, alpha = 0, total = 0;
            char bands[UIP_BANDS * 5 + 1], *bp = bands;
            for (UINT band = 0; band < UIP_BANDS; band++) {
                uint64_t brgb = 0, btotal = 0;
                for (UINT y = band * UIP_BAND_ROWS; y < (band + 1) * UIP_BAND_ROWS; y++) {
                    const uint32_t *row = (const uint32_t *)(data + (SIZE_T)y * uip[k].pitch);
                    for (UINT x = 0; x < uip[k].width; x += 2, total++, btotal++) {
                        brgb += (row[x] & 0xffffffu) != 0;
                        alpha += (row[x] >> 24) != 0;
                    }
                }
                rgb += brgb;
                bp += sprintf(bp, " %3u", (unsigned)(100 * brgb / (btotal ? btotal : 1)));
            }
            vs_log("d3d12_xs: UI probe %d (%s, present %lld): rgb-nonzero %.3f%% alpha-nonzero %.3f%% "
                   "(rgb%% per band top..bottom:%s)",
                   k, uip_name[k], (long long)uip[k].at, 100.0 * rgb / (total ? total : 1),
                   100.0 * alpha / (total ? total : 1), bands);
            ID3D12Resource_Unmap(uip[k].rb, 0, NULL);
        }
        ID3D12Resource_Release(uip[k].rb);
        uip[k].rb = NULL;
    }
}
static void ui_probe_capture(void *obj, int k, ID3D12Resource *src, D3D12_RESOURCE_STATES state) {
    if (!src || InterlockedCompareExchange(&uip_taken[k], 1, 0)) return;
    ID3D12Device *dev = NULL;
    if (FAILED(ID3D12Resource_GetDevice(src, &IID_ID3D12Device, (void **)&dev))) {
        vs_log("d3d12_xs: UI probe %d (%s): GetDevice failed", k, uip_name[k]);
        return;
    }
    D3D12_RESOURCE_DESC d;
    src->lpVtbl->GetDesc(src, &d);
    uip[k].width = (UINT)d.Width;
    uip[k].pitch = ((UINT)d.Width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    UINT64 band_bytes = (UINT64)uip[k].pitch * UIP_BAND_ROWS, bytes = band_bytes * UIP_BANDS;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
                             .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                             .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HRESULT hr = ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      NULL, &IID_ID3D12Resource, (void **)&uip[k].rb);
    if (FAILED(hr))
        vs_log("d3d12_xs: UI probe %d (%s): readback of %llu bytes failed (hr %08lx)", k, uip_name[k],
               (unsigned long long)bytes, (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        ID3D12GraphicsCommandList *l = (ID3D12GraphicsCommandList *)vs_real(obj);
        D3D12_RESOURCE_BARRIER bar = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {src, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE}};
        ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &bar);
        D3D12_TEXTURE_COPY_LOCATION from = {.pResource = src, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        for (UINT band = 0; band < UIP_BANDS; band++) {
            UINT y0 = (UINT)((d.Height * (2 * band + 1)) / (2 * UIP_BANDS)) - UIP_BAND_ROWS / 2;
            D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = uip[k].rb, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                .PlacedFootprint = {band * band_bytes, {d.Format, (UINT)d.Width, UIP_BAND_ROWS, 1, uip[k].pitch}}};
            D3D12_BOX box = {0, y0, 0, (UINT)d.Width, y0 + UIP_BAND_ROWS, 1};
            ID3D12GraphicsCommandList_CopyTextureRegion(l, &dst, 0, 0, 0, &from, &box);
        }
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bar.Transition.StateAfter = state;
        ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &bar);
        uip[k].at = d3d12_present_count;
        vs_log("d3d12_xs: UI probe %d (%s) recorded at present %lld (target %p, list %p)", k, uip_name[k],
               (long long)uip[k].at, (void *)src, obj);
    }
    ID3D12Device_Release(dev);
}
/* VISPOT_UI_PROBE, frame A's UI draw 3 (the first content draw): copy the
 * bytes it reads (index range, vertex range, first raw-table V#) on the GPU
 * timeline right after the draw, and snapshot the same title bytes on the
 * CPU at record time; the report compares the two. A difference means the
 * GPU did not see what the title had written when it recorded the draw. */
enum { UIB_IB, UIB_VB, UIB_CB, UIB_N, UIB_MAX = 4096 };
/* Capture 0 at the draw; capture 1 ten presents later before a composite
 * (same VAs): GPU zeros over unchanged CPU bytes there mean the backend heap
 * is not the title's memory, not a race with the title rewriting it. */
static struct {
    ID3D12Resource *rb;
    uint8_t cpu[UIB_N][UIB_MAX];
    uint32_t len[UIB_N];
    uint64_t va[UIB_N];
    LONG64 at;
} uib, uib2;
static const char *const uib_name[UIB_N] = {"index", "vertex", "first V#"};
static void ui_bytes_copy(ID3D12GraphicsCommandList *l, const uint64_t va[UIB_N], const uint32_t len[UIB_N],
                          int which);
static void ui_bytes_capture(void *obj, UINT count, UINT first, INT base) {
    list_draw_state *st = draw_state(obj);
    ID3D12GraphicsCommandList *l = (ID3D12GraphicsCommandList *)vs_real(obj);
    uint64_t va[UIB_N] = {0};
    uint32_t len[UIB_N] = {0};
    MEMORY_BASIC_INFORMATION mbi;
    const D3D12_INDEX_BUFFER_VIEW *ib = &st->ib;
    UINT isz = ib->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
    uint32_t lo = 0, hi = 0;
    if (base != INT_MIN && ib->BufferLocation) {
        va[UIB_IB] = ib->BufferLocation + (uint64_t)first * isz;
        len[UIB_IB] = count * isz > UIB_MAX ? UIB_MAX : count * isz;
        const uint8_t *ip = (const uint8_t *)(uintptr_t)va[UIB_IB];
        if (VirtualQuery(ip, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
            lo = UINT32_MAX;
            for (UINT k = 0; k < len[UIB_IB] / isz; k++) {
                uint32_t x = (isz == 2 ? ((const uint16_t *)ip)[k] : ((const uint32_t *)ip)[k]) + base;
                if (x < lo) lo = x;
                if (x > hi) hi = x;
            }
        }
    } else {
        lo = first;
        hi = first + count - 1;
    }
    const D3D12_VERTEX_BUFFER_VIEW *t = &st->vb_title;
    if (t->BufferLocation && t->StrideInBytes && lo <= hi) {
        va[UIB_VB] = t->BufferLocation + (uint64_t)lo * t->StrideInBytes;
        uint64_t n = (uint64_t)(hi - lo + 1) * t->StrideInBytes;
        len[UIB_VB] = n > UIB_MAX ? UIB_MAX : (uint32_t)n;
    }
    uint32_t cb_bytes = 0;
    va[UIB_CB] = vkx_fp_first_vsharp(&cb_bytes);
    len[UIB_CB] = cb_bytes > UIB_MAX ? UIB_MAX : cb_bytes;
    ui_bytes_copy(l, va, len, 0);
}
static void ui_bytes_copy(ID3D12GraphicsCommandList *l, const uint64_t va[UIB_N], const uint32_t len[UIB_N],
                          int which) {
    MEMORY_BASIC_INFORMATION mbi;
    __typeof__(uib) *u = which ? &uib2 : &uib;
    ID3D12Device *dev = NULL;
    if (FAILED(ID3D12GraphicsCommandList_GetDevice(l, &IID_ID3D12Device, (void **)&dev))) return;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = UIB_N * UIB_MAX, .Height = 1,
                             .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                             .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HRESULT hr = ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      NULL, &IID_ID3D12Resource, (void **)&u->rb);
    ID3D12Device_Release(dev);
    if (FAILED(hr)) { vs_log("d3d12_xs: UI probe bytes: readback failed (hr %08lx)", (unsigned long)hr); return; }
    for (int k = 0; k < UIB_N; k++) {
        u->va[k] = va[k];
        u->len[k] = 0;
        if (!va[k] || !len[k]) continue;
        uint64_t rbase = 0;
        ID3D12Resource *src = mem_resource_at(va[k], &rbase);
        if (!src || !VirtualQuery((void *)(uintptr_t)va[k], &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) {
            vs_log("d3d12_xs: UI probe bytes: %s %#llx has no backend buffer", uib_name[k], (unsigned long long)va[k]);
            continue;
        }
        uint64_t width = 0, delta = 0;
        src = mem_buffer_backing(src, &delta, &width);
        memcpy(u->cpu[k], (const void *)(uintptr_t)va[k], len[k]);
        ID3D12GraphicsCommandList_CopyBufferRegion(l, u->rb, (UINT64)k * UIB_MAX, src, va[k] - rbase + delta, len[k]);
        u->len[k] = len[k];
        vs_log("d3d12_xs: UI probe bytes%s: %s %#llx (%u B) from buffer %p base %#llx delta %#llx", which ? " (later)" : "",
               uib_name[k], (unsigned long long)va[k], len[k], (void *)src, (unsigned long long)rbase,
               (unsigned long long)delta);
    }
    u->at = d3d12_present_count;
}
static void ui_bytes_report_one(int which) {
    __typeof__(uib) *u = which ? &uib2 : &uib;
    if (!u->rb || d3d12_present_count < u->at + 30) return;
    uint8_t *data = NULL;
    D3D12_RANGE r = {0, UIB_N * UIB_MAX};
    if (SUCCEEDED(ID3D12Resource_Map(u->rb, 0, &r, (void **)&data)) && data) {
        for (int k = 0; k < UIB_N; k++) {
            if (!u->len[k]) continue;
            const uint8_t *g = data + (size_t)k * UIB_MAX;
            uint32_t diff = 0, first = UINT32_MAX;
            for (uint32_t i = 0; i < u->len[k]; i++)
                if (g[i] != u->cpu[k][i]) { diff++; if (first == UINT32_MAX) first = i; }
            const uint32_t *gw = (const uint32_t *)g, *cw = (const uint32_t *)u->cpu[k];
            uint32_t now_diff = 0; /* CPU bytes now vs at that capture */
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((void *)(uintptr_t)u->va[k], &mbi, sizeof mbi) && mbi.State == MEM_COMMIT)
                for (uint32_t i = 0; i < u->len[k]; i++) now_diff += ((const uint8_t *)(uintptr_t)u->va[k])[i] != u->cpu[k][i];
            vs_log("d3d12_xs: UI probe bytes%s %s %#llx (present %lld): %u of %u bytes differ GPU vs CPU at capture%s "
                   "(CPU now differs in %u); GPU %08x %08x %08x %08x CPU %08x %08x %08x %08x", which ? " (later)" : "",
                   uib_name[k], (unsigned long long)u->va[k], (long long)u->at, diff, u->len[k],
                   diff ? "" : " (identical)", now_diff, gw[0], gw[1], gw[2], gw[3], cw[0], cw[1], cw[2], cw[3]);
            if (diff) {
                uint32_t o = first & ~15u;
                vs_log("d3d12_xs:   first difference at +%#x: GPU %08x %08x %08x %08x CPU %08x %08x %08x %08x", first,
                       gw[o / 4], gw[o / 4 + 1], gw[o / 4 + 2], gw[o / 4 + 3], cw[o / 4], cw[o / 4 + 1], cw[o / 4 + 2],
                       cw[o / 4 + 3]);
            }
        }
        ID3D12Resource_Unmap(u->rb, 0, NULL);
    }
    ID3D12Resource_Release(u->rb);
    u->rb = NULL;
}
static void ui_bytes_report(void) {
    ui_bytes_report_one(0);
    ui_bytes_report_one(1);
}
/* Frame A's first UI draws, and the same draws of frame B: the state a good
 * and a bad boot can be diffed on. */
static void ui_probe_dump(void *obj, LONG n, int frame_b, UINT count, UINT first, INT base) {
    list_draw_state *st = draw_state(obj);
    uint64_t f = vs_meta(obj)->flags;
    char pso[320] = "";
    if (f & LIST_FLAG_NATIVE57) ngfx_describe(st->native_serial, pso, sizeof pso);
    else snprintf(pso, sizeof pso, "slot-86 PSO %p id %016llx", (void *)st->slot86, (unsigned long long)st->slot86_id);
    const D3D12_VIEWPORT *v = &st->vp0;
    const D3D12_RECT *r = &st->sc0;
    vs_log("d3d12_xs: UI probe draw %ld (frame %c): %s count %u first %u base %d topo %d%s; vp[%u] %g,%g %gx%g z %g..%g; "
           "sc[%u] %ld,%ld..%ld,%ld; rtvs %u fmt0 %d ds %p dsv fmt %d; vb %#llx stride %u size %u; ib %#llx fmt %d",
           (long)n, frame_b ? 'B' : 'A', pso, count, first, base, (int)st->topology, st->rectlist ? " (rectlist)" : "",
           st->nvp, v->TopLeftX, v->TopLeftY, v->Width, v->Height, v->MinDepth, v->MaxDepth, st->nsc, r->left, r->top,
           r->right, r->bottom, st->num_rtvs, st->num_rtvs ? st->rtv[0] : 0, st->ds, st->dsv,
           (unsigned long long)st->vb_title.BufferLocation, st->vb_title.StrideInBytes, st->vb_title.SizeInBytes,
           (unsigned long long)st->ib.BufferLocation, (int)st->ib.Format);
    const D3D12_VERTEX_BUFFER_VIEW *t = &st->vb_title;
    MEMORY_BASIC_INFORMATION mbi;
    if (t->BufferLocation && t->StrideInBytes && t->StrideInBytes <= 64 &&
        VirtualQuery((void *)(uintptr_t)t->BufferLocation, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
        /* The first three vertices' raw words (positions are VS inputs; with a
         * pass-through VS these are what the rasteriser sees). */
        const D3D12_INDEX_BUFFER_VIEW *ib = &st->ib;
        UINT isz = ib->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        const uint8_t *ip = ib->BufferLocation ? (const uint8_t *)(uintptr_t)ib->BufferLocation + (uint64_t)first * isz : NULL;
        int indexed = base != INT_MIN && ip && VirtualQuery(ip, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT;
        for (UINT k = 0; k < 3; k++) {
            uint64_t vi = indexed ? (uint64_t)(isz == 2 ? ((const uint16_t *)ip)[k] : ((const uint32_t *)ip)[k]) + base
                                  : (uint64_t)first + k;
            uint64_t off = vi * t->StrideInBytes;
            if (off + 16 > t->SizeInBytes) break;
            const uint32_t *w = (const uint32_t *)(uintptr_t)(t->BufferLocation + off);
            const float *fl = (const float *)w;
            vs_log("d3d12_xs: UI probe draw %ld vertex %llu: %08x %08x %08x %08x (%g %g %g %g)", (long)n,
                   (unsigned long long)vi, w[0], w[1], w[2], w[3], fl[0], fl[1], fl[2], fl[3]);
        }
    }
}
/* After a draw: probes 1/2 when it rendered into the interface target. */
static void ui_probe_after_draw(void *obj, UINT count, UINT first, INT base) {
    if (!ui_probe_frame()) return;
    void *rt = draw_state(obj)->rt0;
    if (!ui_is_interface(rt)) return;
    InterlockedCompareExchangePointer((void *volatile *)&ui_locked, rt, NULL);
    if (rt != ui_locked) return;
    LONG64 now = d3d12_present_count;
    InterlockedCompareExchange64(&uip_frame_a, now, -1);
    if (now == uip_frame_a) {
        LONG n = InterlockedIncrement(&uip_count_a);
        if (n <= 4) ui_probe_dump(obj, n, 0, count, first, base);
        if (n == 3) ui_bytes_capture(obj, count, first, base);
        if (n == 1) ui_probe_capture(obj, UIP_DRAW1, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (n == 2) ui_probe_capture(obj, UIP_DRAW2, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else if (now == uip_frame_a + 1) {
        LONG n = InterlockedIncrement(&uip_count_b);
        if (n <= 2) ui_probe_dump(obj, n, 1, count, first, base);
        if (n == uip_count_a) ui_probe_capture(obj, UIP_DRAWLAST, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
}
static void ui_probe_before_composite(void *obj) {
    ui_probe_report();
    ui_bytes_report();
    static volatile LONG later;
    if (uib.at > 0 && d3d12_present_count >= uib.at + 10 && !InterlockedExchange(&later, 1)) {
        uint32_t len[UIB_N];
        for (int k = 0; k < UIB_N; k++) len[k] = uib.len[k];
        ui_bytes_copy((ID3D12GraphicsCommandList *)vs_real(obj), uib.va, len, 1);
    }
    LONG64 a = uip_frame_a;
    if (a < 0 || !ui_locked) return;
    if (d3d12_present_count == a + 1 && uip_count_b >= uip_count_a)
        ui_probe_capture(obj, UIP_COMPOSITE, (ID3D12Resource *)ui_locked, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    static volatile LONG logged;
    if (d3d12_present_count >= a + 2 && !InterlockedExchange(&logged, 1))
        vs_log("d3d12_xs: UI probe frames: A=present %lld with %ld UI draws, B with %ld", (long long)a,
               (long)uip_count_a, (long)uip_count_b);
}
static int draw_fp_window(void *obj) {
    static LONG64 from = -2;
    static uint64_t target;
    if (from == -2) {
        char v[24];
        DWORD n = GetEnvironmentVariableA("VISPOT_DRAW_FP", v, sizeof v);
        LONG64 first = n && n < sizeof v ? _atoi64(v) : -1;
        n = GetEnvironmentVariableA("VISPOT_DRAW_FP_ID", v, sizeof v);
        target = n && n < sizeof v ? strtoull(v, NULL, 16) : 0;
        from = first;
    }
    if (target && (vs_meta(obj)->flags & (LIST_FLAG_NATIVE57 | LIST_FLAG_GRAPHICS_PSO)) == LIST_FLAG_GRAPHICS_PSO &&
        draw_state(obj)->slot86_id == target) return 3;
    LONG64 p = d3d12_present_count;
    /* 2 = also list each draw's table views (first frame of the window). */
    return from >= 0 && p >= from && p < from + 3 ? (p == from ? 2 : 1) : 0;
}
static void draw_fp_log(void *obj, const char *kind, UINT count, UINT inst, UINT first, INT base, UINT first_instance, uint32_t crumb) {
    if (!fp_draw) return;
    if (fp_draw == 3) {
        list_draw_state *state = draw_state(obj);
        vs_log("d3d12_xs: draw state crumb=%u id=%016llx list=%p %s vertices=%u instances=%u first=%u base=%d "
               "first_instance=%u rt=%p ds=%p tables=%016llx constants=%016llx vb=%#llx ib=%#llx",
               crumb, (unsigned long long)state->slot86_id, vs_real(obj), kind, count, inst, first, base,
               first_instance, state->rt0, state->ds, (unsigned long long)fp_tables_h,
               (unsigned long long)fp_consts_h, (unsigned long long)state->vb_backend.BufferLocation,
               (unsigned long long)state->ib.BufferLocation);
        fp_draw = 0;
        return;
    }
    fp_draw = 0;
    list_draw_state *st = draw_state(obj);
    uint64_t f = vs_meta(obj)->flags, vb = 1469598103934665603ull, id = 0;
    const D3D12_VERTEX_BUFFER_VIEW *t = &st->vb_title;
    MEMORY_BASIC_INFORMATION mbi;
    if (t->BufferLocation && t->SizeInBytes && VirtualQuery((void *)(uintptr_t)t->BufferLocation, &mbi, sizeof mbi) &&
        mbi.State == MEM_COMMIT) {
        size_t n = t->SizeInBytes > 4096 ? 4096 : t->SizeInBytes;
        uint64_t off = (uint64_t)first * t->StrideInBytes;
        const uint8_t *b = (const uint8_t *)(uintptr_t)t->BufferLocation;
        if (off < t->SizeInBytes) { b += off; if (n > t->SizeInBytes - off) n = (size_t)(t->SizeInBytes - off); }
        for (size_t i = 0; i < n; i++) vb = (vb ^ b[i]) * 1099511628211ull;
    }
    if (f & LIST_FLAG_NATIVE57) {
        const uint64_t *q = ngfx_desc(st->native_serial);
        uint8_t d[16] = {0};
        if (q && ngfx_code_digest(q[9], q[10], d)) memcpy(&id, d, 8);
    } else if (f & LIST_FLAG_GRAPHICS_PSO) {
        id = st->slot86_id;
    }
    vs_log("d3d12_xs: fp draw arguments %s pso=%016llx count=%u instances=%u first=%u base_vertex=%d first_instance=%u",
           kind, (unsigned long long)id, count, inst, first, base, first_instance);
    float v[6] = {0};
    uint32_t i0 = first, i1 = first + 1;
    if (strcmp(kind, "indexed") == 0) { /* first two indices through the title index buffer */
        const D3D12_INDEX_BUFFER_VIEW *ib = &st->ib;
        UINT isz = ib->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        const uint8_t *ip = (const uint8_t *)(uintptr_t)ib->BufferLocation + (uint64_t)first * isz;
        if (ib->BufferLocation && VirtualQuery(ip, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
            i0 = isz == 2 ? ((const uint16_t *)ip)[0] : ((const uint32_t *)ip)[0];
            i1 = isz == 2 ? ((const uint16_t *)ip)[1] : ((const uint32_t *)ip)[1];
            i0 += base; i1 += base;
        }
    }
    if (t->BufferLocation && t->StrideInBytes >= 12 && VirtualQuery((void *)(uintptr_t)t->BufferLocation, &mbi, sizeof mbi) &&
        mbi.State == MEM_COMMIT && (uint64_t)(i0 > i1 ? i0 : i1) * t->StrideInBytes + 12 <= t->SizeInBytes) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)t->BufferLocation;
        memcpy(v, b + (uint64_t)i0 * t->StrideInBytes, 12);
        memcpy(v + 3, b + (uint64_t)i1 * t->StrideInBytes, 12);
    }
    if (f & LIST_FLAG_NATIVE57) ngfx_log_layout(st->native_serial);
    {
        /* Title call chain of the draw (module offsets of the main image). */
        void *frames[24];
        USHORT nf = RtlCaptureStackBackTrace(1, 24, frames, NULL);
        HMODULE exe = GetModuleHandleA(NULL);
        char line[400];
        int o = 0;
        for (USHORT k = 0; k < nf && o < (int)sizeof line - 24; k++) {
            uintptr_t a = (uintptr_t)frames[k];
            if (a >= (uintptr_t)exe && a < (uintptr_t)exe + 0x8000000)
                o += snprintf(line + o, sizeof line - o, " g+%llx", (unsigned long long)(a - (uintptr_t)exe));
        }
        vs_log("d3d12_xs: fp bt%s", o ? line : " (no title frames)");
    }
    if ((vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT) && t->BufferLocation && t->StrideInBytes <= 64 &&
        VirtualQuery((void *)(uintptr_t)t->BufferLocation, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
        /* Present-target draws: raw first vertex (colour/fade words included). */
        const uint32_t *w = (const uint32_t *)(uintptr_t)(t->BufferLocation + (uint64_t)i0 * t->StrideInBytes);
        vs_log("d3d12_xs: fp vertex0 %08x %08x %08x %08x %08x %08x", w[0], w[1], w[2], w[3], w[4], w[5]);
    }
    if (strcmp(kind, "indexed") == 0) { /* index range vs the IA view sizes */
        const D3D12_INDEX_BUFFER_VIEW *ib = &st->ib;
        UINT isz = ib->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        uint32_t lo = UINT32_MAX, hi = 0;
        const uint8_t *ip = (const uint8_t *)(uintptr_t)ib->BufferLocation + (uint64_t)first * isz;
        if (ib->BufferLocation && VirtualQuery(ip, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
            (uint64_t)count * isz <= (uint64_t)((const uint8_t *)mbi.BaseAddress + mbi.RegionSize - ip)) {
            for (UINT k = 0; k < count; k++) {
                uint32_t x = isz == 2 ? ((const uint16_t *)ip)[k] : ((const uint32_t *)ip)[k];
                if (x < lo) lo = x;
                if (x > hi) hi = x;
            }
        }
        vs_log("d3d12_xs: fp ib va=%#llx size=%u fmt=%d need=%llu idx=[%u,%u]+%d vbsize=%u need=%llu ibgpu=%#llx vbgpu=%#llx",
               (unsigned long long)ib->BufferLocation, ib->SizeInBytes, (int)ib->Format,
               (unsigned long long)(first + (uint64_t)count) * isz, lo, hi, base, t->SizeInBytes,
               (unsigned long long)((uint64_t)hi + base + 1) * t->StrideInBytes,
               (unsigned long long)mem_translate_vertex_va(ib->BufferLocation, ib->SizeInBytes),
               (unsigned long long)st->vb_backend.BufferLocation);
    }
    vs_log("d3d12_xs: fp p=%lld %s kind=%s id=%016llx n=%u i=%u f=%u b=%d rt=%d rt0=%p ds=%p present=%d vb=%016llx "
           "tbl=%016llx rc=%016llx vbva=%#llx stride=%u v0=(%g,%g,%g) v1=(%g,%g,%g)",
           (long long)d3d12_present_count, kind, (f & LIST_FLAG_NATIVE57) ? "57" : (f & LIST_FLAG_GRAPHICS_PSO) ? "86" : "?",
           (unsigned long long)id, count, inst, first, base, st->num_rtvs ? st->rtv[0] : 0, st->rt0, st->ds,
           !!(vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT), (unsigned long long)vb,
           (unsigned long long)fp_tables_h, (unsigned long long)fp_consts_h, (unsigned long long)t->BufferLocation,
           t->StrideInBytes, v[0], v[1], v[2], v[3], v[4], v[5]);
}
static int skip_draw(void *obj) {
    int skip = skip_draw_native(obj);
    uint64_t f = vs_meta(obj)->flags;
    int k = (f & LIST_FLAG_NATIVE57) ? (skip ? ST_DRAW57_SKIP : ST_DRAW57)
          : (f & LIST_FLAG_GRAPHICS_PSO) ? (skip ? ST_DRAW86_SKIP : ST_DRAW86)
          : !skip ? ST_DRAW_BACKEND
          : draw_state(obj)->native_slot == PH_KIND_STREAM ? ST_DRAW_PH_STREAM
          : draw_state(obj)->native_slot == PH_KIND_MESH ? ST_DRAW_PH_MESH : ST_DRAW_PH_OTHER;
    InterlockedIncrement(&st[k]);
    if (skip && (f & LIST_FLAG_PENDING_PSO)) InterlockedIncrement(&st[ST_PENDING_DRAW]);
    if (vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT) {
        static volatile LONG done, skipped;
        LONG k = InterlockedIncrement(skip ? &skipped : &done);
        if (skip && draw_state(obj)->native_slot == 57) xnative_describe_present_draw(obj);
        if (vs_should_log(k))
            vs_log("d3d12_xs: draw into present target %s #%ld (native slot %d, slot86=%d)", skip ? "SKIPPED" : "executed", k,
                   (vs_meta(obj)->flags & LIST_FLAG_UNTRANSLATED_PSO) ? draw_state(obj)->native_slot : 0,
                   !!(vs_meta(obj)->flags & LIST_FLAG_GRAPHICS_PSO));
    }
    return skip;
}
/* Slot-57 PSO bound: resolve the backend pipeline for the current render
 * targets and bind it through the slot-86 hybrid path (vkexec.c graphics). */
static void native57_prepare_draw(void *obj) {
    vs_xmeta *m = vs_meta(obj);
    list_draw_state *state = draw_state(obj);
    const char *why = "";
    ID3D12PipelineState *pso = ngfx_resolve(state->native_serial, state->num_rtvs, state->rtv, state->dsv, &why);
    if (!pso) {
        m->flags |= LIST_FLAG_UNTRANSLATED_PSO;
        uint32_t k = state->native_serial;
        static volatile LONG seen[NGFX_MAX / 32], distinct;
        if (k < NGFX_MAX && !(InterlockedOr(&seen[k / 32], 1L << (k % 32)) & (1L << (k % 32))) &&
            InterlockedIncrement(&distinct) <= 64)
            vs_log("d3d12_xs: native graphics PSO #%u not drawable: %s", k, why);
        return;
    }
    if (state->native_bound != pso) {
        vkx_graphics_set_pso(obj, pso);
        ID3D12GraphicsCommandList_SetPipelineState((ID3D12GraphicsCommandList *)m->real, pso);
        state->native_bound = pso;
    }
    m->flags &= ~LIST_FLAG_UNTRANSLATED_PSO;
    m->flags |= LIST_FLAG_GRAPHICS_PSO;
    if (GetEnvironmentVariableA("VISPOT_NATIVE_BLEND_DEBUG", NULL, 0) ||
        GetEnvironmentVariableA("VISPOT_NATIVE_BLEND_DEBUG_ID", NULL, 0)) {
        static const FLOAT magenta[4] = {1, 0, 1, 1};
        ID3D12GraphicsCommandList_OMSetBlendFactor((ID3D12GraphicsCommandList *)m->real, magenta);
    }
}
static int skip_draw_inner(void *obj);
static int skip_draw_native(void *obj) {
    int skip = skip_draw_inner(obj);
    if (vs_meta(obj)->flags & LIST_FLAG_NATIVE57) {
        static volatile LONG done, skipped;
        LONG k = InterlockedIncrement(skip ? &skipped : &done);
        if (vs_should_log(k))
            vs_log("d3d12_xs: native slot-57 draws %s #%ld [executed %ld, skipped %ld]", skip ? "skipped" : "executed", k,
                   (long)done, (long)skipped);
    }
    return skip;
}
static int skip_draw_inner(void *obj) {
    static volatile LONG submitted, skipped;
    if (vs_meta(obj)->flags & LIST_FLAG_NATIVE57) native57_prepare_draw(obj);
    if (vs_meta(obj)->flags & LIST_FLAG_UNTRANSLATED_PSO) xnative_count(obj, 1);
    const int trace = GetEnvironmentVariableA("VISPOT_DRAW_TRACE", NULL, 0) != 0;
    int trace_t = 0;
    if ((vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT) && GetEnvironmentVariableA("VISPOT_DRAW_TRACE", NULL, 0)) {
        static volatile LONG tk;
        LONG k = InterlockedIncrement(&tk);
        trace_t = k <= 2 || vs_should_log(k);
        if (trace_t) vs_log("d3d12_xs: present draw tables #%ld:", k);
    }
    vkx_trace_tables(trace_t);
    vkx_probe_tables(!!(vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT));
    fp_draw = fp_force ? 2 : draw_fp_window(obj);
    fp_force = 0;
    vkx_fp_begin(fp_draw);
    int began = !skip_work(obj) && vkx_graphics_begin(obj, vs_real(obj));
    vkx_fp_end(&fp_tables_h, &fp_consts_h);
    vkx_trace_tables(0);
    vkx_probe_tables(0);
    if (!began) {
        LONG n = InterlockedIncrement(&skipped);
        crumb_skip(obj, (vs_meta(obj)->flags & LIST_FLAG_UNTRANSLATED_PSO) ? NULL : "draw: graphics state not ready", 0, 0, 0);
        if (vs_should_log(n) || trace) vs_log("d3d12_xs: direct draws skipped #%ld", n);
        return 1;
    }
    if (vs_meta(obj)->flags & LIST_FLAG_GRAPHICS_PSO) {
        LONG n = InterlockedIncrement(&submitted);
        if (vs_should_log(n) || trace) vs_log("d3d12_xs: slot 86 direct draws submitted #%ld", n);
    }
    return 0;
}
/* VISPOT_DRAW_TRACE: first present-target draws with their vertex input. */
static void trace_present_draw(void *obj, const char *kind, UINT count, UINT first) {
    if (!(vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT) || !GetEnvironmentVariableA("VISPOT_DRAW_TRACE", NULL, 0)) return;
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k > 4 && !vs_should_log(k)) return;
    const D3D12_VERTEX_BUFFER_VIEW *t = &draw_state(obj)->vb_title;
    uint64_t fl = vs_meta(obj)->flags;
    vs_log("d3d12_xs: present draw #%ld %s count %u first %u (slot57=%d slot86=%d untranslated=%d rectlist=%d): VB title "
           "%#llx (%u B, stride %u) -> backend %#llx", k, kind, count, first, !!(fl & LIST_FLAG_NATIVE57),
           !!(fl & LIST_FLAG_GRAPHICS_PSO), !!(fl & LIST_FLAG_UNTRANSLATED_PSO), draw_state(obj)->rectlist,
           (unsigned long long)t->BufferLocation, t->SizeInBytes, t->StrideInBytes,
           (unsigned long long)draw_state(obj)->vb_backend.BufferLocation);
    MEMORY_BASIC_INFORMATION mbi;
    const float *f = (const float *)(uintptr_t)(t->BufferLocation + (uint64_t)first * t->StrideInBytes);
    if (t->BufferLocation && VirtualQuery(f, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT)
        vs_log("d3d12_xs:   v0 %g %g %g | v1 %g %g %g", f[0], f[1], f[2], f[t->StrideInBytes / 4], f[t->StrideInBytes / 4 + 1],
               f[t->StrideInBytes / 4 + 2]);
}
/* RECTLIST draws (topology 0x11): expanded to triangles (native_gfx.c) for
 * slot-57 and slot-86 pipelines; else they stay degraded to one triangle. */
static int rectlist_draw(void *obj, const D3D12_INDEX_BUFFER_VIEW *ib, UINT count, UINT first, INT base, UINT inst,
                         UINT first_inst) {
    list_draw_state *state = draw_state(obj);
    if (!state->rectlist) return 0;
    uint64_t f = vs_meta(obj)->flags;
    D3D12_VERTEX_BUFFER_VIEW rect;
    UINT n = (f & LIST_FLAG_NATIVE57) ? ngfx_expand_rects(state->native_serial, &state->vb_title, ib, count, first, base, &rect)
           : (f & LIST_FLAG_GRAPHICS_PSO) ? ngfx_expand_rects_pso(state->slot86, &state->vb_title, ib, count, first, base, &rect)
           : 0;
    static volatile LONG done, failed;
    if (!n) {
        LONG k = InterlockedIncrement(&failed);
        if (vs_should_log(k))
            vs_log("d3d12_xs: RECTLIST %s draw not expanded #%ld (slot57=%d slot86=%d, %u vertices): one triangle each",
                   ib ? "indexed" : "", k, !!(f & LIST_FLAG_NATIVE57), !!(f & LIST_FLAG_GRAPHICS_PSO), count);
        return 0;
    }
    ID3D12GraphicsCommandList *real = (ID3D12GraphicsCommandList *)vs_real(obj);
    ID3D12GraphicsCommandList_IASetVertexBuffers(real, 0, 1, &rect);
    ID3D12GraphicsCommandList_DrawInstanced(real, n, inst, 0, first_inst);
    ID3D12GraphicsCommandList_IASetVertexBuffers(real, 0, 1, &state->vb_backend);
    vkx_graphics_end(obj, real);
    LONG k = InterlockedIncrement(&done);
    if (vs_should_log(k))
        vs_log("d3d12_xs: RECTLIST %s draw expanded #%ld (%u -> %u vertices)", ib ? "indexed" : "", k, count, n);
    return 1;
}
/* GPU breadcrumbs (VISPOT_GPU_CRUMBS=1, vkexec.c): one bracket per draw. */
static uint32_t draw_crumb(void *obj, uint32_t kind, UINT x, UINT y, UINT z) {
    if (!vkx_crumbs_on()) return 0;
    const list_draw_state *st = draw_state(obj);
    uint64_t f = vs_meta(obj)->flags;
    if (kind == 5) kind = (f & LIST_FLAG_NATIVE57) ? 1 : (f & LIST_FLAG_GRAPHICS_PSO) ? 2 : 5;
    /* Slot-57 draws name their own programs (ngfx_stable_id), never the
     * last slot-86 PSO the list had bound. */
    uint64_t id = (f & LIST_FLAG_NATIVE57) ? ngfx_stable_id(st->native_serial)
                  : (f & LIST_FLAG_GRAPHICS_PSO) ? st->slot86_id : 0;
    uint32_t serial = (f & LIST_FLAG_NATIVE57) ? st->native_serial : 0;
    return vkx_crumb_begin(obj, vs_real(obj), kind, id, serial, x, y, z);
}
static void WINAPI list_draw(void *obj, UINT a, UINT b, UINT c, UINT d) {
    trace_present_draw(obj, "DrawInstanced", a, c);
    if (skip_draw(obj)) return;
    if (vs_meta(obj)->flags & LIST_FLAG_PRESENT_RT) ui_probe_before_composite(obj);
    uint32_t crumb = draw_crumb(obj, 5, a, b, 0);
    draw_fp_log(obj, "draw", a, b, c, 0, d, crumb);
    if (rectlist_draw(obj, NULL, a, c, 0, b, d)) {
        vkx_crumb_end(vs_real(obj), crumb);
        ui_probe_after_draw(obj, a, c, INT_MIN);
        return;
    }
    ID3D12GraphicsCommandList_DrawInstanced((ID3D12GraphicsCommandList *)vs_real(obj), a, b, c, d);
    vkx_crumb_end(vs_real(obj), crumb);
    vkx_graphics_end(obj, vs_real(obj));
    ui_probe_after_draw(obj, a, c, INT_MIN);
}
static void WINAPI list_draw_indexed(void *obj, UINT a, UINT b, UINT c, INT d, UINT e) {
    trace_present_draw(obj, "DrawIndexedInstanced", a, (UINT)d);
    if (skip_draw(obj)) return;
    uint32_t crumb = draw_crumb(obj, 5, a, b, 1);
    draw_fp_log(obj, "indexed", a, b, c, d, e, crumb);
    if (rectlist_draw(obj, &draw_state(obj)->ib, a, c, d, b, e)) {
        vkx_crumb_end(vs_real(obj), crumb);
        ui_probe_after_draw(obj, a, c, d);
        return;
    }
    ID3D12GraphicsCommandList_DrawIndexedInstanced((ID3D12GraphicsCommandList *)vs_real(obj), a, b, c, d, e);
    vkx_crumb_end(vs_real(obj), crumb);
    vkx_graphics_end(obj, vs_real(obj));
    ui_probe_after_draw(obj, a, c, d);
}
/* Slot 129 (+0x408, newer layout): DispatchMesh(x, y, z). The console
 * numbers mesh groups in x only (analysis/victory-reference.md section C). */
/* VISPOT_MESH_DRAW=0 (diagnostics only, off by default): mesh pipelines are
 * still created and compiled, but mesh draws are not executed. Title mesh
 * programs hang the GPU on their first draws (Xid 109, device lost); this
 * isolates that from everything else in long runs. */
static int mesh_draws_disabled(void) {
    static volatile LONG cached = -1;
    if (cached < 0) {
        char v[4];
        InterlockedExchange(&cached, GetEnvironmentVariableA("VISPOT_MESH_DRAW", v, sizeof v) == 1 && v[0] == '0');
    }
    return cached;
}
static void count_disabled_mesh_draw(void) {
    static volatile LONG n;
    VS_LOG_ONCE_PER_POW2(n, "d3d12_xs: mesh draw not executed (VISPOT_MESH_DRAW=0 or VISPOT_MESH_SKIP) #%ld", n);
}
static void WINAPI list_dispatch_mesh(void *obj, UINT x, UINT y, UINT z) {
    static volatile LONG calls;
    LONG nmesh = InterlockedIncrement(&calls);
    if (nmesh <= 16 || vs_should_log(nmesh))
        vs_log("d3d12_xs: DispatchMesh(%u, %u, %u) #%ld (slot-86 PSO id %016llx)", x, y, z, nmesh,
                         (unsigned long long)draw_state(obj)->slot86_id);
    if (mesh_draws_disabled() || id_listed("VISPOT_MESH_SKIP", draw_state(obj)->slot86_id)) {
        count_disabled_mesh_draw();
        return;
    }
    if (id_listed("VISPOT_MESH_TRACE", draw_state(obj)->slot86_id)) {
        static volatile LONG traced;
        if (InterlockedIncrement(&traced) <= 4) {
            fp_force = 1;
            vs_log("d3d12_xs: mesh trace: DispatchMesh(%u, %u, %u) PSO id %016llx tables:", x, y, z,
                   (unsigned long long)draw_state(obj)->slot86_id);
        }
        static volatile LONG args_logged;
        if (InterlockedIncrement(&args_logged) <= 256)
            vkx_log_root_args(obj, (unsigned long long)draw_state(obj)->slot86_id, x, y, z);
    }
    int skipped = skip_draw(obj);
    fp_draw = 0;
    if (skipped) return;
    uint32_t crumb = draw_crumb(obj, 3, x, y, z);
    ID3D12GraphicsCommandList6_DispatchMesh((ID3D12GraphicsCommandList6 *)vs_real(obj), x, y, z);
    vkx_crumb_end(vs_real(obj), crumb);
    vkx_graphics_end(obj, vs_real(obj));
}
static void WINAPI list_dispatch(void *obj, UINT x, UINT y, UINT z) {
    if (list_dispatch_builder(obj, x, y, z, 0)) return;
    if (vs_meta(obj)->flags & LIST_FLAG_RDNA2_PSO) {
        int rc = vkx_dispatch(obj, vs_real(obj), x, y, z);
        if (rc > 0) InterlockedIncrement(&st[ST_DISP_RDNA2]);
        else if (rc == 0) InterlockedIncrement(&st[ST_DISP_RDNA2_SKIP]);
        else InterlockedIncrement(&st[vkx_list_pso_is_native(obj) ? ST_DISP_PH67 : ST_DISP_PH_OTHER]);
        if (rc <= 0) crumb_skip(obj, NULL, x, y, z);
        return;
    }
    if (vs_meta(obj)->flags & LIST_FLAG_UNTRANSLATED_PSO) xnative_count(obj, 0);
    if (!skip_work(obj)) {
        InterlockedIncrement(&st[ST_DISP_BACKEND]);
        ID3D12GraphicsCommandList_Dispatch((ID3D12GraphicsCommandList *)vs_real(obj), x, y, z);
    } else {
        InterlockedIncrement(&st[draw_state(obj)->native_slot == 67 ? ST_DISP_PH67 : ST_DISP_PH_OTHER]);
        crumb_skip(obj, NULL, x, y, z);
    }
}
void d3d12_xs_stats(void) {
    LONG v[ST_N];
    for (int i = 0; i < ST_N; i++) v[i] = st[i];
    vs_log("d3d12_xs: stats draws: slot57 %ld/%ld skip, slot86 %ld/%ld skip, backend %ld, placeholder stream %ld mesh %ld "
           "other %ld | dispatches: rdna2 %ld/%ld skip, backend %ld, placeholder slot67 %ld other %ld | indirect %ld/%ld skip"
           " (mesh %ld) | compiling-PSO skips: draws %ld, indirect %ld, binds %ld | t=%.0f s",
           v[ST_DRAW57], v[ST_DRAW57_SKIP], v[ST_DRAW86], v[ST_DRAW86_SKIP], v[ST_DRAW_BACKEND], v[ST_DRAW_PH_STREAM],
           v[ST_DRAW_PH_MESH], v[ST_DRAW_PH_OTHER], v[ST_DISP_RDNA2], v[ST_DISP_RDNA2_SKIP], v[ST_DISP_BACKEND],
           v[ST_DISP_PH67], v[ST_DISP_PH_OTHER], v[ST_IND], v[ST_IND_SKIP], v[ST_IND_MESH],
           v[ST_PENDING_DRAW], v[ST_PENDING_IND], v[ST_PENDING_BIND], vs_uptime_s());
}
/* ExecuteIndirect of a dispatch signature on a translated RDNA2 compute PSO
 * (vkexec.c runs it as vkCmdDispatchIndirect). Returns 0 if `sig` is not a
 * dispatch signature (the caller's generic path then counts the skip). */
static int execute_indirect_rdna2(void *obj, void *sig, UINT n, void *args, UINT64 off, void *cnt, UINT64 coff) {
    sig_info si;
    if (!signature_info(sig, &si)) return 0;
    if (si.type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH && si.type != XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_L2) return 0;
    static volatile LONG thread_dims;
    if (si.flags & XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS) {
        /* Arguments are thread counts, not groups: not supported yet. */
        LONG k = InterlockedIncrement(&thread_dims);
        if (vs_should_log(k))
            vs_log("d3d12_xs: UNIMPL ExecuteIndirect DISPATCH_L2 flags %#x (thread dimensions) #%ld: skipped", si.flags, k);
        InterlockedIncrement(&st[ST_IND_SKIP]);
        crumb_skip(obj, "ExecuteIndirect DISPATCH_L2 thread dimensions", n, 0, 0);
        return 1;
    }
    uint64_t ad = 0, cd = 0;
    vkx_indirect ind = {.stride = si.stride, .max_commands = n};
    ind.args = mem_buffer_backing(args, &ad, NULL);
    ind.count = cnt ? mem_buffer_backing(cnt, &cd, NULL) : NULL;
    ind.offset = off + ad;
    ind.count_offset = cnt ? coff + cd : 0;
    int rc = vkx_dispatch_indirect(obj, vs_real(obj), &ind);
    InterlockedIncrement(&st[rc > 0 ? ST_IND : ST_IND_SKIP]);
    if (rc <= 0) crumb_skip(obj, NULL, n, 0, 0);
    return 1;
}

static void WINAPI list_execute_indirect(void *obj, void *sig, UINT n, void *args, UINT64 off, void *cnt, UINT64 coff) {
    if (draw_state(obj)->builder.root) {
        /* Generic ExecuteIndirect does not bind the hidden builder roots. */
        if (n && disable_builder_batch())
            vs_log("d3d12_xs: Xbox BVH builder disabled: ExecuteIndirect is unsupported");
        if (n) {
            InterlockedIncrement(&st[ST_IND_SKIP]);
            crumb_skip(obj, "Xbox BVH builder ExecuteIndirect", n, 0, 0);
        }
        return;
    }
    static volatile LONG submitted, skipped;
    const BOOL trace = GetEnvironmentVariableA("VISPOT_DRAW_TRACE", NULL, 0) != 0;
    if (vs_meta(obj)->flags & LIST_FLAG_RDNA2_PSO) {
        /* Never skip a pending RDNA2 compute PSO on ExecuteIndirect: wait for
         * deferred compilation to settle before evaluating the call. */
        vkx_list_wait_pso(obj);
        if (execute_indirect_rdna2(obj, sig, n, args, off, cnt, coff)) return;
    }
    /* Slot-57 PSOs bound here stay skipped ("untranslated PSO", list flags
     * 0x11): resolving them (native57_prepare_draw) queues ~12,700 cold mesh
     * PSO compiles at story loading and stalls presents (run ih3,
     * story-loading.md 12.19). Needs pipeline warming for those PSOs first. */
    BOOL unsupported = !sig || is_placeholder_sig(sig);
    if (!unsupported && vkx_graphics_has_hybrid(obj)) {
        UINT draw_only = 0, size = sizeof draw_only;
        /* A title signature that writes root arguments cannot use the
         * synthesized root layout and would invalidate the shadow state. */
        unsupported = FAILED(ID3D12CommandSignature_GetPrivateData((ID3D12CommandSignature *)sig,
                             &draw_only_signature_key, &size, &draw_only)) || !draw_only;
    }
    if (draw_state(obj)->rectlist) {
        static volatile LONG k;
        VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: RECTLIST ExecuteIndirect #%ld: not expanded (one triangle per rectangle)", k);
    }
    const BOOL untranslated = !unsupported && skip_work(obj);
    if (unsupported || untranslated || !vkx_graphics_begin(obj, vs_real(obj))) {
        InterlockedIncrement(&st[ST_IND_SKIP]);
        if (untranslated && (vs_meta(obj)->flags & LIST_FLAG_PENDING_PSO)) InterlockedIncrement(&st[ST_PENDING_IND]);
        LONG k = InterlockedIncrement(&skipped);
        crumb_skip(obj, unsupported ? "ExecuteIndirect: unsupported signature"
                        : untranslated ? NULL : "ExecuteIndirect: hybrid root arguments", n, 0, 0);
        if (vs_should_log(k) || trace) {
            sig_info si = {0};
            signature_info(sig, &si);
            vs_log("d3d12_xs: indirect skips #%ld (%s; list flags %#llx, argument type %u, max %u)", k,
                   unsupported ? "unsupported signature" : untranslated ? "untranslated PSO" : "hybrid root arguments",
                   (unsigned long long)vs_meta(obj)->flags, si.type, n);
        }
        return;
    }
    UINT kind = 0, ksize = sizeof kind;
    if (sig && !is_placeholder_sig(sig))
        ID3D12CommandSignature_GetPrivateData((ID3D12CommandSignature *)sig, &draw_only_signature_key, &ksize, &kind);
    if (kind == 2) {
        static volatile LONG mk;
        LONG m = InterlockedIncrement(&mk);
        if (vs_should_log(m) || trace) {
            /* One record per call is expected; n > 1 would expose the stride question. */
            uint64_t va = 0;
            ID3D12Resource *r = (ID3D12Resource *)args;
            if (r) va = ID3D12Resource_GetGPUVirtualAddress(r) + off;
            vs_log("d3d12_xs: mesh ExecuteIndirect #%ld: max %u count buffer %p, args %p+%#llx (gpu %#llx)", m, n, cnt,
                   args, (unsigned long long)off, (unsigned long long)va);
        }
        InterlockedIncrement(&st[ST_IND_MESH]);
        if (mesh_draws_disabled()) {
            count_disabled_mesh_draw();
            vkx_graphics_end(obj, vs_real(obj));
            return;
        }
    }
    InterlockedIncrement(&st[ST_IND]);
    LONG k = InterlockedIncrement(&submitted);
    if (vs_should_log(k) || trace)
        vs_log("d3d12_xs: indirect submissions #%ld (max commands %u, slot86=%d)", k, n,
               !!(vs_meta(obj)->flags & LIST_FLAG_GRAPHICS_PSO));
    uint32_t crumb = draw_crumb(obj, 4, n, kind, 0);
    uint64_t ad = 0, cd = 0; /* placed argument/count buffers: current backing and start shift */
    uint64_t aw = 0, cw = 0;
    args = mem_buffer_backing(args, &ad, &aw);
    cnt = mem_buffer_backing(cnt, &cd, &cw);
    if (crumb && n && vkx_indirect_peek_on()) {
        sig_info si;
        if (signature_info(sig, &si))
            vkx_crumb_indirect(vs_real(obj), crumb, si.type, si.stride, args, off, ad, aw, cnt, coff, cd, cw);
    }
    ID3D12GraphicsCommandList_ExecuteIndirect((ID3D12GraphicsCommandList *)vs_real(obj), sig, n, args, off + ad, cnt,
                                              cnt ? coff + cd : coff);
    vkx_crumb_end(vs_real(obj), crumb);
    vkx_graphics_end(obj, vs_real(obj));
}

/* Device +0x3f8 (slot 127): matches desktop ID3D12Device10::CreateCommittedResource3
 * (heapProps, heapFlags, desc1, initialLayout, clear, protectedSession,
 * numCastable, castable, riid, out); observed with HEAP_FLAG_ALLOW_DISPLAY (8). */
#define DEVICE10_CREATE_COMMITTED_RESOURCE3 76
static const GUID IID_Device10_ = {0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}};
typedef HRESULT(STDMETHODCALLTYPE *PFN_CCR3)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const void *,
                                             UINT, const D3D12_CLEAR_VALUE *, void *, UINT, const void *,
                                             const GUID *, void **);
static HRESULT WINAPI dev_create_committed_resource3(void *obj, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS flags,
                                                     const void *desc1, UINT layout, const D3D12_CLEAR_VALUE *clear,
                                                     void *session, UINT ncast, const void *cast, const GUID *iid,
                                                     void **out) {
    void *real = vs_real(obj), *d10 = NULL;
    D3D12_HEAP_PROPERTIES h = *hp;
    h.CreationNodeMask = h.VisibleNodeMask = 0;
    D3D12_HEAP_FLAGS f = flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES |
                                  D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES | D3D12_HEAP_FLAG_ALLOW_DISPLAY);
    D3D12_RESOURCE_DESC1 dd = *(const D3D12_RESOURCE_DESC1 *)desc1;
    mem_desc_to_desktop((D3D12_RESOURCE_DESC *)&dd); /* DESC1 extends DESC */
    const void *orig_desc1 = desc1;
    desc1 = &dd;
    HRESULT hr = ID3D12Device_QueryInterface((ID3D12Device *)real, &IID_Device10_, &d10);
    if (SUCCEEDED(hr)) {
        PFN_CCR3 fn = (PFN_CCR3)(*(void ***)d10)[DEVICE10_CREATE_COMMITTED_RESOURCE3];
        hr = fn(d10, &h, f, desc1, layout, clear, NULL, ncast, cast, iid, out);
        if (FAILED(hr) && (f & D3D12_HEAP_FLAG_ALLOW_DISPLAY))
            hr = fn(d10, &h, f & ~D3D12_HEAP_FLAG_ALLOW_DISPLAY, desc1, layout, clear, NULL, ncast, cast, iid, out);
        if (SUCCEEDED(hr) && out) mem_ledger_committed(obj, &h, *out);
        ((ID3D12Device *)d10)->lpVtbl->Release((ID3D12Device *)d10);
    }
    const D3D12_RESOURCE_DESC *d = orig_desc1;
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 8 || FAILED(hr))
        vs_log("d3d12_xs: CreateCommittedResource3(heap=%d flags=%#x dim=%d %llux%u fmt=%d flags=%#x layout=%u) -> %#lx",
               hp->Type, flags, d->Dimension, (unsigned long long)d->Width, d->Height, d->Format, d->Flags, layout,
               (unsigned long)hr);
    return hr;
}

/* ---- Descriptors (descriptors.c) ---------------------------------------
 * Title-facing descriptor heaps are VIspot-owned memory; view creation and
 * copies operate on records in that memory (analysis/memory-and-descriptors.md). */
static HRESULT WINAPI dev_create_descriptor_heap(void *obj, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
                                                 const GUID *iid, void **out) {
    (void)obj; (void)iid;
    return desc_create_heap(desc, out);
}
static void WINAPI dev_create_cbv(void *obj, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_CONSTANT_BUFFER_VIEW_DESC d;
    if (desc) { d = *desc; d.BufferLocation = mem_translate_va(d.BufferLocation); }
    desc_create_cbv(desc ? &d : NULL, h.ptr, desc ? desc->BufferLocation : 0);
}
static void WINAPI dev_create_srv(void *obj, ID3D12Resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *d,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_SHADER_RESOURCE_VIEW_DESC c;
    uint64_t extra = 0; /* bytes past FirstElement * stride (see dev_create_srv_x) */
    /* Raytracing acceleration-structure SRVs carry a GPU VA. */
    if (d && d->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        c = *d; c.RaytracingAccelerationStructure.Location = mem_translate_va(c.RaytracingAccelerationStructure.Location);
        d = &c;
    } else if (d && d->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && res) {
        /* A title placed buffer: the backend buffer over its current pages,
         * shifted by its start offset. */
        uint64_t delta = 0;
        ID3D12Resource *b = mem_buffer_backing(res, &delta, NULL);
        if (b != res || delta) {
            UINT stride = buffer_view_stride(d->Buffer.StructureByteStride,
                                             !!(d->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW), d->Format);
            c = *d;
            c.Buffer.FirstElement += delta / stride;
            extra = delta % stride;
            d = &c;
            res = b;
        }
    }
    desc_create_srv(res, d, h.ptr, extra);
}
static void WINAPI dev_create_uav(void *obj, ID3D12Resource *res, ID3D12Resource *ctr,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC *d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC c;
    uint64_t extra = 0; /* bytes past FirstElement * stride (see dev_create_srv_x) */
    if (d && d->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && res) {
        uint64_t delta = 0, cdelta = 0;
        ID3D12Resource *b = mem_buffer_backing(res, &delta, NULL), *cb = mem_buffer_backing(ctr, &cdelta, NULL);
        if (b != res || delta || cb != ctr || cdelta) {
            UINT stride = buffer_view_stride(d->Buffer.StructureByteStride,
                                             !!(d->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW), d->Format);
            c = *d;
            c.Buffer.FirstElement += delta / stride;
            extra = delta % stride;
            if (ctr) c.Buffer.CounterOffsetInBytes += cdelta;
            d = &c;
            res = b;
            ctr = cb;
        }
    }
    desc_create_uav(res, ctr, d, h.ptr, extra);
}
static void WINAPI dev_create_rtv(void *obj, ID3D12Resource *res, const D3D12_RENDER_TARGET_VIEW_DESC *d,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) { desc_create_rtv(res, d, h.ptr); }
static void WINAPI dev_create_dsv(void *obj, ID3D12Resource *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *d,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) { desc_create_dsv(res, d, h.ptr); }
static void WINAPI dev_create_sampler(void *obj, const D3D12_SAMPLER_DESC *d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    desc_create_sampler(d, h.ptr);
}
/* Device slot 61: CreateSamplerX(D3D12XBOX_SAMPLER_DESC*, DestDescriptor)
 * (official d3d12_xs.h). Our own layout of the 108-byte descriptor; the
 * Xbox-only controls (min-mip filter, aniso threshold, degamma, coordinate
 * truncation, performance mip/Z) have no desktop equivalent and are dropped. */
typedef struct {
    UINT flags, filter_mag, filter_min, filter_mip, filter_z, filter_mode;
    D3D12_TEXTURE_ADDRESS_MODE address_u, address_v, address_w;
    FLOAT min_lod, max_lod, mip_lod_bias, mip_lod_bias_secondary;
    UINT max_anisotropy;
    FLOAT anisotropy_bias;
    UINT anisotropy_threshold;
    D3D12_COMPARISON_FUNC comparison;
    FLOAT border[4];
    UINT performance_mip, performance_z;
    UINT minmip_slope_u, minmip_offset_u, minmip_slope_vw, minmip_offset_vw;
} xbox_sampler_desc;
_Static_assert(sizeof(xbox_sampler_desc) == 108, "D3D12XBOX_SAMPLER_DESC");
static void xbox_sampler_to_desktop(const xbox_sampler_desc *x, D3D12_SAMPLER_DESC *d) {
    /* XY filter: 0 point, 1 bilinear, 2 aniso point, 3 aniso bilinear; mip: 0 none, 1 point, 2 linear. */
    UINT mag = x->filter_mag & 1, min = x->filter_min & 1, mip = x->filter_mip == 2;
    BOOL aniso = x->filter_min >= 2 || x->filter_mag >= 2;
    UINT reduction = x->filter_mode == 1 ? D3D12_FILTER_REDUCTION_TYPE_MINIMUM
                   : x->filter_mode == 2 ? D3D12_FILTER_REDUCTION_TYPE_MAXIMUM
                   : x->comparison > D3D12_COMPARISON_FUNC_NEVER && x->comparison <= D3D12_COMPARISON_FUNC_ALWAYS
                       ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    memset(d, 0, sizeof *d);
    d->Filter = aniso ? (D3D12_FILTER)(D3D12_ANISOTROPIC_FILTERING_BIT | (reduction << D3D12_FILTER_REDUCTION_TYPE_SHIFT) |
                                       D3D12_ENCODE_BASIC_FILTER(1, 1, mip, 0))
                      : D3D12_ENCODE_BASIC_FILTER(min, mag, mip, reduction);
    d->AddressU = x->address_u;
    d->AddressV = x->address_v;
    d->AddressW = x->address_w;
    d->MipLODBias = x->mip_lod_bias;
    d->MaxAnisotropy = x->max_anisotropy < 1 ? 1 : x->max_anisotropy > 16 ? 16 : x->max_anisotropy;
    d->ComparisonFunc = reduction == D3D12_FILTER_REDUCTION_TYPE_COMPARISON ? x->comparison : D3D12_COMPARISON_FUNC_NEVER;
    memcpy(d->BorderColor, x->border, sizeof d->BorderColor);
    d->MinLOD = x->min_lod;
    d->MaxLOD = x->filter_mip == 0 ? x->min_lod : x->max_lod; /* no mip filter: the base level only */
}
static void WINAPI dev_create_sampler_x(void *obj, const xbox_sampler_desc *x, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!x) return;
    D3D12_SAMPLER_DESC d;
    xbox_sampler_to_desktop(x, &d);
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 4 || vs_should_log(k))
        vs_log("d3d12_xs: CreateSamplerX #%ld: filter mag %u min %u mip %u mode %u cmp %d flags %#x -> D3D12 filter %#x",
               (long)k, x->filter_mag, x->filter_min, x->filter_mip, x->filter_mode, x->comparison, x->flags,
               (unsigned)d.Filter);
    desc_create_sampler(&d, h.ptr);
}

/* Device slot 81: GetFrameStatisticsX(token, typeSet, *count, *stats)
 * (official d3d12_xs.h), polled every frame. No present/display timing
 * history is kept, so it reports "not available yet" (S_FALSE with no
 * entries), as the runtime does for frames without statistics. */
static HRESULT WINAPI dev_get_frame_statistics_x(void *obj, UINT64 token, UINT types, UINT *count, void *stats) {
    const UINT known = 0x1 | 0x2 | 0x4 | 0x100 | 0x1000 | 0x10000 | 0x100000;
    if (!count || !types || (types & ~known) || (*count && !stats)) return E_INVALIDARG;
    *count = 0;
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k == 1)
        vs_log("d3d12_xs: GetFrameStatisticsX(token %llu, types %#x): no statistics kept, returning S_FALSE",
               (unsigned long long)token, types);
    return S_FALSE;
}

static void WINAPI dev_copy_descriptors(void *obj, UINT ndst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst,
                                        const UINT *dsz, UINT nsrc, const D3D12_CPU_DESCRIPTOR_HANDLE *src,
                                        const UINT *ssz, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    desc_copy(ndst, dst, dsz, nsrc, src, ssz);
}
static void WINAPI dev_copy_descriptors_simple(void *obj, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                               D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    desc_copy_simple(n, dst.ptr, src.ptr);
}

/* ---- Command-list methods taking descriptor heaps / CPU handles -------- */
static void WINAPI list_set_descriptor_heaps(void *obj, UINT n, void *const *hs) {
    void *b[4] = {0};
    vkx_graphics_clear_heaps(obj);
    for (UINT i = 0; i < n && i < 4; i++) {
        b[i] = desc_backend_heap(hs[i]);
        desc_record_graphics_heap(obj, hs[i]);
    }
    ID3D12GraphicsCommandList_SetDescriptorHeaps((ID3D12GraphicsCommandList *)vs_real(obj), n < 4 ? n : 4,
                                                 (ID3D12DescriptorHeap *const *)b);
}
static void WINAPI list_om_set_render_targets(void *obj, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rtv,
                                              BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *dsv) {
    D3D12_CPU_DESCRIPTOR_HANDLE r[8], d;
    for (UINT i = 0; i < n && i < 8; i++)
        r[i].ptr = (SIZE_T)desc_resolve_cpu(single ? rtv[0].ptr + (SIZE_T)i * 32 : rtv[i].ptr);
    if (dsv) d.ptr = (SIZE_T)desc_resolve_cpu(dsv->ptr);
    vs_meta(obj)->flags &= ~LIST_FLAG_PRESENT_RT;
    list_draw_state *state = draw_state(obj);
    state->num_rtvs = n < 8 ? n : 8;
    state->native_bound = NULL;
    for (UINT i = 0; i < 8; i++)
        state->rtv[i] = i < state->num_rtvs ? (DXGI_FORMAT)desc_format_of_cpu(single ? rtv[0].ptr + (SIZE_T)i * 32 : rtv[i].ptr) : 0;
    state->dsv = dsv ? (DXGI_FORMAT)desc_format_of_cpu(dsv->ptr) : DXGI_FORMAT_UNKNOWN;
    state->rt0 = n ? desc_resource_of_cpu(single ? rtv[0].ptr : rtv[0].ptr) : NULL;
    ui_probe_note_rt(state->rt0);
    state->ds = dsv ? desc_resource_of_cpu(dsv->ptr) : NULL;
    for (UINT i = 0; i < n && i < 8; i++) {
        void *res = desc_resource_of_cpu(single ? rtv[0].ptr + (SIZE_T)i * 32 : rtv[i].ptr);
        if (present_is_source(res)) {
            static volatile LONG k;
            VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: present target %p bound as RTV %u of %u", res, i, n);
            vs_meta(obj)->flags |= LIST_FLAG_PRESENT_RT;
        }
    }
    ID3D12GraphicsCommandList_OMSetRenderTargets((ID3D12GraphicsCommandList *)vs_real(obj), n < 8 ? n : 8,
                                                 n ? r : NULL, FALSE, dsv ? &d : NULL);
}
static void WINAPI list_clear_dsv(void *obj, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth,
                                  UINT8 stencil, UINT nr, const D3D12_RECT *rects) {
    h.ptr = (SIZE_T)desc_resolve_cpu(h.ptr);
    ID3D12GraphicsCommandList_ClearDepthStencilView((ID3D12GraphicsCommandList *)vs_real(obj), h, f, depth, stencil,
                                                    nr, rects);
}
static void WINAPI list_clear_rtv(void *obj, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT *color, UINT nr,
                                  const D3D12_RECT *rects) {
    if (present_is_source(desc_resource_of_cpu(h.ptr))) {
        static volatile LONG k;
        VS_LOG_ONCE_PER_POW2(k, "d3d12_xs: present target cleared (%g %g %g %g)", color ? color[0] : 0.0,
                             color ? color[1] : 0.0, color ? color[2] : 0.0, color ? color[3] : 0.0);
    }
    void *cleared = ui_probe_frame() ? desc_resource_of_cpu(h.ptr) : NULL;
    h.ptr = (SIZE_T)desc_resolve_cpu(h.ptr);
    ID3D12GraphicsCommandList_ClearRenderTargetView((ID3D12GraphicsCommandList *)vs_real(obj), h, color, nr, rects);
    if (cleared && ui_is_interface(cleared) && (!ui_locked || cleared == ui_locked) &&
        (uip_frame_a < 0 || d3d12_present_count == uip_frame_a))
        ui_probe_capture(obj, UIP_CLEAR, (ID3D12Resource *)cleared, D3D12_RESOURCE_STATE_RENDER_TARGET);
}
static void WINAPI list_clear_uav_uint(void *obj, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                       ID3D12Resource *res, const UINT *v, UINT nr, const D3D12_RECT *rects) {
    c.ptr = (SIZE_T)desc_resolve_cpu(c.ptr);
    res = mem_buffer_backing(res, NULL, NULL);
    ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint((ID3D12GraphicsCommandList *)vs_real(obj), desc_resolve_gpu(g), c, res, v,
                                                           nr, rects);
}
static void WINAPI list_clear_uav_float(void *obj, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                        ID3D12Resource *res, const FLOAT *v, UINT nr, const D3D12_RECT *rects) {
    c.ptr = (SIZE_T)desc_resolve_cpu(c.ptr);
    res = mem_buffer_backing(res, NULL, NULL);
    ID3D12GraphicsCommandList_ClearUnorderedAccessViewFloat((ID3D12GraphicsCommandList *)vs_real(obj), desc_resolve_gpu(g), c, res, v,
                                                            nr, rects);
}

static void patch_backend_abi(void *real) {
    ID3D12Device *d = (ID3D12Device *)real;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 0x10000,
                              .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
                              .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_DESC hd = {.SizeInBytes = 0x10000, .Properties = hp};
    D3D12_DESCRIPTOR_HEAP_DESC dd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                     .NumDescriptors = 16,
                                     .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    void *res = NULL, *heap = NULL, *dheap = NULL;
    ID3D12Device_CreateCommittedResource(d, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                         D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, &res);
    ID3D12Device_CreateHeap(d, &hd, &IID_ID3D12Heap, &heap);
    ID3D12Device_CreateDescriptorHeap(d, &dd, &IID_ID3D12DescriptorHeap, &dheap);
    static const abi_slot res_slots[] = {{10, 0} /* GetDesc */};
    static const abi_slot heap_slots[] = {{8, 0} /* GetDesc */};
    static const abi_slot dheap_slots[] = {{8, 0} /* GetDesc (16 B) */,
                                           {9, 1} /* GetCPUDescriptorHandleForHeapStart (8 B) */,
                                           {10, 1} /* GetGPUDescriptorHandleForHeapStart (8 B) */};
    if (res) abi_patch_object(res, res_slots, 1, "ID3D12Resource");
    else vs_log("d3d12_xs: ABI probe resource creation failed");
    if (heap) abi_patch_object(heap, heap_slots, 1, "ID3D12Heap");
    else vs_log("d3d12_xs: ABI probe heap creation failed");
    if (dheap) abi_patch_object(dheap, dheap_slots, 3, "ID3D12DescriptorHeap");
    else vs_log("d3d12_xs: ABI probe descriptor heap creation failed");
    /* Probe objects are kept: their vtables stay patched for the process lifetime. */
}

/* Device slots that are layout-identical to desktop ID3D12Device (0..41). */
#define DEVICE_FORWARD_SLOTS 42
#define XOBJ_BODY 0x2000

__declspec(dllexport) HRESULT D3D12XboxCreateDevice(void *adapter, const uint32_t *params,
                                                    const GUID *riid, void **out) {
    char g[40];
    vs_fmt_guid_ext(riid, g, sizeof g);
    vs_log("d3d12_xs: D3D12XboxCreateDevice(adapter=%p, params=%p [ver=%#x +8=%#x +20=%#x "
           "+24=%#x +28=%#x +3c=%#x], iid={%s})",
           adapter, (const void *)params, params ? params[0] : 0, params ? params[2] : 0,
           params ? params[8] : 0, params ? params[9] : 0, params ? params[10] : 0,
           params ? params[15] : 0, g);
    if (!out) return E_POINTER;
    *out = NULL;
    if (!load_backend()) return E_FAIL;
    void *real = NULL;
    HRESULT hr = p_create_device(NULL, 0xc100 /* D3D_FEATURE_LEVEL_12_1 */, riid, &real);
    if (FAILED(hr)) {
        vs_log("d3d12_xs: backend D3D12CreateDevice({%s}) failed %#lx", g, (unsigned long)hr);
        return hr;
    }
    void *dev = vs_xobj_new("d3d12_xs.dll", "ID3D12DeviceX", real, DEVICE_FORWARD_SLOTS, XOBJ_BODY);
    if (!dev) return E_OUTOFMEMORY;
    vs_meta(dev)->slots[0] = (void *)dev_query_interface;
    vs_meta(dev)->slots[25] = (void *)dev_get_alloc_info; /* GetResourceAllocationInfo (struct return, Xbox desc) */
    vs_meta(dev)->slots[27] = (void *)dev_create_committed_resource;
    vs_meta(dev)->slots[38] = (void *)dev_get_copyable_footprints;
    vs_meta(dev)->slots[108] = (void *)dev_get_alloc_info1; /* +0x360 */
    vs_meta(dev)->slots[26] = (void *)vs_fwdswap_26; /* GetCustomHeapProperties */
    vs_meta(dev)->slots[43] = (void *)vs_fwdret8_43; /* GetAdapterLuid (LUID, 8 B in RAX) */
    vs_meta(dev)->slots[48] = (void *)dev_create_queue_x;  /* +0x180 */
    vs_meta(dev)->slots[73] = (void *)dev_create_list_x;   /* +0x248 */
    present_device_slots(vs_meta(dev)->slots);
    patch_backend_abi(real);
    mem_init(real);
    title_install_sleep_hook();
    desc_init(real);
    vs_meta(dev)->slots[133] = (void *)dev_create_placed_resource_x; /* +0x428 */
    vs_meta(dev)->slots[14] = (void *)dev_create_descriptor_heap;    /* +0x70 */
    vs_meta(dev)->slots[17] = (void *)dev_create_cbv;                /* +0x88 */
    vs_meta(dev)->slots[18] = (void *)dev_create_srv;                /* +0x90 */
    vs_meta(dev)->slots[19] = (void *)dev_create_uav;
    vs_meta(dev)->slots[20] = (void *)dev_create_rtv;
    vs_meta(dev)->slots[21] = (void *)dev_create_dsv;
    vs_meta(dev)->slots[22] = (void *)dev_create_sampler;
    vs_meta(dev)->slots[23] = (void *)dev_copy_descriptors;
    vs_meta(dev)->slots[24] = (void *)dev_copy_descriptors_simple;
    vs_meta(dev)->slots[70] = (void *)dev_create_srv_x; /* +0x230 */
    vs_meta(dev)->slots[71] = (void *)dev_create_uav_x; /* +0x238 CreatePlacedRawUnorderedAccessViewX */
    vs_meta(dev)->slots[62] = (void *)dev_create_compute_pso_x; /* +0x1f0 */
    vs_meta(dev)->slots[61] = (void *)dev_create_sampler_x;      /* +0x1e8 CreateSamplerX */
    vs_meta(dev)->slots[81] = (void *)dev_get_frame_statistics_x; /* +0x288 GetFrameStatisticsX */
    vs_meta(dev)->slots[74] = (void *)dev_register_memory_x;    /* +0x250 */
    vs_meta(dev)->slots[86] = (void *)dev_create_pso_stream_x;  /* +0x2b0 */
    vs_meta(dev)->slots[67] = (void *)dev_create_pso_x67;       /* +0x218 */
    vs_meta(dev)->slots[55] = (void *)dev_create_pso_x55;       /* +0x1b8 */
    vs_meta(dev)->slots[57] = (void *)dev_create_pso_x57;       /* +0x1c8: same shape (desc, IID_PSO, out) */
    vs_meta(dev)->slots[41] = (void *)dev_create_command_signature;
    vs_meta(dev)->slots[10] = (void *)dev_create_graphics_pso;
    vs_meta(dev)->slots[11] = (void *)dev_create_compute_pso;
    vs_meta(dev)->slots[127] = (void *)dev_create_committed_resource3; /* +0x3f8 */
    vs_meta(dev)->slots[8] = (void *)dev_create_queue;
    vs_meta(dev)->slots[9] = (void *)dev_create_allocator;
    vs_meta(dev)->slots[36] = (void *)dev_create_fence;
    vs_meta(dev)->slots[16] = (void *)dev_create_root_signature;
    vs_meta(dev)->slots[12] = (void *)dev_create_list;
    vs_log("d3d12_xs: device %p wraps backend device %p", dev, real);
    *out = dev;
    return S_OK;
}

/* Observed: titles pass a 32-byte config whose +4 is a page-count-derived value
 * before reserving the GPU VA range with XMemVirtualAlloc. vkd3d-proton manages
 * its own VA space, so the configuration is accepted and logged. */
/* `vispot precompile` (tools/precompile.c): creates a backend device without
 * the title and compiles the mesh PSO corpus into the pipeline store.
 * Returns the number of failed compiles, or -1. */
__declspec(dllexport) int WINAPI VispotPrecompileMesh(int threads) {
    if (!load_backend()) return -1;
    void *real = NULL;
    HRESULT hr = p_create_device(NULL, 0xc100 /* D3D_FEATURE_LEVEL_12_1 */, &IID_ID3D12Device, &real);
    if (FAILED(hr) || !real) {
        vs_log("vispot precompile: backend D3D12CreateDevice failed %#lx", (unsigned long)hr);
        return -1;
    }
    patch_backend_abi(real);
    desc_init(real); /* RDNA2 executor: translator flags and backend VkDevice */
    int rc = pso_stream_precompile(real, threads);
    ID3D12Device_Release((ID3D12Device *)real);
    return rc;
}

/* Offline warmer for the recorded compute and mesh corpora. */
/* Headless pipeline memory probe (story-loading 12.24); see vkx_pipeline_probe. */
__declspec(dllexport) int WINAPI VispotPipelineProbe(int limit, int keep) {
    if (!load_backend()) return -1;
    void *real = NULL;
    HRESULT hr = p_create_device(NULL, 0xc100 /* D3D_FEATURE_LEVEL_12_1 */, &IID_ID3D12Device, &real);
    if (FAILED(hr) || !real) return -1;
    patch_backend_abi(real);
    desc_init(real);
    int rc = vkx_pipeline_probe(limit, keep);
    ID3D12Device_Release((ID3D12Device *)real);
    return rc;
}

__declspec(dllexport) int WINAPI VispotPrecompileAll(int threads) {
    if (!load_backend()) return -1;
    void *real = NULL;
    HRESULT hr = p_create_device(NULL, 0xc100 /* D3D_FEATURE_LEVEL_12_1 */, &IID_ID3D12Device, &real);
    if (FAILED(hr) || !real) {
        vs_log("vispot precompile: backend D3D12CreateDevice failed %#lx", (unsigned long)hr);
        return -1;
    }
    patch_backend_abi(real);
    desc_init(real);
    char only[32] = "";
    GetEnvironmentVariableA("VISPOT_PRECOMPILE_ONLY", only, sizeof only);
    int rc_cs = 0, rc_mesh = 0;
    if (!only[0] || !strcmp(only, "all") || !strcmp(only, "compute")) rc_cs = vkx_precompile(threads);
    if (!only[0] || !strcmp(only, "all") || !strcmp(only, "mesh")) rc_mesh = pso_stream_precompile(real, threads);
    ID3D12Device_Release((ID3D12Device *)real);
    if (rc_cs < 0 || rc_mesh < 0) return -1;
    return rc_cs + rc_mesh;
}

__declspec(dllexport) HRESULT D3D12ConfigureVirtualMemoryX(const uint32_t *cfg) {
    vs_log("d3d12_xs: D3D12ConfigureVirtualMemoryX(%p) [+0=%#x +4=%#x +8=%#x +c=%#x]",
           (const void *)cfg, cfg ? cfg[0] : 0, cfg ? cfg[1] : 0, cfg ? cfg[2] : 0,
           cfg ? cfg[3] : 0);
    return S_OK;
}

/* D3D12_VERSIONED_ROOT_SIGNATURE_DESC: Flags at +0x28 for both 1.0 and 1.1.
 * Xbox titles OR in console-only bits (e.g. 0x03000000); strip bits unknown to
 * desktop D3D12 before forwarding. */
#define DESKTOP_ROOT_FLAGS_MASK 0x0000ffffu
/* GDKX D3D12XBOX_ROOT_SIGNATURE_FLAG_INTERNAL_XDXR. */
#define XBOX_ROOT_INTERNAL_XDXR 0x03000000u

__declspec(dllexport) HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc, ID3DBlob **blob, ID3DBlob **err) {
    if (!load_backend() || !p_serialize_versioned) return E_FAIL;
    if (!desc) return E_INVALIDARG;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy = *desc;
    const BOOL v10 = copy.Version == D3D_ROOT_SIGNATURE_VERSION_1_0;
    if (!v10 && copy.Version != D3D_ROOT_SIGNATURE_VERSION_1_1)
        return p_serialize_versioned(desc, (void **)blob, (void **)err);
    uint32_t flags = v10 ? copy.Desc_1_0.Flags : copy.Desc_1_1.Flags;
    const BOOL builder = builder_requested() && (flags & XBOX_ROOT_INTERNAL_XDXR) == XBOX_ROOT_INTERNAL_XDXR;
    if (flags & ~DESKTOP_ROOT_FLAGS_MASK) {
        static volatile LONG once;
        if (InterlockedExchange(&once, 1) == 0)
            vs_log("d3d12_xs: stripping Xbox root signature flags %#x", flags & ~DESKTOP_ROOT_FLAGS_MASK);
        flags &= DESKTOP_ROOT_FLAGS_MASK;
        if (v10) copy.Desc_1_0.Flags = flags;
        else copy.Desc_1_1.Flags = flags;
    }
    D3D12_ROOT_PARAMETER params10[64];
    D3D12_ROOT_PARAMETER1 params11[64];
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC extended = copy;
    if (builder && v10 && copy.Desc_1_0.NumParameters <= ARRAYSIZE(params10) - 2) {
        UINT n = copy.Desc_1_0.NumParameters;
        if (n) memcpy(params10, copy.Desc_1_0.pParameters, n * sizeof *params10);
        params10[n] = (D3D12_ROOT_PARAMETER){.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV,
            .Descriptor = {BVH_BUILDER_REGISTER, BVH_BUILDER_SPACE}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL};
        params10[n + 1] = (D3D12_ROOT_PARAMETER){.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
            .Constants = {BVH_THREAD_LIMIT_REGISTER, BVH_THREAD_LIMIT_SPACE, BVH_THREAD_LIMIT_WORDS},
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL};
        extended.Desc_1_0.NumParameters = n + 2;
        extended.Desc_1_0.pParameters = params10;
    } else if (builder && !v10 && copy.Desc_1_1.NumParameters <= ARRAYSIZE(params11) - 2) {
        UINT n = copy.Desc_1_1.NumParameters;
        if (n) memcpy(params11, copy.Desc_1_1.pParameters, n * sizeof *params11);
        params11[n] = (D3D12_ROOT_PARAMETER1){.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV,
            .Descriptor = {BVH_BUILDER_REGISTER, BVH_BUILDER_SPACE, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE},
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL};
        params11[n + 1] = (D3D12_ROOT_PARAMETER1){.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
            .Constants = {BVH_THREAD_LIMIT_REGISTER, BVH_THREAD_LIMIT_SPACE, BVH_THREAD_LIMIT_WORDS},
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL};
        extended.Desc_1_1.NumParameters = n + 2;
        extended.Desc_1_1.pParameters = params11;
    }
    if (builder) {
        ID3DBlob *diagnostic = NULL;
        HRESULT hr = p_serialize_versioned(&extended, (void **)blob, (void **)&diagnostic);
        if (SUCCEEDED(hr)) {
            if (err) *err = diagnostic;
            else if (diagnostic) ID3D10Blob_Release(diagnostic);
            return hr;
        }
        if (diagnostic) ID3D10Blob_Release(diagnostic);
        vs_log("d3d12_xs: builder root extension rejected (%#lx), keeping original root layout", (unsigned long)hr);
    }
    return p_serialize_versioned(&copy, (void **)blob, (void **)err);
}

__declspec(dllexport) HRESULT WINAPI D3D12CreateRootSignatureDeserializer(const void *data, SIZE_T size,
                                                                         REFIID riid, void **out) {
    if (!load_backend() || !p_create_deserializer) return E_FAIL;
    return p_create_deserializer(data, size, riid, out);
}
