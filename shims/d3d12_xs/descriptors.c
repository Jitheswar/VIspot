/* d3d12_xs descriptor-heap emulation (MIT OR Apache-2.0), clean-room.
 * Design and evidence: analysis/memory-and-descriptors.md.
 *
 * Xbox titles treat descriptor-heap memory as their own (the title builds a
 * free list inside it). So every heap handed to the title is plain committed
 * memory (MEM_WRITE_WATCH); CPU handles are real pointers into it.
 *  - Views are created once in a growable CPU-only backend "staging" pool under
 *    a process-wide view id; the title slot receives a 32-byte record holding
 *    that id (opaque to the title, which only copies descriptors around).
 *  - Shader-visible heaps have a backend "shadow" heap with identical indices;
 *    GPU handles handed to the title are the shadow's, so root descriptor
 *    tables and translated shaders index the shadow directly.
 *  - Before every ExecuteCommandLists, write-watch-dirty pages of shader-visible
 *    title heaps are rescanned and changed records are copied staging->shadow.
 */
#define COBJMACROS
#include "vispot_shim.h"
#include <d3d12.h>
#include "vs_xobj.h"
#include "d3d12_xs_internal.h"
#include "vkexec.h"

#define SLOT 32u
#define REC_MAGIC 0x56445356u /* 'VSDV' */
#define STAGING_BLOCK 65536u
#define MAX_STAGING_BLOCKS 4096u
#define MAX_HEAPS 1024u
#define SHADER_VISIBLE_MAX 1000000u /* desktop D3D12 limit (Xbox allows more) */

typedef struct {
    uint32_t magic, id, type, check; /* check = ~id */
    uint32_t pad[4];
} rec_t;
_Static_assert(sizeof(rec_t) == SLOT, "record size");

typedef struct {
    ID3D12DescriptorHeap *heap[MAX_STAGING_BLOCKS];
    uint64_t cpu[MAX_STAGING_BLOCKS];
    uint32_t next; /* next free view index */
} staging_t;

typedef struct dheap {
    uint8_t *mem;
    uint64_t bytes;
    D3D12_DESCRIPTOR_HEAP_DESC desc;  /* as requested by the title */
    ID3D12DescriptorHeap *shadow;     /* backend heap (shader-visible: shadow) */
    uint64_t shadow_cpu, shadow_gpu;
    uint32_t shadow_n;
    uint32_t *slot_view; /* view id currently in shadow slot (0 = none) */
    uint32_t *slot_ser;  /* residency serial of the reserved texture that slot references (0 = none) */
    void *wrapper;
    vkx_heap *vkx; /* RDNA2 executor's AMD-slot mirror (vkexec.c), CBV_SRV_UAV only */
} dheap_t;

static SRWLOCK lock = SRWLOCK_INIT;
static ID3D12Device *dev;
static UINT inc[4];
static staging_t staging[4];
static dheap_t *heaps[MAX_HEAPS];
static uint32_t nheaps;
static volatile LONG next_id = 1;
/* view id -> staging index (ids are dense, per process); grows on demand. */
static uint32_t *id_stage, *id_type, id_cap;
static void **id_res;   /* resource each RTV/UAV/SRV view was made for (diagnostics) */
static uint32_t id_res_cap;
typedef enum { V_CBV, V_SRV, V_UAV, V_RTV, V_DSV, V_SAMPLER } view_kind;
static uint8_t *id_kind, *id_fmt; /* id_fmt: DXGI format of RTV/DSV views */

static int shader_visible(const D3D12_DESCRIPTOR_HEAP_DESC *d) {
    return (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
           (d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
}

/* Backend default (desktop) convention: (this, &ret). Our own process patched
 * the descriptor-heap vtable for the title, so go through the originals. */
static void heap_starts(ID3D12DescriptorHeap *h, uint64_t *cpu, uint64_t *gpu) {
    void **v = *(void ***)h;
    typedef void *(*PFN)(void *, uint64_t *);
    void *c = abi_original(v, 9), *g = abi_original(v, 10);
    *cpu = 0;
    if (gpu) *gpu = 0;
    ((PFN)(c ? c : v[9]))(h, cpu);
    if (gpu) ((PFN)(g ? g : v[10]))(h, gpu);
}

void desc_init(void *real_device) {
    dev = real_device;
    for (int t = 0; t < 4; t++) inc[t] = ID3D12Device_GetDescriptorHandleIncrementSize(dev, t);
    vkx_init(real_device);
}

/* Allocates a staging slot for a new view of type t; returns its CPU handle. */
static uint64_t staging_alloc(int t, uint32_t *id_out) {
    staging_t *s = &staging[t];
    uint32_t idx = s->next++;
    uint32_t b = idx / STAGING_BLOCK;
    if (b >= MAX_STAGING_BLOCKS) return 0;
    if (!s->heap[b]) {
        D3D12_DESCRIPTOR_HEAP_DESC d = {.Type = t, .NumDescriptors = STAGING_BLOCK};
        if (FAILED(ID3D12Device_CreateDescriptorHeap(dev, &d, &IID_ID3D12DescriptorHeap, (void **)&s->heap[b])))
            return 0;
        heap_starts(s->heap[b], &s->cpu[b], NULL);
        VS_INFO("d3d12_xs: staging block %u for descriptor type %d", b, t);
    }
    uint32_t id = (uint32_t)InterlockedIncrement(&next_id) - 1;
    if (id >= id_cap) {
        uint32_t cap = id_cap ? id_cap * 2 : 1u << 16;
        while (cap <= id) cap *= 2;
        uint32_t *a = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(uint32_t));
        uint32_t *bt = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(uint32_t));
        if (!a || !bt) return 0;
        if (id_stage) {
            memcpy(a, id_stage, id_cap * sizeof(uint32_t));
            memcpy(bt, id_type, id_cap * sizeof(uint32_t));
            HeapFree(GetProcessHeap(), 0, id_stage);
            HeapFree(GetProcessHeap(), 0, id_type);
        }
        id_stage = a; id_type = bt; id_cap = cap;
    }
    id_stage[id] = idx;
    id_type[id] = (uint32_t)t;
    *id_out = id;
    return s->cpu[b] + (uint64_t)(idx % STAGING_BLOCK) * inc[t];
}

static uint64_t staging_handle(uint32_t id) {
    if (!id || id >= id_cap) return 0;
    int t = (int)id_type[id];
    uint32_t idx = id_stage[id];
    return staging[t].cpu[idx / STAGING_BLOCK] + (uint64_t)(idx % STAGING_BLOCK) * inc[t];
}

static dheap_t *heap_of(uint64_t cpu, uint32_t *index) {
    for (uint32_t i = 0; i < nheaps; i++) {
        dheap_t *h = heaps[i];
        if (cpu >= (uint64_t)h->mem && cpu < (uint64_t)h->mem + h->bytes) {
            *index = (uint32_t)((cpu - (uint64_t)h->mem) / SLOT);
            return h;
        }
    }
    return NULL;
}

static int read_rec(const uint8_t *p, uint32_t *id) {
    const rec_t *r = (const rec_t *)p;
    if (r->magic != REC_MAGIC || r->check != ~r->id || !r->id || r->id >= id_cap) return 0;
    *id = r->id;
    return 1;
}

/* Descriptor-sync telemetry (always on, guarded by `lock`): what the
 * write-watch rescan costs and how many shadow slots really change, logged
 * per frame every DS_LOG_PRESENTS presents. `in_sync` attributes changes to
 * the rescan; the rest come from device copies/creates (already exact). */
#define DS_LOG_PRESENTS 300
static struct {
    uint64_t calls, ticks, gww_ticks, pages, scanned, sync_changed, other_changed, max_ticks;
    LONG64 present0;
    int in_sync;
} ds;

/* Copies view `id` into the shadow slot if it differs. Caller holds lock. */
static void shadow_update(dheap_t *h, uint32_t index, uint32_t id) {
    if (!h->shadow_gpu || index >= h->shadow_n || h->slot_view[index] == id) return;
    if (ds.in_sync) ds.sync_changed++; else ds.other_changed++;
    if (index >= 327680u && index <= 327900u) {
        static int probe_on = -1;
        static volatile LONG slot_logs;
        if (probe_on < 0) probe_on = GetEnvironmentVariableA("VISPOT_CS_PROBE", NULL, 0) != 0;
        if (probe_on && InterlockedIncrement(&slot_logs) <= 24) {
            void *res = id < id_res_cap ? id_res[id] : NULL;
            vs_log("d3d12_xs: cs probe slot write: heap gpu %#llx slot %u <- view %u (kind %u res %p) via %s (frame %lld)",
                   (unsigned long long)h->shadow_gpu, index, id, id < id_res_cap ? (unsigned)id_kind[id] : 99u, res,
                   ds.in_sync ? "desc_sync(write-watch)" : "direct(create/copy)", (long long)d3d12_present_count);
        }
    }
    if (h->slot_view[index] == UINT32_MAX) { /* reserved for raw-table textures */
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 4) vs_log("d3d12_xs: WARNING title view in reserved raw-table slot %u", index);
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {(SIZE_T)(h->shadow_cpu + (uint64_t)index * inc[h->desc.Type])};
    D3D12_CPU_DESCRIPTOR_HANDLE src = {(SIZE_T)staging_handle(id)};
    if (!src.ptr || (int)id_type[id] != (int)h->desc.Type) return;
    ID3D12Device_CopyDescriptorsSimple(dev, 1, dst, src, h->desc.Type);
    h->slot_view[index] = id;
    if (h->slot_ser) { /* texture residency: what this slot lets shaders reach */
        uint32_t old = h->slot_ser[index];
        void *res = id < id_res_cap && (id_kind[id] == V_SRV || id_kind[id] == V_UAV) ? id_res[id] : NULL;
        h->slot_ser[index] = res ? tex_slot_ref(res) : 0;
        if (old) tex_slot_unref(old);
    }
    if (h->vkx) vkx_heap_slot(h->vkx, index, id);
}

/* ---- heap wrapper (title-facing) --------------------------------------- */

static void *WINAPI heap_get_desc(void *ret, void *obj) { /* title: (ret, this) */
    dheap_t *h = vs_meta(obj)->user;
    memcpy(ret, &h->desc, sizeof h->desc);
    return ret;
}
static uint64_t WINAPI heap_get_cpu(void *obj) { return (uint64_t)((dheap_t *)vs_meta(obj)->user)->mem; }
static uint64_t WINAPI heap_get_gpu(void *obj) { return ((dheap_t *)vs_meta(obj)->user)->shadow_gpu; }

int desc_is_heap(void *obj) {
    for (uint32_t i = 0; i < nheaps; i++) if (heaps[i]->wrapper == obj) return 1;
    return 0;
}
void *desc_backend_heap(void *obj) {
    return desc_is_heap(obj) ? ((dheap_t *)vs_meta(obj)->user)->shadow : obj;
}

/* The title advances through its 32-byte slots, independent of the backend
 * descriptor size. A handle from a non-emulated heap goes through unchanged. */
D3D12_GPU_DESCRIPTOR_HANDLE desc_resolve_gpu(D3D12_GPU_DESCRIPTOR_HANDLE h) {
    AcquireSRWLockShared(&lock);
    for (uint32_t i = 0; i < nheaps; ++i) {
        const dheap_t *heap = heaps[i];
        if (!heap->shadow_gpu || h.ptr < heap->shadow_gpu) continue;
        uint64_t offset = h.ptr - heap->shadow_gpu;
        if (offset < heap->bytes && offset % SLOT == 0) {
            h.ptr = heap->shadow_gpu + offset / SLOT * inc[heap->desc.Type];
            break;
        }
    }
    ReleaseSRWLockShared(&lock);
    return h;
}

void desc_record_graphics_heap(void *list, void *obj) {
    if (desc_is_heap(obj)) vkx_graphics_heap(list, ((dheap_t *)vs_meta(obj)->user)->vkx);
}

HRESULT desc_create_heap(const D3D12_DESCRIPTOR_HEAP_DESC *desc, void **out) {
    if (!desc || !out) return E_INVALIDARG;
    *out = NULL;
    dheap_t *h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *h);
    if (!h) return E_OUTOFMEMORY;
    h->desc = *desc;
    h->bytes = (uint64_t)desc->NumDescriptors * SLOT;
    h->mem = VirtualAlloc(NULL, (SIZE_T)(h->bytes ? h->bytes : SLOT),
                          MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    D3D12_DESCRIPTOR_HEAP_DESC sd = *desc;
    sd.NodeMask = 0;
    if (shader_visible(desc)) {
        uint32_t max = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 2048 : SHADER_VISIBLE_MAX;
        if (sd.NumDescriptors > max) {
            vs_log("d3d12_xs: WARNING shader-visible heap type %d: %u descriptors, backend shadow clamped to %u",
                   desc->Type, desc->NumDescriptors, max);
            sd.NumDescriptors = max;
        }
    } else {
        sd.NumDescriptors = 1; /* CPU-only: views live in staging; shadow unused */
        sd.Flags = 0;
    }
    HRESULT hr = h->mem ? ID3D12Device_CreateDescriptorHeap(dev, &sd, &IID_ID3D12DescriptorHeap, (void **)&h->shadow)
                        : E_OUTOFMEMORY;
    if (FAILED(hr)) goto fail;
    if (shader_visible(desc)) {
        heap_starts(h->shadow, &h->shadow_cpu, &h->shadow_gpu);
        h->shadow_n = sd.NumDescriptors;
        h->slot_view = VirtualAlloc(NULL, (SIZE_T)h->shadow_n * sizeof(uint32_t), MEM_RESERVE | MEM_COMMIT,
                                    PAGE_READWRITE);
        if (!h->slot_view) { hr = E_OUTOFMEMORY; goto fail; }
        h->vkx = vkx_heap_create(h->shadow_gpu, h->shadow_n, desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && tex_residency_on()) {
            h->slot_ser = VirtualAlloc(NULL, (SIZE_T)h->shadow_n * sizeof(uint32_t), MEM_RESERVE | MEM_COMMIT,
                                       PAGE_READWRITE);
            if (!h->slot_ser) { hr = E_OUTOFMEMORY; goto fail; }
        }
    }
    h->wrapper = vs_xobj_new("d3d12_xs.dll", "ID3D12DescriptorHeapX", h->shadow, 8, 0x100);
    if (!h->wrapper) { hr = E_OUTOFMEMORY; goto fail; }
    vs_xmeta *m = vs_meta(h->wrapper);
    m->user = h;
    m->slots[8] = (void *)heap_get_desc;
    m->slots[9] = (void *)heap_get_cpu;
    m->slots[10] = (void *)heap_get_gpu;
    AcquireSRWLockExclusive(&lock);
    if (nheaps < MAX_HEAPS) heaps[nheaps++] = h;
    ReleaseSRWLockExclusive(&lock);
    vs_log("d3d12_xs: descriptor heap type=%d n=%u flags=%#x -> mem %p (shadow %u, gpu %#llx)", desc->Type,
           desc->NumDescriptors, desc->Flags, (void *)h->mem, h->shadow_n, (unsigned long long)h->shadow_gpu);
    *out = h->wrapper;
    return S_OK;
fail:
    vs_log("d3d12_xs: descriptor heap creation failed %#lx", (unsigned long)hr);
    if (h->shadow) ID3D12DescriptorHeap_Release(h->shadow);
    if (h->mem) VirtualFree(h->mem, 0, MEM_RELEASE);
    HeapFree(GetProcessHeap(), 0, h);
    return hr;
}

/* ---- view creation ------------------------------------------------------ */


static const int kind_type[] = {0, 0, 0, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
                                D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};

static void note_view_resource(uint32_t id, view_kind k, void *res, uint32_t fmt) {
    AcquireSRWLockExclusive(&lock);
    if (id >= id_res_cap) {
        uint32_t cap = id_res_cap ? id_res_cap * 2 : 1u << 16;
        while (cap <= id) cap *= 2;
        void **a = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof *a);
        uint8_t *kk = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap);
        uint8_t *ff = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap);
        if (!a || !kk || !ff) { ReleaseSRWLockExclusive(&lock); return; }
        if (id_res) {
            memcpy(a, id_res, id_res_cap * sizeof *a);
            memcpy(kk, id_kind, id_res_cap);
            memcpy(ff, id_fmt, id_res_cap);
            HeapFree(GetProcessHeap(), 0, id_res);
            HeapFree(GetProcessHeap(), 0, id_kind);
            HeapFree(GetProcessHeap(), 0, id_fmt);
        }
        id_res = a; id_kind = kk; id_fmt = ff; id_res_cap = cap;
    }
    id_res[id] = res;
    id_kind[id] = (uint8_t)k;
    id_fmt[id] = (uint8_t)fmt;
    ReleaseSRWLockExclusive(&lock);
}

/* Resource of view `id` (SRV/UAV/RTV/DSV; NULL if unknown). */
void *desc_view_resource(uint32_t id) {
    void *r = NULL;
    AcquireSRWLockShared(&lock);
    if (id < id_res_cap) r = id_res[id];
    ReleaseSRWLockShared(&lock);
    return r;
}

/* Resource of the view recorded at a title CPU handle (NULL if unknown). */
void *desc_resource_of_cpu(uint64_t h) {
    uint32_t id, index;
    void *r = NULL;
    if (!h) return NULL;
    AcquireSRWLockShared(&lock);
    if (heap_of(h, &index) && read_rec((const uint8_t *)(uintptr_t)h, &id) && id < id_res_cap) r = id_res[id];
    ReleaseSRWLockShared(&lock);
    return r;
}

/* Raw descriptor tables (title memory, vkexec.c raw_table) reference views
 * that are not in a shader-visible heap slot: view records the title copied
 * there, or T#s of placed textures. Each gets a slot in the top
 * DESC_RAW_SLOTS slots of the shader-visible CBV/SRV/UAV shadow heap starting
 * at `gpu_start`, once per view / resource. Returns UINT32_MAX if unavailable. */
#define DESC_RAW_SLOTS 4096u
static struct { uint64_t key; uint32_t index; } raw_map[DESC_RAW_SLOTS * 2];
static SRWLOCK raw_lk = SRWLOCK_INIT;
static uint32_t raw_slot(uint64_t gpu_start, uint64_t key, ID3D12Resource *res, uint32_t id) {
#define map raw_map
#define lk raw_lk
    static uint32_t used;
    dheap_t *h = NULL;
    AcquireSRWLockShared(&lock);
    for (uint32_t i = 0; i < nheaps && !h; i++)
        if (heaps[i]->shadow_gpu == gpu_start && heaps[i]->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) h = heaps[i];
    uint64_t src = id ? staging_handle(id) : 0;
    ReleaseSRWLockShared(&lock);
    if (!h || !key || h->shadow_n <= DESC_RAW_SLOTS || (id && !src)) return UINT32_MAX;
    uint32_t k = (uint32_t)((key >> 3) * 0x9e3779b97f4a7c15ull >> 40) % (DESC_RAW_SLOTS * 2), out = UINT32_MAX;
    AcquireSRWLockExclusive(&lk);
    for (uint32_t n = 0; n < DESC_RAW_SLOTS * 2; n++, k = (k + 1) % (DESC_RAW_SLOTS * 2)) {
        if (map[k].key == key) { out = map[k].index; break; }
        if (map[k].key) continue;
        if (used >= DESC_RAW_SLOTS) break;
        uint32_t index = h->shadow_n - DESC_RAW_SLOTS + used++;
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {(SIZE_T)(h->shadow_cpu + (uint64_t)index * inc[h->desc.Type])};
        if (id) ID3D12Device_CopyDescriptorsSimple(dev, 1, dst, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)src},
                                                   D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        else ID3D12Device_CreateShaderResourceView(dev, res, NULL, dst);
        /* Raw-table slots are never reassigned: the texture stays reachable. */
        if (tex_residency_on()) {
            AcquireSRWLockShared(&lock);
            void *r = id ? (id < id_res_cap ? id_res[id] : NULL) : res;
            ReleaseSRWLockShared(&lock);
            if (r) tex_slot_ref(r);
        }
        AcquireSRWLockExclusive(&lock);
        h->slot_view[index] = UINT32_MAX; /* not a title view */
        ReleaseSRWLockExclusive(&lock);
        map[k].key = key;
        map[k].index = out = index;
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 4 || used == DESC_RAW_SLOTS)
            vs_log("d3d12_xs: raw-table %s %#llx -> shader-visible slot %u (%u of %u reserved)", id ? "view" : "texture",
                   (unsigned long long)(id ? id : key), index, used, DESC_RAW_SLOTS);
        break;
    }
    ReleaseSRWLockExclusive(&lk);
    return out;
#undef map
#undef lk
}

/* Calls fn for every SRV/UAV resource a shader can reach right now: views in
 * shader-visible CBV/SRV/UAV slots and raw-table slots (residency, texture
 * working-set telemetry). fn runs under the descriptor lock: it must not call
 * back into descriptors.c. */
void desc_for_each_bindable(void (*fn)(void *res, void *ctx), void *ctx) {
    AcquireSRWLockShared(&raw_lk);
    for (uint32_t k = 0; k < DESC_RAW_SLOTS * 2; k++) {
        uint64_t key = raw_map[k].key;
        if (!key) continue;
        if (key >> 63) {
            uint32_t id = (uint32_t)key;
            AcquireSRWLockShared(&lock);
            void *r = id < id_res_cap ? id_res[id] : NULL;
            ReleaseSRWLockShared(&lock);
            if (r) fn(r, ctx);
        } else fn((void *)(uintptr_t)key, ctx);
    }
    ReleaseSRWLockShared(&raw_lk);
    AcquireSRWLockShared(&lock);
    for (uint32_t i = 0; i < nheaps; i++) {
        const dheap_t *h = heaps[i];
        if (!h->slot_view || h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
        for (uint32_t j = 0; j < h->shadow_n; j++) {
            uint32_t id = h->slot_view[j];
            if (!id || id == UINT32_MAX || id >= id_res_cap || !id_res[id]) continue;
            if (id_kind[id] == V_SRV || id_kind[id] == V_UAV) fn(id_res[id], ctx);
        }
    }
    ReleaseSRWLockShared(&lock);
}
uint32_t desc_raw_texture_index(uint64_t gpu_start, ID3D12Resource *res) {
    return res ? raw_slot(gpu_start, (uint64_t)(uintptr_t)res, res, 0) : UINT32_MAX;
}
uint32_t desc_raw_view_index(uint64_t gpu_start, uint32_t id) {
    return id ? raw_slot(gpu_start, 1ull << 63 | id, NULL, id) : UINT32_MAX;
}
/* GPU-minus-CPU handle deltas of the shader-visible heaps (CBV/SRV/UAV first).
 * The title applies this delta to its own CPU descriptor rings when it binds
 * them as root descriptor tables (on Xbox it is 0: GPU handle == CPU address). */
int desc_shader_visible_deltas(uint64_t *out, int max) {
    int n = 0;
    AcquireSRWLockShared(&lock);
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < nheaps && n < max; i++) {
            dheap_t *h = heaps[i];
            int cbv = h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            if (h->shadow_gpu && h->mem && cbv == !pass) out[n++] = h->shadow_gpu - (uint64_t)h->mem;
        }
    ReleaseSRWLockShared(&lock);
    return n;
}

/* View id of a VIspot view record (32-byte slot) the title copied anywhere. */
int desc_rec_id(const void *p, uint32_t *id) {
    AcquireSRWLockShared(&lock);
    int ok = read_rec(p, id);
    ReleaseSRWLockShared(&lock);
    return ok;
}

/* DXGI format of the RTV/DSV view recorded at a title CPU handle (0 if unknown). */
uint32_t desc_format_of_cpu(uint64_t h) {
    uint32_t id, index, f = 0;
    if (!h) return 0;
    AcquireSRWLockShared(&lock);
    if (heap_of(h, &index) && read_rec((const uint8_t *)(uintptr_t)h, &id) && id < id_res_cap) f = id_fmt[id];
    ReleaseSRWLockShared(&lock);
    return f;
}

/* Logs how many SRV/UAV/RTV views exist for a resource. */
void desc_log_views_of(void *res) {
    unsigned n[6] = {0};
    AcquireSRWLockShared(&lock);
    for (uint32_t i = 0; i < id_res_cap; i++)
        if (id_res[i] == res) n[id_kind[i]]++;
    ReleaseSRWLockShared(&lock);
    vs_log("d3d12_xs: present source %p has views: SRV %u UAV %u RTV %u", res, n[V_SRV], n[V_UAV], n[V_RTV]);
}

/* Diagnostics (VISPOT_CS_PROBE stall dump): audits title heap memory `h->mem`
 * against `h->slot_view` (counts raw/non-VSDV non-zero slots, unsynced VSDV
 * slots, and zeroed slots whose shadow still holds a view). */
void desc_probe_audit_heap(uint64_t gpu_start) {
    AcquireSRWLockShared(&lock);
    dheap_t *h = NULL;
    for (uint32_t i = 0; i < nheaps && !h; i++)
        if (heaps[i]->shadow_gpu == gpu_start) h = heaps[i];
    if (!h || !h->mem || !h->slot_view) { ReleaseSRWLockShared(&lock); return; }
    uint32_t vsdv = 0, raw_nz = 0, unsynced = 0, cleared_still_shadow = 0, logged_raw = 0;
    uint32_t n = h->shadow_n;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t *p = (const uint32_t *)(h->mem + (uint64_t)i * SLOT);
        uint32_t id = 0;
        if (read_rec((const uint8_t *)p, &id)) {
            vsdv++;
            if (h->slot_view[i] != id) unsynced++;
        } else {
            int nz = (p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6] | p[7]) != 0;
            if (nz) {
                raw_nz++;
                if (logged_raw < 12) {
                    vs_log("d3d12_xs: cs stall heap mem non-VSDV slot %u (shadow view %u): %08x %08x %08x %08x | %08x %08x %08x %08x",
                           i, h->slot_view[i], p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
                    logged_raw++;
                }
            }
            if (h->slot_view[i] && h->slot_view[i] != UINT32_MAX) cleared_still_shadow++;
        }
    }
    vs_log("d3d12_xs: cs stall heap mem audit gpu %#llx (shadow_n %u, desc.NumDescriptors %u): VSDV %u (unsynced %u), "
           "non-VSDV non-zero %u, non-VSDV with stale shadow view %u",
           (unsigned long long)gpu_start, n, h->desc.NumDescriptors, vsdv, unsynced, raw_nz, cleared_still_shadow);
    ReleaseSRWLockShared(&lock);
}

/* Creates the backend view in staging and writes the record into `dst`. */
static uint32_t create_view(view_kind k, const void *a, const void *b, const void *c, uint64_t dst, uint64_t extra) {
    int t = kind_type[k];
    uint32_t id = 0, index = 0;
    AcquireSRWLockExclusive(&lock);
    uint64_t sh = staging_alloc(t, &id);
    dheap_t *h = heap_of(dst, &index);
    ReleaseSRWLockExclusive(&lock);
    if (!sh) { vs_log("d3d12_xs: descriptor staging exhausted"); return 0; }
    D3D12_CPU_DESCRIPTOR_HANDLE s = {(SIZE_T)sh};
    switch (k) {
    case V_CBV: ID3D12Device_CreateConstantBufferView(dev, a, s); break;
    case V_SRV: ID3D12Device_CreateShaderResourceView(dev, (ID3D12Resource *)a, b, s); break;
    case V_UAV: ID3D12Device_CreateUnorderedAccessView(dev, (ID3D12Resource *)a, (ID3D12Resource *)b, c, s); break;
    case V_RTV: ID3D12Device_CreateRenderTargetView(dev, (ID3D12Resource *)a, b, s); break;
    case V_DSV: ID3D12Device_CreateDepthStencilView(dev, (ID3D12Resource *)a, b, s); break;
    case V_SAMPLER: ID3D12Device_CreateSampler(dev, a, s); break;
    }
    if (k <= V_UAV) vkx_view_created(id, (int)k, a, b, c, extra);
    if (k == V_SAMPLER) vkx_view_created(id, 3, a, NULL, NULL, 0); /* compute sampler heap (abi.rs ABI 4) */
    if (k == V_SRV || k == V_UAV || k == V_RTV || k == V_DSV) {
        /* RTV/DSV: the view format (or the resource's), for draw-time pipelines. */
        uint32_t fmt = 0;
        if ((k == V_RTV || k == V_DSV) && a) {
            fmt = b ? (uint32_t)((const D3D12_RENDER_TARGET_VIEW_DESC *)b)->Format : 0;
            if (!fmt) {
                D3D12_RESOURCE_DESC rd;
                ((ID3D12Resource *)a)->lpVtbl->GetDesc((ID3D12Resource *)a, &rd);
                fmt = (uint32_t)rd.Format;
            }
        }
        note_view_resource(id, k, (void *)a, fmt);
    }
    if (!h) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 8)
            vs_log("d3d12_xs: view created at unknown handle %#llx (not a VIspot heap)", (unsigned long long)dst);
        return id;
    }
    rec_t r = {REC_MAGIC, id, (uint32_t)t, ~id, {0}};
    memcpy((void *)(uintptr_t)dst, &r, sizeof r);
    if (h->shadow_gpu) {
        AcquireSRWLockExclusive(&lock);
        shadow_update(h, index, id);
        ReleaseSRWLockExclusive(&lock);
    }
    return id;
}

void desc_create_cbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC *d, uint64_t h, uint64_t title_va) {
    uint32_t id = create_view(V_CBV, d, NULL, NULL, h, 0);
    if (id) vkx_view_set_title_va(id, title_va);
}
/* View descs start with their DXGI_FORMAT; Xbox-only formats map to desktop ones. */
#define XFMT(T, d, tmp) do { if ((d) && (unsigned)(d)->Format >= 118 && (unsigned)(d)->Format <= 120) { \
    tmp = *(d); tmp.Format = mem_format_to_desktop(tmp.Format); (d) = &tmp; } } while (0)
/* `extra`: bytes past FirstElement * stride where a buffer view really
 * starts (a VA that is not a whole number of elements into its backend
 * buffer); only the RDNA2 V# can express it (vkexec.c). */
void desc_create_srv(void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, uint64_t h, uint64_t extra) {
    D3D12_SHADER_RESOURCE_VIEW_DESC t; XFMT(SRV, d, t); create_view(V_SRV, res, d, NULL, h, extra);
}
void desc_create_uav(void *res, void *ctr, const D3D12_UNORDERED_ACCESS_VIEW_DESC *d, uint64_t h, uint64_t extra) {
    create_view(V_UAV, res, ctr, d, h, extra);
}
void desc_create_rtv(void *res, const D3D12_RENDER_TARGET_VIEW_DESC *d, uint64_t h) {
    D3D12_RENDER_TARGET_VIEW_DESC t; XFMT(RTV, d, t); create_view(V_RTV, res, d, NULL, h, 0);
}
void desc_create_dsv(void *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *d, uint64_t h) {
    D3D12_DEPTH_STENCIL_VIEW_DESC t; XFMT(DSV, d, t); create_view(V_DSV, res, d, NULL, h, 0);
}
void desc_create_sampler(const D3D12_SAMPLER_DESC *d, uint64_t h) { create_view(V_SAMPLER, d, NULL, NULL, h, 0); }

/* CPU handle in a title heap -> backend staging handle (0 if no view there). */
uint64_t desc_resolve_cpu(uint64_t h) {
    uint32_t id;
    if (!h) return 0;
    AcquireSRWLockShared(&lock);
    uint32_t index;
    dheap_t *hp = heap_of(h, &index);
    uint64_t out = (hp && read_rec((const uint8_t *)(uintptr_t)h, &id)) ? staging_handle(id) : 0;
    ReleaseSRWLockShared(&lock);
    if (!hp) return h; /* not ours: pass through (backend handle) */
    return out;
}

/* Device CopyDescriptorsSimple / CopyDescriptors on title handles: the
 * records are plain bytes, so copying them is the copy; shadows follow. */
static void copy_range(uint64_t dst, uint64_t src, uint32_t n) {
    memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, (size_t)n * SLOT);
    AcquireSRWLockExclusive(&lock);
    uint32_t index;
    dheap_t *h = heap_of(dst, &index);
    if (h && h->shadow_gpu)
        for (uint32_t i = 0; i < n; i++) {
            uint32_t id;
            if (read_rec((const uint8_t *)(uintptr_t)(dst + (uint64_t)i * SLOT), &id)) shadow_update(h, index + i, id);
        }
    ReleaseSRWLockExclusive(&lock);
}

void desc_copy_simple(UINT n, uint64_t dst, uint64_t src) { copy_range(dst, src, n); }

void desc_copy(UINT ndst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst, const UINT *dsz, UINT nsrc,
               const D3D12_CPU_DESCRIPTOR_HANDLE *src, const UINT *ssz) {
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < ndst && si < nsrc) {
        UINT dn = dsz ? dsz[di] : 1, sn = ssz ? ssz[si] : 1;
        UINT n = dn - doff < sn - soff ? dn - doff : sn - soff;
        copy_range(dst[di].ptr + (uint64_t)doff * SLOT, src[si].ptr + (uint64_t)soff * SLOT, n);
        doff += n; soff += n;
        if (doff == dn) { di++; doff = 0; }
        if (soff == sn) { si++; soff = 0; }
    }
}

static double ds_ms(uint64_t ticks) {
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return f.QuadPart ? (double)ticks * 1000.0 / (double)f.QuadPart : 0.0;
}

/* Called with `lock` held after a sync: one line per DS_LOG_PRESENTS presents. */
static void ds_report(void) {
    LONG64 now = d3d12_present_count;
    if (!ds.present0) { ds.present0 = now ? now : 1; memset(&ds, 0, offsetof(typeof(ds), present0)); return; }
    LONG64 frames = now - ds.present0;
    if (frames < DS_LOG_PRESENTS) return;
    double f = (double)frames;
    vs_log("d3d12_xs: descriptor sync (per frame over %lld presents): %.1f submissions, rescan %.3f ms "
           "(GetWriteWatch %.3f ms, worst submission %.3f ms), %.1f dirty pages, %.0f records scanned, "
           "%.1f slots changed by rescan, %.1f by device copies/creates",
           (long long)frames, (double)ds.calls / f, ds_ms(ds.ticks) / f, ds_ms(ds.gww_ticks) / f,
           ds_ms(ds.max_ticks), (double)ds.pages / f, (double)ds.scanned / f, (double)ds.sync_changed / f,
           (double)ds.other_changed / f);
    memset(&ds, 0, offsetof(typeof(ds), present0));
    ds.present0 = now;
}

/* Rescans write-watch-dirty pages of shader-visible heaps (before submit). */
void desc_sync(void) {
    static void *addrs[4096];
    LARGE_INTEGER t0, t1, g0, g1;
    AcquireSRWLockExclusive(&lock);
    QueryPerformanceCounter(&t0);
    ds.in_sync = 1;
    for (uint32_t i = 0; i < nheaps; i++) {
        dheap_t *h = heaps[i];
        if (!h->shadow_gpu) continue;
        for (;;) {
            ULONG_PTR count = sizeof addrs / sizeof addrs[0];
            ULONG gran = 0;
            QueryPerformanceCounter(&g0);
            UINT r = GetWriteWatch(WRITE_WATCH_FLAG_RESET, h->mem, (SIZE_T)h->bytes, addrs, &count, &gran);
            QueryPerformanceCounter(&g1);
            ds.gww_ticks += (uint64_t)(g1.QuadPart - g0.QuadPart);
            if (r || !count) break;
            ds.pages += count;
            for (ULONG_PTR k = 0; k < count; k++) {
                uint64_t off = (uint64_t)((uint8_t *)addrs[k] - h->mem);
                for (uint64_t o = off; o < off + gran && o < h->bytes; o += SLOT) {
                    uint32_t id;
                    ds.scanned++;
                    if (read_rec(h->mem + o, &id)) shadow_update(h, (uint32_t)(o / SLOT), id);
                }
            }
            if (count < sizeof addrs / sizeof addrs[0]) break;
        }
    }
    ds.in_sync = 0;
    QueryPerformanceCounter(&t1);
    uint64_t dt = (uint64_t)(t1.QuadPart - t0.QuadPart);
    ds.calls++;
    ds.ticks += dt;
    if (dt > ds.max_ticks) ds.max_ticks = dt;
    ds_report();
    ReleaseSRWLockExclusive(&lock);
}
