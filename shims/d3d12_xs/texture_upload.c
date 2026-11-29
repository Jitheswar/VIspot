/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include "vispot_shim.h"
#include <d3d12.h>
#include <nmmintrin.h>
#include <stdlib.h>
#include "d3d12_xs_internal.h"
#include "vs_texture_write.h"
#include "residency.h"

typedef struct watch_region {
    struct watch_region *next;
    uintptr_t base, end, first, last;
    ULONG_PTR count, capacity;
    void **pages;
    UINT page_size;
    UINT refs;
    BOOL valid;
} watch_region;

typedef struct {
    uint64_t offset, size, digest, content_digest;
    D3D12_RESOURCE_STATES state;
    BOOL split, dirty, force, shared_span;
} texture_subresource;

typedef struct placed_texture {
    struct placed_texture *next;
    ID3D12Device *device;
    ID3D12Resource *image;
    VispotXGComputer *computer;
    watch_region *watch;
    uintptr_t va;
    uint64_t size;
    uint64_t gpu_bytes; /* backend image allocation size */
    UINT count, stage_refs;
    BOOL scan_unwatched, initial, inactive, uploaded, decays;
    BOOL gpu_target; /* RT or UAV at placement: the GPU renders it */
    BOOL video_plane; /* CPU-written single-subresource R8 (Bink video planes) */
    /* Residency (reserved backend image; see residency.h). */
    BOOL reserved, resident, pinned, needed;
    UINT tiles, pool, first_tile;
    uint32_t serial;
    LONG slot_refs;        /* shader-visible / raw-table slots holding a view of it */
    uint64_t last_reach;   /* submission epoch it was last reachable */
    uint64_t unbind_value; /* bind_fence value its unbind completes at (0: none); holds a reference */
    texture_subresource sub[];
} placed_texture;

typedef struct staging {
    struct staging *next;
    placed_texture *texture;
    ID3D12Resource *buffer;
    uint64_t bytes;
    UINT count;
    struct upload_subresource {
        UINT index, rows;
        uint64_t row_bytes, digest, content_digest;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    } sub[];
} staging;

typedef struct upload_batch {
    struct upload_batch *next;
    ID3D12CommandQueue *queue;
    ID3D12Device *device;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    BOOL signaled;
    staging *stages;
} upload_batch;

typedef struct {
    UINT count, capacity;
    struct texture_transition {
        D3D12_RESOURCE_TRANSITION_BARRIER barrier;
        D3D12_RESOURCE_BARRIER_FLAGS flags;
    } entries[];
} texture_journal;

static SRWLOCK upload_lock = SRWLOCK_INIT;
static placed_texture *textures;
static watch_region *watches;
static upload_batch *pending;
static vs_texture_io *storage_writes;
static BYTE *snapshot;
static SIZE_T snapshot_size;
static volatile LONG64 staging_live, staging_peak;
static uint64_t images, uploads, subresources, bytes, submissions, read_bytes, upload_ticks, max_ticks;
static uint64_t detile_ticks, detile_reported; /* time inside xg_xs detile (all, last report) */
static const GUID tracking_id = {0x84996913, 0x12ab, 0x4eb9, {0x83, 0x30, 0x60, 0x1d, 0xf4, 0xa9, 0x83, 0x96}};

typedef HRESULT (WINAPI *create_computer_fn)(const D3D12_RESOURCE_DESC *, VispotXGComputer **);
static INIT_ONCE xg_once = INIT_ONCE_STATIC_INIT;
static create_computer_fn create_computer;
static __typeof__(&VispotXGSubresourceSpan) subresource_span;
static __typeof__(&VispotXGSubresourceTouches) subresource_touches;
static __typeof__(&VispotXGSameLayout) same_layout;
static __typeof__(&VispotXGDetileSubresource) detile;

static BOOL CALLBACK load_xg(INIT_ONCE *once, void *param, void **context) {
    HMODULE module = LoadLibraryA("xg_xs.dll");
    if (!module) return FALSE;
    create_computer = (create_computer_fn)(void *)GetProcAddress(module, "XGCreateTextureComputer");
    subresource_span = (void *)GetProcAddress(module, "VispotXGSubresourceSpan");
    subresource_touches = (void *)GetProcAddress(module, "VispotXGSubresourceTouches");
    same_layout = (void *)GetProcAddress(module, "VispotXGSameLayout");
    detile = (void *)GetProcAddress(module, "VispotXGDetileSubresource");
    return TRUE;
}

HRESULT xg_texture_computer(const D3D12_RESOURCE_DESC *desc, VispotXGComputer **out) {
    if (!InitOnceExecuteOnce(&xg_once, load_xg, NULL, NULL) || !create_computer) return E_NOTIMPL;
    return create_computer(desc, out);
}

static void release_computer(VispotXGComputer *c) {
    ((ULONG (WINAPI *)(void *))(*(void ***)c)[1])(c);
}

static void *resize(void *ptr, SIZE_T size) {
    return ptr ? HeapReAlloc(GetProcessHeap(), 0, ptr, size) : HeapAlloc(GetProcessHeap(), 0, size);
}

static void free_heap(void *ptr) {
    if (ptr) HeapFree(GetProcessHeap(), 0, ptr);
}

void tex_lock(void) { AcquireSRWLockExclusive(&upload_lock); }
void tex_unlock(void) { ReleaseSRWLockExclusive(&upload_lock); }

/* ---- Residency of CPU-sourced textures ----------------------------------
 * Eligible placed textures (CPU-sourced, large enough; memory.c decides) get a
 * reserved backend image whose 64 KiB tiles come from pooled heaps. Title
 * memory holds the texture's truth; the image is a cache of it. A reserved
 * texture is bound (and uploaded in full from title memory) before the first
 * submission at which a shader can reach it: a view of it in a shader-visible
 * or raw-table slot, a copy, or a GPU-write barrier. Under VRAM pressure,
 * textures no slot references are unbound, least recently reachable first.
 * GPU-written ones are pinned. Nothing a shader can reach is ever unbacked.
 * VISPOT_TEX_RESIDENCY=0 restores committed images for every texture. */
static int env_int(const char *name, int fallback) {
    char v[24];
    DWORD n = GetEnvironmentVariableA(name, v, sizeof v);
    return n && n < sizeof v ? atoi(v) : fallback;
}
static placed_texture *tracked(ID3D12Resource *res);
int tex_residency_on(void) {
    static int on = -1;
    if (on < 0) on = env_int("VISPOT_TEX_RESIDENCY", 1) != 0;
    return on;
}
/* Smallest backend allocation that gets a reserved image (tiles round up). */
uint64_t tex_reserved_min(void) {
    static int64_t v = -1;
    if (v < 0) v = (int64_t)env_int("VISPOT_TEX_RESERVED_MIN_KIB", 256) * 1024;
    return (uint64_t)v;
}

static SRWLOCK rz_lock = SRWLOCK_INIT; /* pmap, by_serial, slot_refs */
static placed_texture **pmap;          /* open addressing by image pointer */
static size_t pmap_cap, pmap_n;
static placed_texture **by_serial;     /* serial -> texture (NULL once released) */
static uint32_t serial_cap, next_serial = 1;
static size_t pmap_slot(const void *image) {
    return (size_t)(((uintptr_t)image >> 4) * UINT64_C(0x9E3779B97F4A7C15) >> 20) & (pmap_cap - 1);
}
static placed_texture *pmap_get(const void *image) {
    if (!pmap_cap) return NULL;
    for (size_t i = pmap_slot(image);; i = (i + 1) & (pmap_cap - 1)) {
        if (!pmap[i]) return NULL;
        if (pmap[i]->image == image) return pmap[i];
    }
}
static BOOL pmap_put(placed_texture *t) {
    if ((pmap_n + 1) * 2 > pmap_cap) {
        size_t cap = pmap_cap ? pmap_cap * 2 : 4096;
        placed_texture **old = pmap, **next = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof *next);
        if (!next) return FALSE;
        size_t old_cap = pmap_cap;
        pmap = next;
        pmap_cap = cap;
        for (size_t i = 0; i < old_cap; i++)
            if (old[i]) {
                size_t j = pmap_slot(old[i]->image);
                while (pmap[j]) j = (j + 1) & (cap - 1);
                pmap[j] = old[i];
            }
        if (old) HeapFree(GetProcessHeap(), 0, old);
    }
    size_t i = pmap_slot(t->image);
    while (pmap[i]) i = (i + 1) & (pmap_cap - 1);
    pmap[i] = t;
    pmap_n++;
    return TRUE;
}
static void pmap_del(const placed_texture *t) {
    if (!pmap_cap) return;
    size_t i = pmap_slot(t->image);
    while (pmap[i] && pmap[i] != t) i = (i + 1) & (pmap_cap - 1);
    if (!pmap[i]) return;
    pmap[i] = NULL;
    pmap_n--;
    /* Backward-shift deletion keeps probe chains intact. */
    for (size_t j = (i + 1) & (pmap_cap - 1); pmap[j]; j = (j + 1) & (pmap_cap - 1)) {
        size_t home = pmap_slot(pmap[j]->image);
        if ((j > i && (home <= i || home > j)) || (j < i && home <= i && home > j)) {
            pmap[i] = pmap[j];
            pmap[j] = NULL;
            i = j;
        }
    }
}

/* descriptors.c: a slot now holds a view of `res` (returns a serial to hand
 * back to tex_slot_unref, 0 if `res` is not a reserved texture). */
uint32_t tex_slot_ref(void *res) {
    uint32_t serial = 0;
    AcquireSRWLockExclusive(&rz_lock);
    placed_texture *t = pmap_get(res);
    if (t) {
        t->slot_refs++;
        serial = t->serial;
    }
    ReleaseSRWLockExclusive(&rz_lock);
    return serial;
}
void tex_slot_unref(uint32_t serial) {
    AcquireSRWLockExclusive(&rz_lock);
    placed_texture *t = serial < serial_cap ? by_serial[serial] : NULL;
    if (t && t->slot_refs > 0) t->slot_refs--;
    ReleaseSRWLockExclusive(&rz_lock);
}
/* d3d12_xs.c copies: the texture must be backed when the list runs; a copy
 * destination is GPU-written from then on. */
void tex_note_copy(void *res, BOOL written) {
    if (!res) return;
    AcquireSRWLockExclusive(&rz_lock);
    placed_texture *t = pmap_get(res);
    if (t) {
        t->needed = TRUE;
        if (written) t->pinned = TRUE;
    }
    ReleaseSRWLockExclusive(&rz_lock);
}

/* Tile pools: one backend heap per pool. Caller holds upload_lock. */
#define RZ_POOL_TILES 1024u /* 64 MiB */
#define RZ_MAX_POOLS 4096u
static rz_pool rz_pools[RZ_MAX_POOLS];
static UINT rz_npools;
static uint64_t rz_pool_empty[RZ_MAX_POOLS]; /* bind_fence value after which an empty pool's heap is unused */
static uint64_t rz_resident_tiles, rz_binds, rz_evictions, rz_bind_failures;
static ID3D12CommandQueue *upload_queue;
static ID3D12Fence *bind_fence; /* signaled after every upload-queue operation */
static uint64_t bind_value;
static uint64_t rz_epoch;       /* title submissions through tex_execute */
/* Title queues: a fence signaled after each submission, and the epochs of
 * submissions still in flight. No GPU queue ever waits on these (no
 * cross-queue cycles): the CPU checks them before unbinding. */
#define RZ_MAX_QUEUES 32
#define RZ_RING 256
static struct {
    ID3D12CommandQueue *queue;
    ID3D12Fence *fence;
    uint64_t value;
    uint64_t ring_value[RZ_RING], ring_epoch[RZ_RING];
    UINT head, count;
} title_queues[RZ_MAX_QUEUES];
static UINT ntitle_queues;
static uint64_t rz_untracked; /* last epoch with a submission we could not track */

static void rz_pop(UINT i) {
    uint64_t done = ID3D12Fence_GetCompletedValue(title_queues[i].fence);
    while (title_queues[i].count && title_queues[i].ring_value[title_queues[i].head] <= done) {
        title_queues[i].head = (title_queues[i].head + 1) % RZ_RING;
        title_queues[i].count--;
    }
}
/* Every title submission at or before the returned epoch has completed. */
static uint64_t rz_safe_epoch(void) {
    uint64_t safe = rz_epoch;
    if (rz_untracked) return 0; /* a submission we could not track: never unbind */
    for (UINT i = 0; i < ntitle_queues; i++) {
        rz_pop(i);
        if (title_queues[i].count) {
            uint64_t oldest = title_queues[i].ring_epoch[title_queues[i].head];
            if (oldest - 1 < safe) safe = oldest - 1;
        }
    }
    return safe;
}

static HRESULT rz_queues(ID3D12Device *dev) {
    HRESULT hr = S_OK;
    D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (!upload_queue)
        hr = ID3D12Device_CreateCommandQueue(dev, &desc, &IID_ID3D12CommandQueue, (void **)&upload_queue);
    if (SUCCEEDED(hr) && !bind_fence)
        hr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&bind_fence);
    return hr;
}

static BOOL rz_alloc_tiles(ID3D12Device *dev, UINT tiles, UINT *pool, UINT *first) {
    for (UINT i = 0; i < rz_npools; i++) {
        if (!rz_pools[i].heap || rz_pools[i].tiles - rz_pools[i].used < tiles) continue;
        uint32_t f = rz_pool_alloc(&rz_pools[i], tiles);
        if (f != UINT32_MAX) { *pool = i; *first = f; rz_pool_empty[i] = 0; return TRUE; }
    }
    UINT slot = 0;
    while (slot < rz_npools && rz_pools[slot].heap) slot++;
    if (slot == RZ_MAX_POOLS) return FALSE;
    UINT size = tiles > RZ_POOL_TILES ? tiles : RZ_POOL_TILES;
    D3D12_HEAP_DESC hd = {.SizeInBytes = (UINT64)size * RZ_TILE, .Properties = {.Type = D3D12_HEAP_TYPE_DEFAULT},
        .Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
        .Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES};
    ID3D12Heap *heap = NULL;
    HRESULT hr = ID3D12Device_CreateHeap(dev, &hd, &IID_ID3D12Heap, (void **)&heap);
    if (FAILED(hr) || !rz_pool_init(&rz_pools[slot], size, heap)) {
        static volatile LONG failures;
        VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: residency: tile pool heap of %u tiles failed %#lx", size,
                             (unsigned long)hr);
        if (heap) ID3D12Heap_Release(heap);
        return FALSE;
    }
    if (slot == rz_npools) rz_npools++;
    rz_pool_empty[slot] = 0;
    *pool = slot;
    *first = rz_pool_alloc(&rz_pools[slot], tiles);
    return TRUE;
}

static void rz_free_tiles(placed_texture *t) {
    rz_pool *p = &rz_pools[t->pool];
    rz_pool_release(p, t->first_tile, t->tiles);
    rz_resident_tiles -= t->tiles;
    if (!p->used) rz_pool_empty[t->pool] = bind_value; /* every bind naming it is signaled by then */
}

/* Images whose unbind completed; their unbind reference is dropped after
 * upload_lock is released (as for staging). */
static ID3D12Resource **rz_later;
static UINT rz_nlater, rz_later_cap;
static void rz_defer_release(ID3D12Resource *image) {
    if (rz_nlater == rz_later_cap) {
        UINT cap = rz_later_cap ? rz_later_cap * 2 : 256;
        ID3D12Resource **next = resize(rz_later, cap * sizeof *next);
        if (!next) return; /* leaks one reference rather than racing the unbind */
        rz_later = next;
        rz_later_cap = cap;
    }
    rz_later[rz_nlater++] = image;
}
/* Caller does NOT hold upload_lock. */
static void rz_release_later(void) {
    tex_lock();
    UINT n = rz_nlater;
    ID3D12Resource *local[64], **v = n <= 64 ? local : HeapAlloc(GetProcessHeap(), 0, n * sizeof *v);
    if (v) {
        memcpy(v, rz_later, n * sizeof *v);
        rz_nlater = 0;
    }
    tex_unlock();
    if (!v) return;
    for (UINT i = 0; i < n; i++) mem_release_staged_texture(v[i]);
    if (v != local) HeapFree(GetProcessHeap(), 0, v);
}

/* Completed unbinds drop their image reference. Caller holds upload_lock. */
static void rz_collect(void) {
    if (!bind_fence) return;
    uint64_t done = ID3D12Fence_GetCompletedValue(bind_fence);
    for (placed_texture *t = textures; t; t = t->next)
        if (t->unbind_value && t->unbind_value <= done) {
            t->unbind_value = 0;
            rz_defer_release(t->image);
        }
    /* Empty pools give their heap back once nothing queued names it, keeping
     * up to two pools of free tiles to avoid heap churn. */
    uint64_t slack = 0;
    for (UINT i = 0; i < rz_npools; i++)
        if (rz_pools[i].heap) slack += rz_pools[i].tiles - rz_pools[i].used;
    for (UINT i = 0; i < rz_npools && slack > 2 * RZ_POOL_TILES; i++)
        if (rz_pools[i].heap && !rz_pools[i].used && rz_pool_empty[i] <= done) {
            slack -= rz_pools[i].tiles;
            ID3D12Heap_Release((ID3D12Heap *)rz_pools[i].heap);
            rz_pool_free(&rz_pools[i]);
        }
}

/* Backs t with tiles on the upload queue and schedules a full upload from
 * title memory. Caller holds upload_lock. */
static BOOL rz_bind(placed_texture *t) {
    if (FAILED(rz_queues(t->device))) return FALSE;
    /* A pending unbind of t is earlier on the same queue: the bind follows it. */
    UINT pool, first;
    if (!rz_alloc_tiles(t->device, t->tiles, &pool, &first)) {
        ++rz_bind_failures;
        return FALSE;
    }
    D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NONE;
    UINT count = t->tiles;
    ID3D12CommandQueue_UpdateTileMappings(upload_queue, t->image, 1, NULL, NULL, (ID3D12Heap *)rz_pools[pool].heap,
                                          1, &flag, &first, &count, D3D12_TILE_MAPPING_FLAG_NONE);
    t->pool = pool;
    t->first_tile = first;
    t->resident = TRUE;
    rz_resident_tiles += t->tiles;
    ++rz_binds;
    for (UINT i = 0; i < t->count; ++i) {
        t->sub[i].dirty = t->sub[i].force = TRUE;
        t->sub[i].digest = t->sub[i].content_digest = 0;
    }
    t->initial = TRUE;
    return TRUE;
}

/* Unbinds t on the upload queue. The caller checked that every title
 * submission that could reach t has completed, and earlier uploads into t
 * precede this on the queue. Its tiles are free at once: any later bind that
 * reuses them is later on the same queue. Caller holds upload_lock. */
static void rz_unbind(placed_texture *t) {
    D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
    UINT count = t->tiles;
    ID3D12CommandQueue_UpdateTileMappings(upload_queue, t->image, 1, NULL, NULL, NULL, 1, &flag, NULL, &count,
                                          D3D12_TILE_MAPPING_FLAG_NONE);
    if (!t->unbind_value) { /* keep the image alive until the queue has run the unbind */
        ID3D12Resource_AddRef(t->image);
        ++t->stage_refs;
    }
    t->unbind_value = bind_value + 1; /* the caller signals it */
    t->resident = FALSE;
    rz_free_tiles(t);
    ++rz_evictions;
}

/* Tests and diagnostics: residency state of a texture (-1 not reserved,
 * 0 unbacked, 1 backed) and counters {binds, evictions, resident tiles}. */
__declspec(dllexport) int WINAPI VispotTextureResidency(void *res, uint64_t *counters) {
    tex_lock();
    placed_texture *t = tracked(res);
    int state = t && t->reserved ? !!t->resident : -1;
    if (counters) {
        counters[0] = rz_binds;
        counters[1] = rz_evictions;
        counters[2] = rz_resident_tiles;
    }
    tex_unlock();
    return state;
}

/* Local VRAM usage and budget (memory.c). */
int mem_vram(uint64_t *usage, uint64_t *budget);

/* Unbind reserved textures no slot references: every one unreachable for
 * VISPOT_TEX_EVICT_AFTER submissions (default 120; 0 = only under pressure),
 * and under VRAM pressure (usage + VISPOT_TEX_VRAM_HEADROOM_MIB over the
 * budget) also those unreachable for 8, least recently reachable first.
 * The driver spills to system memory before DXGI reports the budget full, so
 * idle eviction is the default path. Caller holds upload_lock. */
static void rz_evict_for_budget(void) {
    static uint64_t checked;
    if (rz_epoch - checked < 16 || !rz_resident_tiles) return;
    checked = rz_epoch;
    static int after = -1;
    if (after < 0) after = env_int("VISPOT_TEX_EVICT_AFTER", 120);
    uint64_t usage = 0, budget = 0, over = 0;
    uint64_t headroom = (uint64_t)env_int("VISPOT_TEX_VRAM_HEADROOM_MIB", 512) << 20;
    if (mem_vram(&usage, &budget) && budget && usage + headroom > budget)
        over = (usage + headroom - budget + RZ_TILE - 1) / RZ_TILE;
    if (!over && !after) return;
    uint32_t n = 0;
    for (placed_texture *t = textures; t; t = t->next) n += t->reserved && t->resident;
    rz_entry *e = HeapAlloc(GetProcessHeap(), 0, (n + 1) * sizeof *e);
    placed_texture **who = HeapAlloc(GetProcessHeap(), 0, (n + 1) * sizeof *who);
    if (e && who) {
        /* A candidate's last reachable submission must have completed. */
        uint64_t safe = rz_safe_epoch();
        uint32_t k = 0;
        for (placed_texture *t = textures; t && k < n; t = t->next)
            if (t->reserved && t->resident) {
                who[k] = t;
                e[k++] = (rz_entry){.last_used = t->last_reach, .tiles = t->tiles, .resident = 1,
                                    .reachable = t->slot_refs > 0 || t->needed,
                                    .pinned = t->pinned || t->last_reach > safe};
            }
        BOOL any = FALSE;
        for (int pass = 0; pass < 2; pass++) {
            uint64_t target;
            if (pass == 0) { /* idle */
                if (!after) continue;
                target = 0;
            } else { /* pressure */
                if (!over) continue;
                uint64_t resident = 0;
                for (uint32_t i = 0; i < k; i++) resident += who[i]->resident ? who[i]->tiles : 0;
                target = resident > over ? resident - over : 0;
            }
            uint64_t resident = 0;
            for (uint32_t i = 0; i < k; i++) {
                e[i].resident = who[i]->resident;
                resident += e[i].resident ? e[i].tiles : 0;
            }
            rz_choose_evictions(e, k, resident, target, rz_epoch, pass == 0 ? (uint64_t)after : 8);
            for (uint32_t i = 0; i < k; i++)
                if (e[i].evict) rz_unbind(who[i]), any = TRUE;
        }
        if (any) ID3D12CommandQueue_Signal(upload_queue, bind_fence, ++bind_value);
    }
    if (e) HeapFree(GetProcessHeap(), 0, e);
    if (who) HeapFree(GetProcessHeap(), 0, who);
}

static placed_texture *tracked(ID3D12Resource *res) {
    if (!res) return NULL;
    placed_texture *texture = NULL;
    UINT size = sizeof texture;
    return SUCCEEDED(ID3D12Resource_GetPrivateData(res, &tracking_id, &size, &texture)) ? texture : NULL;
}

static watch_region *watch_for(uintptr_t va, uint64_t size) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)va, &mbi, sizeof mbi) || mbi.Type != MEM_PRIVATE ||
        mbi.State != MEM_COMMIT || size > (uintptr_t)mbi.BaseAddress + mbi.RegionSize - va)
        return NULL;
    uintptr_t base = (uintptr_t)mbi.BaseAddress;
    uintptr_t end = base + mbi.RegionSize;
    watch_region *watch;
    for (watch = watches; watch; watch = watch->next)
        if (watch->base == base && watch->end == end) break;
    if (!watch) {
        ULONG_PTR count = 1;
        DWORD page_size;
        void *page;
        if (GetWriteWatch(0, (void *)va, 1, &page, &count, &page_size) != 0 || !page_size) return NULL;
        watch = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*watch));
        if (!watch) return NULL;
        watch->base = base;
        watch->end = end;
        watch->first = va;
        watch->page_size = page_size;
        watch->next = watches;
        watches = watch;
    }
    if (va < watch->first) watch->first = va;
    if (va + size > watch->last) watch->last = va + size;
    watch->refs++;
    return watch;
}

BOOL tex_register(ID3D12Device *dev, ID3D12Resource *res, uint64_t va, const D3D12_RESOURCE_DESC *desc, BOOL reserved) {
    if (!va || desc->SampleDesc.Count != 1 || (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return FALSE;
    VispotXGComputer *computer = NULL;
    if (FAILED(xg_texture_computer(desc, &computer)) || !computer) return FALSE;
    D3D12_RESOURCE_DESC backend = ID3D12Resource_GetDesc(res);
    UINT count = backend.MipLevels * (backend.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
                                      1 : backend.DepthOrArraySize);
    uint64_t size = ((uint64_t (WINAPI *)(void *))(*(void ***)computer)[3])(computer);
    HRESULT hr = E_NOTIMPL;
    placed_texture *t = NULL;
    if (!size || size > UINTPTR_MAX - va || !count || !subresource_span || !detile) goto fail;
    t = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*t) + count * sizeof(t->sub[0]));
    if (!t) { hr = E_OUTOFMEMORY; goto fail; }
    for (UINT i = 0; i < count; ++i) {
        hr = subresource_span(computer, i, &t->sub[i].offset, &t->sub[i].size);
        if (FAILED(hr)) goto fail;
        if (i % backend.MipLevels && t->sub[i].offset == t->sub[i - 1].offset)
            t->sub[i].shared_span = t->sub[i - 1].shared_span = TRUE;
    }
    t->device = dev;
    t->image = res;
    {
        D3D12_RESOURCE_ALLOCATION_INFO info = ID3D12Device_GetResourceAllocationInfo(dev, 0, 1, &backend);
        t->gpu_bytes = info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes;
    }
    t->computer = computer;
    t->va = va;
    t->size = size;
    t->count = count;
    t->decays = !!(backend.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    t->scan_unwatched = !(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    t->gpu_target = !t->scan_unwatched;
    /* Bink decodes each video frame into single-mip R8 plane textures (a ring
     * of 3); a plane picked up late shows an older frame or mixes Y/U/V from
     * different frames (intro flashes and colour fringing). These are always
     * rescanned at submission, outside the rescan rotation. */
    t->video_plane = t->scan_unwatched && count == 1 && desc->MipLevels == 1 &&
                     (desc->Format == DXGI_FORMAT_R8_UNORM || desc->Format == DXGI_FORMAT_R8_TYPELESS);
    if (reserved) {
        UINT tiles = 0;
        ID3D12Device_GetResourceTiling(dev, res, &tiles, NULL, NULL, NULL, 0, NULL);
        if (!tiles || t->gpu_target) { hr = E_INVALIDARG; goto fail; }
        t->reserved = TRUE;
        t->tiles = tiles;
        t->gpu_bytes = (uint64_t)tiles * RZ_TILE;
    }
    hr = ID3D12Resource_SetPrivateData(res, &tracking_id, sizeof(t), &t);
    if (FAILED(hr)) goto fail;
    if (reserved) {
        AcquireSRWLockExclusive(&rz_lock);
        if (next_serial >= serial_cap) {
            uint32_t cap = serial_cap ? serial_cap * 2 : 65536;
            placed_texture **next = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof *next);
            if (next && by_serial) memcpy(next, by_serial, serial_cap * sizeof *next);
            if (next) {
                if (by_serial) HeapFree(GetProcessHeap(), 0, by_serial);
                by_serial = next;
                serial_cap = cap;
            }
        }
        BOOL ok = next_serial < serial_cap && pmap_put(t);
        if (ok) {
            t->serial = next_serial++;
            by_serial[t->serial] = t;
        }
        ReleaseSRWLockExclusive(&rz_lock);
        if (!ok) { hr = E_OUTOFMEMORY; goto fail; }
    }
    tex_lock();
    t->watch = watch_for(va, size);
    /* On a new placement, pages might have been reset by another texture in
     * the region. Inspect this range once even when the watch has no hits. */
    t->initial = t->scan_unwatched;
    t->next = textures;
    textures = t;
    tex_unlock();
    return TRUE;
fail:
    free_heap(t);
    release_computer(computer);
    static volatile LONG failures;
    VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: placed texture upload unavailable format=%u layout=%#x -> %#lx",
                        desc->Format, desc->Layout, (unsigned long)hr);
    return FALSE;
}

static volatile LONG64 released_textures;
BOOL tex_release_placement(ID3D12Resource *res, ULONG refs, BOOL staging) {
    placed_texture **link = &textures;
    while (*link && (*link)->image != res) link = &(*link)->next;
    if (!*link) return !refs;
    placed_texture *t = *link;
    if (staging) --t->stage_refs;
    if (refs) {
        t->inactive = refs == t->stage_refs;
        return t->inactive;
    }
    *link = t->next;
    InterlockedIncrement64(&released_textures);
    if (t->reserved) {
        AcquireSRWLockExclusive(&rz_lock);
        pmap_del(t);
        by_serial[t->serial] = NULL;
        ReleaseSRWLockExclusive(&rz_lock);
        /* The image is gone with its last reference: its tiles are free once
         * nothing that ran before can still use them. */
        if (t->resident) { /* (a pending unbind holds a reference: never pending here) */
            rz_resident_tiles -= t->tiles;
            rz_pool_release(&rz_pools[t->pool], t->first_tile, t->tiles);
        }
    }
    watch_region *watch = t->watch;
    if (watch && !--watch->refs) {
        watch_region **wlink = &watches;
        while (*wlink != watch) wlink = &(*wlink)->next;
        *wlink = watch->next;
        free_heap(watch->pages);
        free_heap(watch);
    }
    release_computer(t->computer);
    free_heap(t);
    return TRUE;
}

void tex_watch_mapped(ID3D12Resource *res) {
    placed_texture *t = tracked(res);
    if (!t) return;
    tex_lock();
    t->scan_unwatched = TRUE;
    tex_unlock();
}

/* Caller holds upload_lock. */
static void notify_write(const void *address, uint64_t size, const VispotXGComputer *computer, UINT index) {
    uintptr_t begin = (uintptr_t)address;
    if (!size || size > UINTPTR_MAX - begin) return;
    uintptr_t end = begin + size;
    for (placed_texture *t = textures; t; t = t->next) {
        if (t->inactive || begin >= t->va + t->size || end <= t->va) continue;
        if (computer && index < t->count && t->va + t->sub[index].offset == begin &&
            same_layout && same_layout(computer, t->computer)) {
            t->sub[index].dirty = t->sub[index].force = TRUE;
            continue;
        }
        for (UINT i = 0; i < t->count; ++i) {
            texture_subresource *sub = &t->sub[i];
            uintptr_t start = t->va + sub->offset;
            if (begin >= start + sub->size || end <= start) continue;
            sub->dirty = TRUE;
            if (!computer && (!sub->shared_span || (subresource_touches &&
                    subresource_touches(t->computer, i, begin > t->va ? begin - t->va : 0, end - t->va))))
                sub->force = TRUE;
        }
    }
}

__declspec(dllexport) void WINAPI VispotTextureStorageWrite(vs_texture_io *write, UINT event) {
    tex_lock();
    if (event == VS_TEXTURE_IO_BEGIN) {
        write->next = storage_writes;
        storage_writes = write;
    } else {
        vs_texture_io **link = &storage_writes;
        while (*link && *link != write) link = &(*link)->next;
        if (*link) *link = write->next;
        if (event == VS_TEXTURE_IO_COMPLETE) notify_write(write->address, write->size, NULL, 0);
    }
    tex_unlock();
}

__declspec(dllexport) void WINAPI VispotTextureSubresourceWritten(const void *address,
                                                                  const VispotXGComputer *computer, UINT index) {
    uint64_t offset, size;
    if (subresource_span && SUCCEEDED(subresource_span(computer, index, &offset, &size)) &&
        offset <= UINTPTR_MAX - (uintptr_t)address) {
        tex_lock();
        notify_write((const void *)((uintptr_t)address + offset), size, computer, index);
        tex_unlock();
    }
}

void tex_record_barriers(void **ptr, UINT count, const D3D12_RESOURCE_BARRIER *barriers) {
    texture_journal *journal = *ptr;
    for (UINT i = 0; i < count; ++i) {
        const D3D12_RESOURCE_BARRIER *barrier = &barriers[i];
        if (barrier->Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            !tracked(barrier->Transition.pResource)) continue;
        /* A reserved texture a list transitions is used by it; into a write
         * state, it is GPU-written from then on (never unbound). */
        tex_note_copy(barrier->Transition.pResource, !!(barrier->Transition.StateAfter &
                      (D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST |
                       D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                       D3D12_RESOURCE_STATE_DEPTH_WRITE)));
        if (!journal || journal->count == journal->capacity) {
            UINT capacity = journal ? journal->capacity * 2 : 8;
            texture_journal *new = resize(journal, sizeof(*journal) + capacity * sizeof(journal->entries[0]));
            if (!new) {
                static volatile LONG failures;
                VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: could not record placed texture barrier");
                return;
            }
            if (!journal) new->count = 0;
            new->capacity = capacity;
            *ptr = journal = new;
        }
        journal->entries[journal->count++] = (struct texture_transition){barrier->Transition, barrier->Flags};
    }
}

void tex_reset_journal(void **ptr) {
    free_heap(*ptr);
    *ptr = NULL;
}

static void apply_journal(const texture_journal *journal, D3D12_COMMAND_LIST_TYPE type) {
    if (!journal) return;
    for (UINT i = 0; i < journal->count; ++i) {
        const struct texture_transition *entry = &journal->entries[i];
        placed_texture *t = tracked(entry->barrier.pResource);
        if (!t) continue;
        UINT first = entry->barrier.Subresource, last = first + 1;
        if (first == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) { first = 0; last = t->count; }
        for (UINT j = first; j < last && j < t->count; ++j) {
            texture_subresource *sub = &t->sub[j];
            sub->split = entry->flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
            if (!sub->split)
                sub->state = t->decays || type == D3D12_COMMAND_LIST_TYPE_COPY ?
                             D3D12_RESOURCE_STATE_COMMON : entry->barrier.StateAfter;
        }
    }
}

static int compare_pages(const void *a, const void *b) {
    uintptr_t left = (uintptr_t)*(void *const *)a, right = (uintptr_t)*(void *const *)b;
    return (left > right) - (left < right);
}

static void collect_watch(watch_region *w) {
    ULONG_PTR max = (w->last - 1) / w->page_size - w->first / w->page_size + 1;
    w->valid = FALSE;
    if (max > w->capacity) {
        void **pages = resize(w->pages, max * sizeof(*pages));
        if (!pages) return;
        w->pages = pages;
        w->capacity = max;
    }
    DWORD granularity;
    w->count = max;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)w->first, w->last - w->first,
                      w->pages, &w->count, &granularity) != 0) return;
    if (w->count > 1) qsort(w->pages, w->count, sizeof(*w->pages), compare_pages);
    w->valid = TRUE;
}

static BOOL watch_hit(const watch_region *w, uintptr_t addr, uint64_t size) {
    const uintptr_t page = addr - addr % w->page_size;
    ULONG_PTR lo = 0, hi = w->count;
    while (lo < hi) {
        ULONG_PTR mid = lo + (hi - lo) / 2;
        if ((uintptr_t)w->pages[mid] < page) lo = mid + 1;
        else hi = mid;
    }
    return lo < w->count && (uintptr_t)w->pages[lo] < addr + size;
}

/* Two independent CRC lanes keep the backing-range check cheaper than
 * AddrLib detiling. A zero-filled allocation has fingerprint zero. */
__attribute__((target("sse4.2")))
static uint64_t digest_crc(const BYTE *data, size_t size) {
    uint64_t a = 0, b = 0;
    while (size >= 16) {
        uint64_t word[2];
        memcpy(word, data, sizeof word);
        a = _mm_crc32_u64(a, word[0]);
        b = _mm_crc32_u64(b, word[1]);
        data += 16;
        size -= 16;
    }
    while (size--) a = _mm_crc32_u8(a, *data++);
    return (b << 32) | a;
}

static uint64_t digest(const BYTE *data, size_t size) {
    if (__builtin_cpu_supports("sse4.2")) return digest_crc(data, size);
    uint64_t value = 0;
    while (size--) value = (value ^ *data++) * UINT64_C(1099511628211);
    return value;
}

static BOOL snapshot_texture(const placed_texture *t) {
    if (t->size > snapshot_size) {
        BYTE *next = resize(snapshot, t->size);
        if (!next) return FALSE;
        snapshot = next;
        snapshot_size = t->size;
    }
    if (!ReadProcessMemory(GetCurrentProcess(), (void *)t->va, snapshot, t->size, NULL)) return FALSE;
    read_bytes += t->size;
    return TRUE;
}

/* VISPOT_TEX_SCAN_ALL=1 (diagnosis): every CPU-written placed texture is a
 * digest-scan candidate on every submission, whatever its write watch says. */
/* Default ON (2026-11-28): the title fills some textures through another
 * VA of the same physical pages, which write-watch on the texture's own VA
 * never sees, so menus intermittently stayed black (1 of 4 boots good without
 * rescans, 5 of 7 with). VISPOT_TEX_SCAN_ALL=0 turns it off. */
static BOOL scan_all(void) {
    static int on = -1;
    if (on < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_TEX_SCAN_ALL", v, sizeof v);
        on = !(n && n < sizeof v && v[0] == '0');
    }
    return on;
}
/* The full rescan costs about 25 ms per submission once assets are loaded
 * (about 218 MB copied and hashed), which alone held the title at about
 * 20 fps. Each texture is therefore rescanned on one submission in every
 * VISPOT_TEX_SCAN_PERIOD (default 8), staggered by texture, so a CPU write is
 * still picked up within a few frames at about 1/8 of the cost. */
static volatile LONG scan_round;
static BOOL scan_due(const placed_texture *t) {
    if (t->video_plane) return TRUE;
    static int period = -1;
    if (period < 0) {
        char v[8];
        DWORD n = GetEnvironmentVariableA("VISPOT_TEX_SCAN_PERIOD", v, sizeof v);
        period = n && n < sizeof v ? atoi(v) : 8;
        if (period < 1) period = 1;
    }
    uint64_t key = ((uint64_t)(uintptr_t)t >> 4) * UINT64_C(0x9E3779B97F4A7C15);
    return (uint32_t)((key >> 32) + (uint64_t)scan_round) % (uint32_t)period == 0;
}
/* VISPOT_TEX_SCAN_EVERY=<max bytes, decimal> (diagnosis): every tracked texture
 * up to that size, watched or not, is digest-checked on every submission. */
static uint64_t scan_every_limit(void) {
    static int64_t lim = -1;
    if (lim < 0) {
        char v[24];
        DWORD n = GetEnvironmentVariableA("VISPOT_TEX_SCAN_EVERY", v, sizeof v);
        lim = n && n < sizeof v ? (int64_t)_strtoui64(v, NULL, 10) : 0;
    }
    return (uint64_t)lim;
}
static BOOL inspect_subresource(const placed_texture *t, const texture_subresource *sub) {
    if (t->size <= scan_every_limit()) return TRUE;
    if (scan_all() && t->scan_unwatched && scan_due(t)) return TRUE;
    return t->initial || sub->dirty || (t->watch && t->watch->valid ?
           watch_hit(t->watch, t->va + sub->offset, sub->size) : (t->scan_unwatched && scan_due(t)));
}

static BOOL storage_overlaps(const placed_texture *t) {
    for (const vs_texture_io *write = storage_writes; write; write = write->next) {
        uintptr_t begin = (uintptr_t)write->address;
        if (write->size <= UINTPTR_MAX - begin && begin < t->va + t->size && begin + write->size > t->va)
            return TRUE;
    }
    return FALSE;
}

static uint64_t linear_digest(const struct upload_subresource *job, const BYTE *data) {
    const D3D12_SUBRESOURCE_FOOTPRINT *fp = &job->footprint.Footprint;
    uint64_t hash = 0;
    for (SIZE_T row = 0, count = (SIZE_T)fp->Depth * job->rows; row < count; ++row)
        hash = hash * UINT64_C(1099511628211) ^ digest(data + row * fp->RowPitch, job->row_bytes);
    return hash;
}

static staging *stage_texture(placed_texture *t) {
    UINT first = 0;
    while (first < t->count && !inspect_subresource(t, &t->sub[first])) ++first;
    if (first == t->count) return NULL;
    if (storage_overlaps(t) || !snapshot_texture(t)) {
        /* A placement can precede the title committing its backing pages.
         * Preserve explicit writes or consumed watch hits for retry. */
        for (UINT i = first; i < t->count; ++i)
            if (t->watch && t->watch->valid && watch_hit(t->watch, t->va + t->sub[i].offset, t->sub[i].size))
                t->sub[i].dirty = TRUE;
        return NULL;
    }
    staging *stage = NULL;
    UINT64 total = 0;
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(t->image);
    for (UINT i = first; i < t->count; ++i) {
        texture_subresource *sub = &t->sub[i];
        if (!inspect_subresource(t, sub)) continue;
        uint64_t hash = digest(snapshot + sub->offset, sub->size);
        if (!sub->dirty && hash == sub->digest) continue;
        sub->dirty = TRUE;
        if (sub->split) continue;
        if (!stage) {
            stage = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                              sizeof(*stage) + (t->count - first) * sizeof(stage->sub[0]));
            if (!stage) continue;
            stage->texture = t;
        }
        struct upload_subresource *job = &stage->sub[stage->count];
        job->index = i;
        job->digest = hash;
        UINT64 aligned = (total + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                         ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        UINT64 size = UINT64_MAX;
        ID3D12Device_GetCopyableFootprints(t->device, &desc, i, 1, aligned, &job->footprint,
                                           &job->rows, &job->row_bytes, &size);
        if (!size || size == UINT64_MAX || size > UINT64_MAX - aligned) continue;
        total = aligned + size;
        ++stage->count;
    }
    t->initial = FALSE;
    if (!stage) return NULL;
    if (!stage->count) { free_heap(stage); return NULL; }
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = total,
        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HRESULT hr = ID3D12Device_CreateCommittedResource(t->device, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&stage->buffer);
    BYTE *map = NULL;
    D3D12_RANGE read = {0, 0};
    if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(stage->buffer, 0, &read, (void **)&map);
    if (SUCCEEDED(hr)) {
        UINT filled = 0;
        for (UINT i = 0; i < stage->count; ++i) {
            struct upload_subresource *job = &stage->sub[i];
            texture_subresource *sub = &t->sub[job->index];
            UINT64 offset = job->footprint.Offset;
            SIZE_T pitch = job->footprint.Footprint.RowPitch;
            LARGE_INTEGER detile_start, detile_end;
            QueryPerformanceCounter(&detile_start);
            hr = detile(t->computer, 0, job->index, snapshot, t->size, map + offset, total - offset,
                        pitch, pitch * job->rows);
            QueryPerformanceCounter(&detile_end);
            detile_ticks += detile_end.QuadPart - detile_start.QuadPart;
            if (SUCCEEDED(hr)) {
                /* A write to one mip tail member can also dirty every
                 * sibling's tiled span. Preserve GPU writes to siblings
                 * whose actual CPU texels have not changed. */
                if (sub->shared_span) {
                    job->content_digest = linear_digest(job, map + offset);
                    if (!sub->force && job->content_digest == sub->content_digest) {
                        sub->digest = job->digest;
                        sub->dirty = FALSE;
                        continue;
                    }
                }
                stage->sub[filled++] = *job;
            } else {
                static volatile LONG failures;
                VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: detile placed texture subresource %u fmt=%u -> %#lx",
                                    job->index, desc.Format, (unsigned long)hr);
            }
        }
        stage->count = filled;
        ID3D12Resource_Unmap(stage->buffer, 0, NULL);
        if (filled) {
            stage->bytes = total;
            LONG64 live = InterlockedAdd64(&staging_live, (LONG64)total);
            if (live > staging_peak) staging_peak = live;
            ID3D12Resource_AddRef(t->image);
            ++t->stage_refs;
            return stage;
        }
    } else {
        static volatile LONG failures;
        VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: texture staging allocation/map failed %#lx", (unsigned long)hr);
    }
    if (stage->buffer) ID3D12Resource_Release(stage->buffer);
    free_heap(stage);
    return NULL;
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *res, UINT index,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {res, index, before, after}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

static HRESULT record_upload(upload_batch *batch, ID3D12Device *dev, upload_batch *previous) {
    batch->device = dev;
    (void)previous;
    /* One upload queue: binds of reserved images precede their copies. */
    HRESULT hr = rz_queues(dev);
    if (FAILED(hr)) return hr;
    batch->queue = upload_queue;
    ID3D12CommandQueue_AddRef(batch->queue);
    hr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&batch->fence);
    if (FAILED(hr)) return hr;
    hr = ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&batch->allocator);
    if (FAILED(hr)) return hr;
    hr = ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch->allocator, NULL,
                                      &IID_ID3D12GraphicsCommandList, (void **)&batch->list);
    if (FAILED(hr)) return hr;
    for (staging *stage = batch->stages; stage; stage = stage->next) {
        ID3D12Resource *image = stage->texture->image;
        for (UINT i = 0; i < stage->count; ++i) {
            const struct upload_subresource *job = &stage->sub[i];
            D3D12_RESOURCE_STATES state = stage->texture->sub[job->index].state;
            D3D12_TEXTURE_COPY_LOCATION src = {.pResource = stage->buffer,
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = job->footprint};
            D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = image,
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = job->index};
            transition(batch->list, image, job->index, state, D3D12_RESOURCE_STATE_COPY_DEST);
            ID3D12GraphicsCommandList_CopyTextureRegion(batch->list, &dst, 0, 0, 0, &src, NULL);
            transition(batch->list, image, job->index, D3D12_RESOURCE_STATE_COPY_DEST, state);
        }
    }
    return ID3D12GraphicsCommandList_Close(batch->list);
}

static void release_stages(staging *stages) {
    while (stages) {
        staging *stage = stages;
        stages = stage->next;
        InterlockedAdd64(&staging_live, -(LONG64)stage->bytes);
        ID3D12Resource_Release(stage->buffer);
        mem_release_staged_texture(stage->texture->image);
        free_heap(stage);
    }
}

static void release_batches(upload_batch *batches) {
    while (batches) {
        upload_batch *batch = batches;
        batches = batch->next;
        if (batch->list) ID3D12GraphicsCommandList_Release(batch->list);
        if (batch->allocator) ID3D12CommandAllocator_Release(batch->allocator);
        if (batch->fence) ID3D12Fence_Release(batch->fence);
        if (batch->queue) ID3D12CommandQueue_Release(batch->queue);
        release_stages(batch->stages);
        free_heap(batch);
    }
}

/* Caller holds upload_lock. Drop GPU references after releasing the lock. */
static upload_batch *collect_batches(void) {
    upload_batch *retired = NULL;
    upload_batch **link = &pending;
    while (*link) {
        upload_batch *old = *link;
        if (ID3D12Fence_GetCompletedValue(old->fence) < 1) {
            link = &old->next;
            continue;
        }
        *link = old->next;
        old->next = retired;
        retired = old;
    }
    return retired;
}

void tex_collect(void) {
    tex_lock();
    upload_batch *retired = collect_batches();
    tex_unlock();
    release_batches(retired);
}

/* Caller holds upload_lock. On success, the newest fence on the device's
 * upload queue also covers every earlier in-flight upload on that queue. */
static upload_batch *submit_upload(ID3D12Device *dev, upload_batch *prior, staging **stages,
                                   upload_batch **retired) {
    static volatile LONG failures;
    upload_batch *batch = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*batch));
    if (!batch) return prior;
    batch->stages = *stages;
    *stages = NULL;
    HRESULT hr = record_upload(batch, dev, prior);
    if (FAILED(hr)) {
        VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: record texture uploads failed %#lx", (unsigned long)hr);
        batch->next = *retired;
        *retired = batch;
        return prior;
    }

    ID3D12CommandList *upload = (ID3D12CommandList *)batch->list;
    ID3D12CommandQueue_ExecuteCommandLists(batch->queue, 1, &upload);
    hr = ID3D12CommandQueue_Signal(batch->queue, batch->fence, 1);
    /* Keep resources alive if a removed device rejects its signal. */
    batch->next = pending;
    pending = batch;
    if (FAILED(hr)) {
        VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: texture upload fence signal failed %#lx", (unsigned long)hr);
        return prior;
    }
    batch->signaled = TRUE;
    for (staging *s = batch->stages; s; s = s->next) {
        if (!s->texture->uploaded) {
            ++images;
            s->texture->uploaded = TRUE;
        }
        ++uploads;
        for (UINT i = 0; i < s->count; ++i) {
            const struct upload_subresource *job = &s->sub[i];
            texture_subresource *sub = &s->texture->sub[job->index];
            sub->digest = job->digest;
            sub->content_digest = job->content_digest;
            sub->dirty = FALSE;
            sub->force = FALSE;
            ++subresources;
            bytes += job->row_bytes * job->rows * job->footprint.Footprint.Depth;
        }
    }
    return batch;
}

void tex_execute(ID3D12CommandQueue *queue, D3D12_COMMAND_LIST_TYPE type, UINT count,
                 ID3D12CommandList *const *lists, void *const *journals) {
    static volatile LONG failures;
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    staging *stages = NULL;
    tex_lock();
    upload_batch *retired = collect_batches();
    ID3D12Device *dev = NULL;
    if (count && textures &&
        SUCCEEDED(ID3D12CommandQueue_GetDevice(queue, &IID_ID3D12Device, (void **)&dev))) {
        upload_batch *wait = pending;
        while (wait && (wait->device != dev || !wait->signaled)) wait = wait->next;
        for (watch_region *w = watches; w; w = w->next) collect_watch(w);
        InterlockedIncrement(&scan_round);
        if (tex_residency_on()) {
            ++rz_epoch;
            rz_collect();
            BOOL bound = FALSE;
            AcquireSRWLockExclusive(&rz_lock);
            for (placed_texture *t = textures; t; t = t->next) {
                if (!t->reserved || t->inactive || t->device != dev) continue;
                if (!(t->slot_refs > 0 || t->needed || t->pinned)) continue;
                t->last_reach = rz_epoch;
                if (!t->resident) {
                    if (!rz_bind(t)) continue; /* stays needed; retried next submission */
                    bound = TRUE;
                }
                t->needed = FALSE;
            }
            ReleaseSRWLockExclusive(&rz_lock);
            if (bound) ID3D12CommandQueue_Signal(upload_queue, bind_fence, ++bind_value);
            rz_evict_for_budget();
        }
        for (placed_texture *t = textures; t; t = t->next) {
            if (t->inactive) continue;
            if (t->reserved && !t->resident) continue; /* uploaded in full when bound */
            if (t->device != dev) {
                // Preserve hits when allocating resources across devices.
                if (t->watch && t->watch->valid)
                    for (UINT i = 0; i < t->count; ++i)
                        if (watch_hit(t->watch, t->va + t->sub[i].offset, t->sub[i].size)) t->sub[i].dirty = TRUE;
                continue;
            }
            staging *stage = stage_texture(t);
            if (!stage) continue;
            if (t->gpu_target) {
                /* A CPU snapshot overwriting a GPU-rendered target (black-UI suspect). */
                static volatile LONG rt_uploads;
                D3D12_RESOURCE_DESC rd = ID3D12Resource_GetDesc(t->image);
                LONG k = InterlockedIncrement(&rt_uploads);
                static int skip = -1;
                if (skip < 0) skip = GetEnvironmentVariableA("VISPOT_TEX_NO_RT_UPLOAD", NULL, 0) != 0;
                if (vs_should_log(k) || (rd.Width >= 1920 && k < 4096))
                    vs_log("d3d12_xs: CPU snapshot upload into GPU target #%ld %p va %#llx %llux%u fmt %d "
                           "(initial %d, mapped %d)%s", k, (void *)t->image, (unsigned long long)t->va,
                           (unsigned long long)rd.Width, rd.Height, rd.Format, t->initial, t->scan_unwatched,
                           skip ? " SKIPPED" : "");
                if (skip) {
                    for (UINT i = 0; i < t->count; ++i) t->sub[i].dirty = FALSE;
                    release_stages(stage);
                    continue;
                }
            }
            stage->next = stages;
            stages = stage;
        }
        if (stages) {
            wait = submit_upload(dev, wait, &stages, &retired);
            /* bind_fence covers every upload-queue operation (unbinds wait on it). */
            if (upload_queue && bind_fence) ID3D12CommandQueue_Signal(upload_queue, bind_fence, ++bind_value);
        }
        if (bind_fence && bind_value && ID3D12Fence_GetCompletedValue(bind_fence) < bind_value) {
            HRESULT hr = ID3D12CommandQueue_Wait(queue, bind_fence, bind_value);
            if (FAILED(hr))
                VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: title queue residency wait failed %#lx", (unsigned long)hr);
        }
        /* Independent upload queue: a title queue may already be blocked on
         * a different title queue. Neither can block the upload copy. */
        if (wait && ID3D12Fence_GetCompletedValue(wait->fence) < 1) {
            HRESULT hr = ID3D12CommandQueue_Wait(queue, wait->fence, 1);
            if (FAILED(hr))
                VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: title queue texture upload wait failed %#lx", (unsigned long)hr);
        }
        ID3D12Device_Release(dev);
    }
    QueryPerformanceCounter(&end);
    uint64_t elapsed = end.QuadPart - start.QuadPart;
    ++submissions;
    upload_ticks += elapsed;
    if (elapsed > max_ticks) max_ticks = elapsed;
    ID3D12CommandQueue_ExecuteCommandLists(queue, count, lists);
    if (tex_residency_on() && upload_queue) {
        /* Unbinds wait for this submission. */
        UINT q = 0;
        while (q < ntitle_queues && title_queues[q].queue != queue) q++;
        if (q == ntitle_queues && q < RZ_MAX_QUEUES) {
            ID3D12Device *qdev = NULL;
            if (SUCCEEDED(ID3D12CommandQueue_GetDevice(queue, &IID_ID3D12Device, (void **)&qdev))) {
                if (SUCCEEDED(ID3D12Device_CreateFence(qdev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                                       (void **)&title_queues[q].fence))) {
                    title_queues[q].queue = queue;
                    ntitle_queues++;
                }
                ID3D12Device_Release(qdev);
            }
        }
        if (q < ntitle_queues) rz_pop(q);
        if (q < ntitle_queues && title_queues[q].count < RZ_RING &&
            SUCCEEDED(ID3D12CommandQueue_Signal(queue, title_queues[q].fence, title_queues[q].value + 1))) {
            UINT at = (title_queues[q].head + title_queues[q].count++) % RZ_RING;
            title_queues[q].ring_value[at] = ++title_queues[q].value;
            title_queues[q].ring_epoch[at] = rz_epoch;
        } else if (!rz_untracked) {
            rz_untracked = rz_epoch;
            vs_log("d3d12_xs: residency: untracked title submission (queue %p): unbinding disabled", (void *)queue);
        }
    }
    for (UINT i = 0; i < count; ++i) apply_journal(journals[i], type);
    tex_unlock();
    release_batches(retired);
    release_stages(stages);
    if (rz_nlater) rz_release_later();
}

typedef struct { uintptr_t va, end; size_t age; } span_ent;
static int span_cmp(const void *a, const void *b) {
    const span_ent *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
}
/* Working-set telemetry: which live textures a shader can reach now (a view in
 * a shader-visible or raw-table slot). */
typedef struct { void *image; uintptr_t va; uint64_t size, gpu_bytes; BOOL gpu_target, bindable, resident_reserved; size_t age; } bind_ent;
typedef struct { bind_ent *v; size_t n; } bind_set;
static int bind_cmp(const void *a, const void *b) {
    uintptr_t x = (uintptr_t)((const bind_ent *)a)->image, y = (uintptr_t)((const bind_ent *)b)->image;
    return x < y ? -1 : x > y;
}
static int bind_by_va(const void *a, const void *b) {
    const bind_ent *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
}
static void mark_bindable(void *res, void *ctx) {
    bind_set *set = ctx;
    bind_ent key = {.image = res};
    bind_ent *e = bsearch(&key, set->v, set->n, sizeof *e, bind_cmp);
    if (e) e->bindable = TRUE;
}
static void report_bindable(void) {
    tex_lock();
    size_t n = 0;
    for (placed_texture *t = textures; t; t = t->next) n++;
    bind_set set = {n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof(bind_ent)) : NULL, 0};
    if (set.v)
        for (placed_texture *t = textures; t; t = t->next, set.n++) /* list order: newest first */
            set.v[set.n] = (bind_ent){t->image, t->va, t->size, t->gpu_bytes, t->gpu_target, FALSE,
                                      t->reserved && t->resident, set.n};
    tex_unlock();
    if (!set.v) return;
    qsort(set.v, set.n, sizeof *set.v, bind_cmp);
    LARGE_INTEGER a, b, f;
    QueryPerformanceCounter(&a);
    desc_for_each_bindable(mark_bindable, &set);
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    uint64_t gpu = 0, bound = 0, bound_gpu = 0, targets = 0, target_gpu = 0, cold = 0, cold_gpu = 0;
    for (size_t i = 0; i < set.n; i++) {
        const bind_ent *e = &set.v[i];
        gpu += e->gpu_bytes;
        if (e->bindable) bound++, bound_gpu += e->gpu_bytes;
        if (e->gpu_target) targets++, target_gpu += e->gpu_bytes;
        if (!e->bindable && !e->gpu_target) cold++, cold_gpu += e->gpu_bytes;
    }
    vs_log("d3d12_xs: texture working set: live %zu = %.0f MiB backend; bindable now %llu = %.0f MiB; "
           "GPU targets %llu = %.0f MiB; unbindable CPU-sourced %llu = %.0f MiB (scan %.1f ms)", set.n,
           gpu / 1048576.0, (unsigned long long)bound, bound_gpu / 1048576.0, (unsigned long long)targets,
           target_gpu / 1048576.0, (unsigned long long)cold, cold_gpu / 1048576.0,
           1000.0 * (b.QuadPart - a.QuadPart) / f.QuadPart);
    /* Title-memory overlap per class: summed spans vs their union. */
    for (int target = 1; target >= 0; target--) {
        span_ent *v = HeapAlloc(GetProcessHeap(), 0, set.n * sizeof *v);
        if (!v) break;
        size_t m = 0;
        uint64_t sum = 0, uni = 0;
        for (size_t i = 0; i < set.n; i++)
            if (set.v[i].gpu_target == target) {
                v[m++] = (span_ent){set.v[i].va, set.v[i].va + set.v[i].size, 0};
                sum += set.v[i].size;
            }
        qsort(v, m, sizeof *v, span_cmp);
        uintptr_t lo = 0, hi = 0;
        for (size_t i = 0; i < m; i++) {
            if (v[i].va >= hi) { uni += hi - lo; lo = v[i].va; hi = v[i].end; }
            else if (v[i].end > hi) hi = v[i].end;
        }
        uni += hi - lo;
        HeapFree(GetProcessHeap(), 0, v);
        vs_log("d3d12_xs: texture title memory (%s): %zu textures, summed %.0f MiB, distinct %.0f MiB",
               target ? "GPU targets" : "CPU-sourced", m, sum / 1048576.0, uni / 1048576.0);
    }
    /* Backed reserved textures whose title memory a newer live texture
     * overlaps (what an "overwritten texture" rule could still drop). */
    {
        bind_ent *v = HeapAlloc(GetProcessHeap(), 0, set.n * sizeof *v);
        if (v) {
            memcpy(v, set.v, set.n * sizeof *v);
            qsort(v, set.n, sizeof *v, bind_by_va);
            BYTE *hit = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, set.n);
            if (hit) {
                for (size_t i = 0; i < set.n; i++)
                    for (size_t j = i + 1; j < set.n && v[j].va < v[i].va + v[i].size; j++) {
                        size_t older = v[i].age > v[j].age ? i : j; /* larger age = older */
                        hit[older] = 1;
                    }
                uint64_t n = 0, bytes = 0, nb = 0, bb = 0;
                for (size_t i = 0; i < set.n; i++)
                    if (hit[i] && v[i].resident_reserved) {
                        n++, bytes += v[i].gpu_bytes;
                        if (v[i].bindable) nb++, bb += v[i].gpu_bytes;
                    }
                vs_log("d3d12_xs: residency: backed textures overlapped by newer ones: %llu = %.0f MiB (bindable %llu = %.0f MiB)",
                       (unsigned long long)n, bytes / 1048576.0, (unsigned long long)nb, bb / 1048576.0);
                HeapFree(GetProcessHeap(), 0, hit);
            }
            HeapFree(GetProcessHeap(), 0, v);
        }
    }
    vs_log("d3d12_xs: texture staging live %.0f MiB (peak %.0f MiB)", staging_live / 1048576.0,
           staging_peak / 1048576.0);
    if (tex_residency_on()) {
        tex_lock();
        uint64_t reserved = 0, reserved_tiles = 0, pinned = 0, pool_tiles = 0;
        for (placed_texture *t = textures; t; t = t->next)
            if (t->reserved) reserved++, reserved_tiles += t->tiles, pinned += t->pinned;
        for (UINT i = 0; i < rz_npools; i++) pool_tiles += rz_pools[i].heap ? rz_pools[i].tiles : 0;
        vs_log("d3d12_xs: residency: reserved textures %llu (%.0f MiB if all bound), resident %.0f MiB in pools of "
               "%.0f MiB, pinned %llu, binds %llu, evictions %llu, bind failures %llu",
               (unsigned long long)reserved, reserved_tiles / 16.0, rz_resident_tiles / 16.0, pool_tiles / 16.0,
               (unsigned long long)pinned, (unsigned long long)rz_binds, (unsigned long long)rz_evictions,
               (unsigned long long)rz_bind_failures);
        tex_unlock();
    }
    HeapFree(GetProcessHeap(), 0, set.v);
}

void tex_report(void) {
    tex_collect();
    /* Live tracked textures, their title-layout bytes, and how many sit under
     * a newer live texture's memory (memory the title recycled without
     * releasing the older resource). */
    {
        tex_lock();
        size_t n = 0;
        uint64_t live_bytes = 0;
        for (placed_texture *t = textures; t; t = t->next) n++, live_bytes += t->size;
        span_ent *v = n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof *v) : NULL;
        size_t k = 0;
        if (v)
            for (placed_texture *t = textures; t; t = t->next, k++) v[k] = (span_ent){t->va, t->va + t->size, k};
        tex_unlock();
        size_t shadowed = 0;
        uint64_t shadowed_bytes = 0;
        if (v) {
            qsort(v, n, sizeof *v, span_cmp);
            size_t reach = 0; /* index of the entry reaching furthest so far */
            for (size_t i = 1; i < n; i++) {
                if (v[i].va < v[reach].end) { /* overlap: the older one (larger age) is shadowed */
                    span_ent *old = v[i].age > v[reach].age ? &v[i] : &v[reach];
                    if (old->age != (size_t)-1) {
                        shadowed++;
                        shadowed_bytes += old->end - old->va;
                        old->age = (size_t)-1;
                    }
                }
                if (v[i].end > v[reach].end) reach = i;
            }
            HeapFree(GetProcessHeap(), 0, v);
        }
        vs_log("d3d12_xs: textures live=%zu (%.0f MiB title layout), released=%lld, shadowed by newer placements=%zu "
               "(%.0f MiB)", n, live_bytes / 1048576.0, (long long)released_textures, shadowed,
               shadowed_bytes / 1048576.0);
        mem_log_budget();
    }
    report_bindable();
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    tex_lock();
    if (submissions)
        vs_log("d3d12_xs: texture images=%llu uploads=%llu subresources=%llu bytes=%llu submissions=%llu "
               "snapshot-bytes=%llu prep-mean=%.3fms prep-max=%.3fms detile-ms=%.1f (interval) %.1f (total)",
               (unsigned long long)images, (unsigned long long)uploads,
               (unsigned long long)subresources, (unsigned long long)bytes,
               (unsigned long long)submissions, (unsigned long long)read_bytes,
               1000.0 * upload_ticks / frequency.QuadPart / submissions, 1000.0 * max_ticks / frequency.QuadPart,
               1000.0 * (detile_ticks - detile_reported) / frequency.QuadPart,
               1000.0 * detile_ticks / frequency.QuadPart);
    detile_reported = detile_ticks;
    tex_unlock();
}
