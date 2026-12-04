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
    /* Residency unit (reserved images): every standard subresource is one,
     * the packed mip tail (all packed subresources) another, held by its
     * first subresource. Backend tiles [rz_start, rz_start + rz_tiles) come
     * from pool run rz_pool/rz_first while bound. */
    uint32_t rz_start, rz_tiles, rz_pool, rz_first;
    BOOL rz_bound, rz_packed;
    BOOL rz_super; /* a newer live texture occupies its mapped title pages */
    BOOL rz_zero;  /* its title bytes were all zero at the last upload (bound units) */
    uint64_t rz_gone; /* epoch its title pages were first seen unmapped while bound (0: mapped) */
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
    /* Source provenance (telemetry, story-loading 12.25): title bytes changed
     * after the first upload by storage writes (XCRDAPI) or CPU stores. */
    BOOL storage_since_upload, changed_storage, changed_cpu;
    BOOL gpu_target; /* RT or UAV at placement: the GPU renders it */
    BOOL video_plane; /* CPU-written single-subresource R8 (Bink video planes) */
    /* Residency (reserved backend image; see residency.h). */
    BOOL reserved, resident, pinned, needed;
    UINT tiles, tiles_bound, packed_owner;
    BOOL rz_full;          /* every unit bound */
    BOOL rz_recheck;       /* title pages under it changed: re-check unbound units */
    BOOL rz_gone_check;    /* title pages under it changed: re-check bound units */
    UINT rz_gone_n;        /* bound units waiting to be released (title unmapped their pages) */
    uint64_t rz_checked;   /* epoch its unbound units were last checked (0: never) */
    uint64_t placed_seq;   /* placement order (all tracked textures) */
    struct placed_texture *next_new; /* placed since the last supersede pass */
    D3D12_RESOURCE_DESC title_desc;
    uint32_t serial;
    LONG slot_refs;        /* shader-visible / raw-table slots holding a view of it */
    uint64_t last_reach;   /* submission epoch it was last reachable */
    uint64_t unbind_value; /* bind_fence value its unbind completes at (0: none); holds a reference */
    /* Title-memory reclaim (see "Title-memory reclaim"). */
    struct rc_rec *rc;     /* its title pages are guarded (holds an image reference) */
    uint64_t last_change;  /* submission its title bytes or image last changed */
    uint64_t rc_retry;     /* not a reclaim candidate before this submission */
    UINT rc_restores;
    texture_subresource sub[];
} placed_texture;

typedef struct staging {
    struct staging *next;
    placed_texture *texture;
    ID3D12Resource *buffer; /* the staging ring's buffer (not owned) when ring_seq != 0 */
    uint64_t bytes;
    uint64_t ring_seq;      /* staging ring allocation (story-loading 12.26), 0: own buffer */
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
    UINT64 value; /* fence value this batch signals (pooled fences count up) */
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

/* ---- persistent staging ring (story-loading 12.26) -----------------------
 * Texture uploads used to create one UPLOAD committed buffer per staged
 * texture, plus a fence, allocator and list per batch, on the title's submit
 * thread. Under host pressure one such driver allocation blocked for > 20 s
 * and the title's watchdog fired (int1d, int1g). Now staging comes from one
 * persistently mapped UPLOAD buffer used as a FIFO ring: an allocation is
 * freed when the batch that copies from it completes (its fence), batch
 * objects are pooled, and a full ring makes the pass submit what it staged
 * and wait for the oldest batch instead of allocating. The ring starts at
 * VISPOT_TEX_RING_MIB (default: local heap budget / 64, at least 32 MiB) and
 * only grows while empty, up to budget / 16; a stage larger than that uses
 * its own buffer as before. */
#define RING_ALIGN 512 /* D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT */
static void free_heap(void *ptr);
typedef struct { uint64_t seq, off, size; ID3D12Fence *fence; UINT64 value; int state; } ring_ent;
enum { RING_STAGED, RING_SUBMITTED, RING_DONE };
static SRWLOCK ring_lock = SRWLOCK_INIT;
static struct {
    ID3D12Device *device;
    ID3D12Resource *buffer;
    BYTE *map;
    uint64_t size, head, cap_bytes, want;
    ring_ent *ents;
    size_t first, count, cap; /* FIFO of live allocations, oldest at ents[first] */
    uint64_t next_seq;
    ID3D12Resource *garbage; /* a replaced buffer, released outside upload_lock */
    uint64_t allocs, waits, flushes, own_buffers, grows;
    LONG64 wait_ms, wait_max_ms;
    ULONGLONG last_full_wait;
} ring;

static ring_ent *ring_at(size_t i) { return &ring.ents[(ring.first + i) % ring.cap]; }
static ring_ent *ring_find(uint64_t seq) {
    for (size_t i = 0; i < ring.count; i++)
        if (ring_at(i)->seq == seq) return ring_at(i);
    return NULL;
}
/* Caller holds ring_lock. Frees completed allocations from the oldest. */
static void ring_retire_locked(void) {
    while (ring.count) {
        ring_ent *e = ring_at(0);
        if (e->state == RING_SUBMITTED && e->fence && ID3D12Fence_GetCompletedValue(e->fence) >= e->value)
            e->state = RING_DONE;
        if (e->state != RING_DONE) break;
        ring.first = (ring.first + 1) % ring.cap;
        ring.count--;
    }
    if (!ring.count) ring.head = 0;
}
static uint64_t ring_budget(void) {
    uint64_t demand = 0, budget = 0;
    return mem_device_demand(&demand, &budget) && budget ? budget : (uint64_t)1 << 32;
}
/* Caller holds upload_lock. 1: [*off, +n) of ring.buffer reserved (seq in
 * *seq); 0: full (submit, wait, retry); -1: use an own buffer. */
static int ring_alloc(ID3D12Device *dev, uint64_t n, uint64_t *off, uint64_t *seq) {
    n = (n + RING_ALIGN - 1) & ~(uint64_t)(RING_ALIGN - 1);
    AcquireSRWLockExclusive(&ring_lock);
    ring_retire_locked();
    int rc = -1;
    if (!ring.cap_bytes) {
        const uint64_t budget = ring_budget();
        char v[16];
        DWORD k = GetEnvironmentVariableA("VISPOT_TEX_RING_MIB", v, sizeof v);
        const BOOL fixed = k && k < sizeof v && atoi(v) > 0; /* an explicit size never grows */
        uint64_t start = fixed ? (uint64_t)atoi(v) << 20 : budget / 64;
        if (!fixed && start < (32u << 20)) start = 32u << 20;
        ring.cap_bytes = fixed ? start : budget / 16 > start ? budget / 16 : start;
        ring.want = start;
    }
    if (ring.device && ring.device != dev) goto out; /* one device */
    if (n > ring.cap_bytes) { ring.own_buffers++; goto out; }
    if (n > ring.size && ring.count) {
        /* Larger than the ring: grow once it drains; this one uses its own buffer. */
        if (n > ring.want) ring.want = n;
        ring.own_buffers++;
        goto out;
    }
    if (!ring.count && (n > ring.size || ring.want > ring.size)) {
        uint64_t size = ring.want > n ? ring.want : n;
        uint64_t p2 = 1u << 20;
        while (p2 < size) p2 <<= 1;
        if (p2 > ring.cap_bytes) p2 = (ring.cap_bytes + RING_ALIGN - 1) & ~(uint64_t)(RING_ALIGN - 1);
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = p2, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ID3D12Resource *buf = NULL;
        BYTE *map = NULL;
        D3D12_RANGE none = {0, 0};
        if (FAILED(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&buf)) ||
            FAILED(ID3D12Resource_Map(buf, 0, &none, (void **)&map))) {
            if (buf) ID3D12Resource_Release(buf);
            ring.want = ring.size; /* keep the ring we have */
            if (n > ring.size) { ring.own_buffers++; goto out; }
        } else {
            mem_ledger_add(buf, MEM_STAGING, p2);
            if (ring.buffer) { /* idle: no live allocation; released after upload_lock */
                if (ring.garbage) ID3D12Resource_Release(ring.garbage);
                ring.garbage = ring.buffer;
            }
            ring.buffer = buf, ring.map = map, ring.size = p2, ring.head = 0, ring.device = dev;
            ring.want = p2;
            ring.grows++;
            vs_log("d3d12_xs: texture staging ring %.0f MiB (cap %.0f MiB)", p2 / 1048576.0, ring.cap_bytes / 1048576.0);
        }
    }
    uint64_t at = UINT64_MAX;
    if (!ring.count) at = 0;
    else {
        /* Live bytes run from the oldest allocation to head, possibly wrapped. */
        const uint64_t tail = ring_at(0)->off;
        const BOOL wrapped = ring_at(ring.count - 1)->off < tail;
        if (!wrapped) {
            if (ring.head + n <= ring.size) at = ring.head;
            else if (n <= tail) at = 0;
        } else if (ring.head + n <= tail) at = ring.head;
    }
    if (at == UINT64_MAX) { rc = 0; goto out; }
    if (ring.count == ring.cap) {
        size_t cap = ring.cap ? ring.cap * 2 : 256;
        ring_ent *e = HeapAlloc(GetProcessHeap(), 0, cap * sizeof *e);
        if (!e) { ring.own_buffers++; goto out; }
        for (size_t i = 0; i < ring.count; i++) e[i] = *ring_at(i);
        free_heap(ring.ents);
        ring.ents = e, ring.cap = cap, ring.first = 0;
    }
    *seq = ++ring.next_seq;
    *ring_at(ring.count) = (ring_ent){*seq, at, n, NULL, 0, RING_STAGED};
    ring.count++;
    ring.head = at + n;
    *off = at;
    ring.allocs++;
    rc = 1;
out:
    ReleaseSRWLockExclusive(&ring_lock);
    return rc;
}
static void ring_submitted(uint64_t seq, ID3D12Fence *fence, UINT64 value) {
    AcquireSRWLockExclusive(&ring_lock);
    ring_ent *e = ring_find(seq);
    if (e && e->state == RING_STAGED) e->fence = fence, e->value = value, e->state = RING_SUBMITTED;
    ReleaseSRWLockExclusive(&ring_lock);
}
static void ring_free(uint64_t seq) {
    AcquireSRWLockExclusive(&ring_lock);
    ring_ent *e = ring_find(seq);
    if (e) e->state = RING_DONE, e->fence = NULL;
    ring_retire_locked();
    ReleaseSRWLockExclusive(&ring_lock);
}
/* Waits (CPU) for the oldest submitted allocation's batch. 1 if space was freed. */
static int ring_wait_oldest(void) {
    AcquireSRWLockExclusive(&ring_lock);
    const size_t initial_count = ring.count;
    ring_retire_locked();
    /* The flush may have finished before we came here. Retry the staging
     * allocation immediately instead of deferring this texture. */
    if (!ring.count || ring.count < initial_count) {
        ReleaseSRWLockExclusive(&ring_lock);
        return 1;
    }
    ring_ent *e = ring.count ? ring_at(0) : NULL;
    ID3D12Fence *f = e && e->state == RING_SUBMITTED ? e->fence : NULL;
    const UINT64 v = f ? e->value : 0;
    if (f) ID3D12Fence_AddRef(f);
    ReleaseSRWLockExclusive(&ring_lock);
    if (!f) return 0;
    const ULONGLONG t0 = GetTickCount64();
    static HANDLE ev;
    if (!ev) ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (ID3D12Fence_GetCompletedValue(f) < v && ev && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(f, v, ev)))
        WaitForSingleObject(ev, 10000);
    ID3D12Fence_Release(f);
    const LONG64 ms = (LONG64)(GetTickCount64() - t0);
    AcquireSRWLockExclusive(&ring_lock);
    ring.waits++;
    /* One burst should not permanently double the pinned upload buffer.
     * Grow for recurring waits only when the replacement fits in host
     * headroom alongside the old buffer. */
    const ULONGLONG now = GetTickCount64();
    if (ring.want < ring.cap_bytes && ring.last_full_wait && now - ring.last_full_wait <= 1000) {
        const uint64_t want = ring.size > ring.cap_bytes / 2 ? ring.cap_bytes : ring.size * 2;
        MEMORYSTATUSEX mem = {.dwLength = sizeof mem};
        if (GlobalMemoryStatusEx(&mem) && mem.ullAvailPhys >= want + mem.ullTotalPhys / 16)
            ring.want = want;
    }
    ring.last_full_wait = now;
    ring.wait_ms += ms;
    if (ms > ring.wait_max_ms) ring.wait_max_ms = ms;
    ring_retire_locked();
    const int freed = ring.count < initial_count;
    ReleaseSRWLockExclusive(&ring_lock);
    return freed;
}
static BOOL ring_full_hit; /* stage_texture found the ring full (upload_lock) */
/* Test hook: ring size, allocations, full waits, early submits, own buffers, grows, pooled batches reused. */
__declspec(dllexport) void WINAPI VispotTextureRingStats(UINT64 out[7]);
/* After upload_lock: release a replaced ring buffer (it had no live allocation). */
static void ring_drop_garbage(void) {
    AcquireSRWLockExclusive(&ring_lock);
    ID3D12Resource *g = ring.garbage;
    ring.garbage = NULL;
    ReleaseSRWLockExclusive(&ring_lock);
    if (g) ID3D12Resource_Release(g);
}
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

/* The holder is tracked per thread so that the reclaim fault handler can run
 * on a thread that already holds the lock (it must not reacquire it). */
static _Thread_local int tex_lock_held;
void tex_lock(void) { AcquireSRWLockExclusive(&upload_lock); tex_lock_held = 1; }
void tex_unlock(void) { tex_lock_held = 0; ReleaseSRWLockExclusive(&upload_lock); }
int tex_lock_is_held(void) { return tex_lock_held; }
int tex_lock_unless_held(void) {
    if (tex_lock_held) return 0;
    tex_lock();
    return 1;
}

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
/* A Bink-style video plane: a CPU-written single-subresource R8 2D texture,
 * rewritten every frame. memory.c gives it a committed image, never a
 * reserved one: a reserved plane whose tile pool the VRAM admission gate
 * refuses stays unbacked and samples zero, and zero Y/U/V renders as solid
 * green (G = 135). With a warm pipeline store the driver's pipeline memory
 * takes about 2.5 GiB of the VRAM budget during the intro, so the gate
 * refused every pool and the whole intro video was green. */
BOOL tex_video_plane_desc(const D3D12_RESOURCE_DESC *desc) {
    return desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc->MipLevels == 1 &&
           desc->DepthOrArraySize == 1 &&
           (desc->Format == DXGI_FORMAT_R8_UNORM || desc->Format == DXGI_FORMAT_R8_TYPELESS) &&
           !(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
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

static uint64_t rz_gate_hits, rz_deferred_units, rz_deferred_tiles, rz_gate_over, rz_gate_over_tiles;
static int rz_gate_pct(void) {
    static int v = -1;
    if (v < 0) v = env_int("VISPOT_TEX_VRAM_GATE_PCT", 90); /* 0: no gate */
    return v;
}
/* past_gate: the texture is used by the submission being made and eviction
 * found no more room; reading unbacked tiles (zero) would corrupt the frame. */
static BOOL rz_alloc_tiles(ID3D12Device *dev, UINT tiles, UINT *pool, UINT *first, BOOL past_gate) {
    for (UINT i = 0; i < rz_npools; i++) {
        if (!rz_pools[i].heap || rz_pools[i].tiles - rz_pools[i].used < tiles) continue;
        uint32_t f = rz_pool_alloc(&rz_pools[i], tiles);
        if (f != UINT32_MAX) { *pool = i; *first = f; rz_pool_empty[i] = 0; return TRUE; }
    }
    UINT slot = 0;
    while (slot < rz_npools && rz_pools[slot].heap) slot++;
    if (slot == RZ_MAX_POOLS) return FALSE;
    UINT size = tiles > RZ_POOL_TILES ? tiles : RZ_POOL_TILES;
    /* Admission gate: never create a pool past the line. The NVIDIA Linux
     * driver does not page device memory out gracefully: allocations past
     * VRAM land in pinned system memory and then fail. Counts real device
     * allocations (VRAM plus what already spilled), never free tiles.
     * The gate only orders the work: a texture the frame uses that is refused
     * here first gets room from eviction, then a pool past the line
     * (rz_bind_units with past_gate), never left reading zeros. */
    uint64_t demand, budget;
    BOOL over = rz_gate_pct() && mem_device_demand(&demand, &budget) &&
                demand + (uint64_t)size * RZ_TILE > budget / 100 * rz_gate_pct();
    if (over && !past_gate) {
        ++rz_gate_hits;
        return FALSE;
    }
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
    mem_ledger_add(heap, MEM_TILE_POOL, hd.SizeInBytes);
    if (over) {
        static volatile LONG past;
        ++rz_gate_over;
        rz_gate_over_tiles += size;
        VS_LOG_ONCE_PER_POW2(past, "d3d12_xs: residency: tile pool of %u tiles past the VRAM admission gate for a "
                             "texture in use (demand %llu of budget %llu MiB, gate %d%%; nothing left to evict)",
                             size, (unsigned long long)(demand >> 20), (unsigned long long)(budget >> 20),
                             rz_gate_pct());
    }
    if (slot == rz_npools) rz_npools++;
    rz_pool_empty[slot] = 0;
    *pool = slot;
    *first = rz_pool_alloc(&rz_pools[slot], tiles);
    return TRUE;
}

static void rz_free_run(UINT pool, UINT first, UINT n) {
    rz_pool *p = &rz_pools[pool];
    rz_pool_release(p, first, n);
    rz_resident_tiles -= n;
    if (!p->used) rz_pool_empty[pool] = bind_value; /* every bind naming it is signaled by then */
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

/* ---- Residency units ------------------------------------------------------
 * A reserved texture is backed per unit (each standard mip of each slice, plus
 * the packed mip tail), and only for units whose title span has committed
 * pages: the title streams textures by mapping physical pages under their
 * mips over time, and a mip with no title pages has no content on the
 * console either. Unbound tiles read as zero (residencyNonResidentStrict).
 * Units are bound before the first submission after their pages appear
 * (xmem's map-change log, or a staggered re-check for private memory), and
 * released once the title unmaps their pages and every submission that ran
 * before has completed. GPU-written and copy-reached textures are backed in
 * full. VISPOT_TEX_PARTIAL=0 backs every reachable texture in full. */
static int rz_partial_on(void) {
    static int on = -1;
    if (on < 0) on = env_int("VISPOT_TEX_PARTIAL", 1) != 0;
    return on;
}
static uint64_t rz_unit_binds, rz_unit_releases;
struct rc_rec;
static void rc_restore(struct rc_rec *r, int why, uintptr_t written);
#define RC_WHY_EVICT 6 /* (enum below) */
static BOOL rz_index_stale = TRUE;
static BOOL rz_unit_bound(const placed_texture *t, UINT i) {
    return t->sub[i].rz_packed ? t->sub[t->packed_owner].rz_bound : t->sub[i].rz_bound;
}
/* Query xmem's placeholder/view bookkeeping before asking Wine to inspect
 * its process-wide virtual memory map. */
static uintptr_t backing_span_end(uintptr_t va, uintptr_t end, BOOL *mapped) {
    typedef uint64_t (WINAPI *backing_span_fn)(const void *, BOOL *);
    static PVOID volatile cached;
    backing_span_fn span = (void *)InterlockedCompareExchangePointer(&cached, NULL, NULL);
    if (!span) {
        HMODULE xmem = GetModuleHandleA("xmem.dll");
        if (xmem) {
            span = (void *)GetProcAddress(xmem, "VispotXMemBackingSpan");
            if (span) InterlockedCompareExchangePointer(&cached, (void *)span, NULL);
        }
    }
    uint64_t bytes = span ? span((const void *)va, mapped) : 0;
    if (bytes) return va + (bytes < end - va ? bytes : end - va);
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)va, &mbi, sizeof mbi)) return va;
    uintptr_t hi = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    *mapped = mbi.State == MEM_COMMIT;
    return hi < end ? hi : end;
}

/* Bytes of [va, va + size) backed by committed title pages (any protection:
 * reclaimed pages are PAGE_NOACCESS but still the texture's memory). */
static uint64_t committed_bytes(uintptr_t va, uint64_t size) {
    uint64_t n = 0;
    uintptr_t a = va, end = va + size;
    while (a < end) {
        BOOL committed;
        uintptr_t hi = backing_span_end(a, end, &committed);
        if (hi <= a) break;
        if (committed) n += hi - a;
        a = hi;
    }
    return n;
}
static BOOL range_has_backing(uintptr_t va, uint64_t size) {
    uintptr_t end = va + size;
    while (va < end) {
        BOOL committed;
        uintptr_t next = backing_span_end(va, end, &committed);
        if (next <= va) break;
        if (committed) return TRUE;
        va = next;
    }
    return FALSE;
}

/* Title span of unit i (i is a unit: rz_tiles != 0). */
static BOOL rz_unit_mapped(const placed_texture *t, UINT i) {
    if (t->sub[i].rz_super) return FALSE;
    if (!t->sub[i].rz_packed) return range_has_backing(t->va + t->sub[i].offset, t->sub[i].size);
    for (UINT k = i; k < t->count; k++)
        if (t->sub[k].rz_packed && range_has_backing(t->va + t->sub[k].offset, t->sub[k].size)) return TRUE;
    return FALSE;
}

static BOOL bytes_are_zero(const void *data, size_t size) {
    const BYTE *p = data;
    uint64_t nonzero = 0;
    while (size >= sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, p, sizeof word);
        nonzero |= word;
        p += sizeof word;
        size -= sizeof word;
    }
    while (size--) nonzero |= *p++;
    return !nonzero;
}

/* All-zero title bytes in [va, va + size) (unmapped ranges count as zero):
 * such a unit needs no tiles, unbound tiles read as zero. Exact. */
static uint64_t rz_zero_checks, rz_zero_bytes_read, rz_zero_skips;
static BOOL range_is_zero(uintptr_t va, uint64_t size, BOOL *mapped) {
    static uint64_t buf[16384]; /* 128 KiB; caller holds upload_lock */
    uintptr_t a = va, end = va + size;
    while (a < end) {
        BOOL committed;
        uintptr_t hi = backing_span_end(a, end, &committed);
        if (hi <= a) return FALSE;
        if (committed) {
            *mapped = TRUE;
            for (uintptr_t p = a; p < hi;) {
                SIZE_T n = hi - p < sizeof buf ? hi - p : sizeof buf;
                if (!ReadProcessMemory(GetCurrentProcess(), (void *)p, buf, n, NULL)) return FALSE;
                rz_zero_bytes_read += n;
                if (!bytes_are_zero(buf, n)) return FALSE;
                p += n;
            }
        }
        a = hi;
    }
    return TRUE;
}
static BOOL rz_zero_backing_on(void) {
    static int on = -1;
    if (on < 0) on = env_int("VISPOT_TEX_ZERO_UNBACKED", 1) != 0;
    return on;
}
/* A unit is backed when its title span has committed pages, no newer
 * texture occupies them, and its bytes are not all zero. */
static BOOL rz_unit_wanted(const placed_texture *t, UINT i) {
    if (t->sub[i].rz_super) return FALSE;
    if (!rz_zero_backing_on()) return rz_unit_mapped(t, i);
    /* The zero scan already walks the mapped ranges. Avoid a second
     * VirtualQuery walk per mip on the submission thread. */
    BOOL mapped = FALSE;
    for (UINT k = i; k < t->count; k++) {
        if (k != i && !(t->sub[i].rz_packed && t->sub[k].rz_packed)) continue;
        if (!range_is_zero(t->va + t->sub[k].offset, t->sub[k].size, &mapped)) {
            if (!mapped && !rz_unit_mapped(t, i)) return FALSE;
            ++rz_zero_checks;
            return TRUE;
        }
        if (!t->sub[i].rz_packed) break;
    }
    if (mapped) {
        ++rz_zero_checks;
        ++rz_zero_skips;
    }
    return FALSE;
}
static void rz_mark_unit_dirty(placed_texture *t, UINT i) {
    for (UINT k = 0; k < t->count; k++)
        if (k == i || (t->sub[i].rz_packed && t->sub[k].rz_packed)) {
            t->sub[k].dirty = t->sub[k].force = TRUE;
            t->sub[k].digest = t->sub[k].content_digest = 0;
        }
}
static void rz_update_state(placed_texture *t) {
    t->resident = t->tiles_bound != 0;
    t->rz_full = t->tiles_bound == t->tiles;
}

/* Binds t's unbound units (all of them, or those with title pages) on the
 * upload queue and marks them for a full upload from title memory. Returns
 * the units bound, -1 if tiles ran out. Caller holds upload_lock. */
static uint64_t rz_want_tiles; /* deferred by the gate: eviction pressure for the next pass */
static int rz_bind_units(placed_texture *t, BOOL all, BOOL past_gate) {
    if (FAILED(rz_queues(t->device))) return -1;
    int bound = 0, deferred = 0;
    for (UINT i = 0; i < t->count; i++) {
        texture_subresource *u = &t->sub[i];
        if (!u->rz_tiles || u->rz_bound) continue;
        if (!all && !rz_unit_wanted(t, i)) continue;
        /* A pending unbind of t is earlier on the same queue: the bind follows it. */
        UINT pool, first;
        if (!rz_alloc_tiles(t->device, u->rz_tiles, &pool, &first, past_gate)) {
            if (past_gate) { /* no pool at all: the heap failed or every pool slot is taken */
                static volatile LONG failed;
                D3D12_RESOURCE_DESC d = ID3D12Resource_GetDesc(t->image);
                ++rz_bind_failures;
                VS_LOG_ONCE_PER_POW2(failed, "d3d12_xs: residency: texture in use left unbacked (%u tiles of unit "
                                     "%u, %ux%u fmt %u): no tile pool could be created", u->rz_tiles, i,
                                     (UINT)d.Width, d.Height, d.Format);
            } else {
                ++rz_deferred_units;
                rz_deferred_tiles += u->rz_tiles;
            }
            rz_want_tiles += u->rz_tiles;
            deferred++;
            continue; /* after eviction, past the gate in the same submission (else retried next one) */
        }
        D3D12_TILED_RESOURCE_COORDINATE at = {.Subresource = i};
        D3D12_TILE_REGION_SIZE size = {.NumTiles = u->rz_tiles};
        D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NONE;
        UINT count = u->rz_tiles;
        ID3D12CommandQueue_UpdateTileMappings(upload_queue, t->image, 1, &at, &size,
                                              (ID3D12Heap *)rz_pools[pool].heap, 1, &flag, &first, &count,
                                              D3D12_TILE_MAPPING_FLAG_NONE);
        u->rz_pool = pool;
        u->rz_first = first;
        u->rz_bound = TRUE;
        u->rz_gone = 0;
        u->rz_zero = FALSE;
        t->tiles_bound += u->rz_tiles;
        rz_resident_tiles += u->rz_tiles;
        rz_mark_unit_dirty(t, i);
        ++rz_unit_binds;
        ++bound;
    }
    if (bound && !t->resident) ++rz_binds;
    rz_update_state(t);
    if (deferred) t->rz_recheck = TRUE;
    return deferred && !bound ? -1 : bound;
}

/* Unbinds unit i on the upload queue; its tiles are free at once (any later
 * bind reusing them is later on the same queue). The caller checked that no
 * submission still in flight can read it, and signals bind_fence after.
 * Caller holds upload_lock. */
static void rz_unbind_unit(placed_texture *t, UINT i) {
    texture_subresource *u = &t->sub[i];
    if (!u->rz_bound) return;
    D3D12_TILED_RESOURCE_COORDINATE at = {.Subresource = i};
    D3D12_TILE_REGION_SIZE size = {.NumTiles = u->rz_tiles};
    D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
    UINT count = u->rz_tiles;
    ID3D12CommandQueue_UpdateTileMappings(upload_queue, t->image, 1, &at, &size, NULL, 1, &flag, NULL, &count,
                                          D3D12_TILE_MAPPING_FLAG_NONE);
    if (!t->unbind_value) { /* keep the image alive until the queue has run the unbind */
        ID3D12Resource_AddRef(t->image);
        ++t->stage_refs;
    }
    t->unbind_value = bind_value + 1; /* the caller signals it */
    u->rz_bound = FALSE;
    if (u->rz_gone) { u->rz_gone = 0; t->rz_gone_n--; }
    t->tiles_bound -= u->rz_tiles;
    rz_free_run(u->rz_pool, u->rz_first, u->rz_tiles);
    rz_update_state(t);
}

/* Unbinds all of t (eviction): every title submission that could reach t has
 * completed. Caller holds upload_lock and signals bind_fence. */
static void rz_unbind(placed_texture *t) {
    for (UINT i = 0; i < t->count; i++)
        if (t->sub[i].rz_tiles) rz_unbind_unit(t, i);
    t->rz_checked = 0;
    ++rz_evictions;
}


/* Texture ranges sorted by VA. The running maximum end lets an overlap
 * query skip the entire prefix that ends before the change. */
static struct rz_index_entry {
    placed_texture *texture;
    uintptr_t max_end;
} *rz_index;
static size_t rz_index_n, rz_index_cap;

static int rz_by_va(const void *a, const void *b) {
    uintptr_t x = ((const struct rz_index_entry *)a)->texture->va;
    uintptr_t y = ((const struct rz_index_entry *)b)->texture->va;
    return x < y ? -1 : x > y;
}
static BOOL rz_index_build(void) {
    size_t n = 0;
    for (placed_texture *t = textures; t; t = t->next) ++n;
    if (n > rz_index_cap) {
        size_t cap = n * 2 + 1024;
        struct rz_index_entry *next = resize(rz_index, cap * sizeof *next);
        if (!next) return FALSE;
        rz_index = next;
        rz_index_cap = cap;
    }
    rz_index_n = 0;
    for (placed_texture *t = textures; t; t = t->next)
        rz_index[rz_index_n++] = (struct rz_index_entry){.texture = t};
    if (rz_index_n > 1) qsort(rz_index, rz_index_n, sizeof *rz_index, rz_by_va);
    uintptr_t max_end = 0;
    for (size_t i = 0; i < rz_index_n; ++i) {
        const placed_texture *t = rz_index[i].texture;
        const uintptr_t end = t->va + t->size;
        if (end > max_end) max_end = end;
        rz_index[i].max_end = max_end;
    }
    rz_index_stale = FALSE;
    return TRUE;
}
static size_t rz_index_first(uintptr_t lo) {
    size_t a = 0, b = rz_index_n;
    while (a < b) {
        size_t m = a + (b - a) / 2;
        if (rz_index[m].max_end <= lo) a = m + 1; else b = m;
    }
    return a;
}
static void rz_mark_range(uintptr_t lo, uint64_t len) {
    uintptr_t hi = lo + len;
    for (size_t a = rz_index_first(lo); a < rz_index_n && rz_index[a].texture->va < hi; a++) {
        placed_texture *t = rz_index[a].texture;
        if (t->reserved && t->va + t->size > lo) t->rz_recheck = t->rz_gone_check = TRUE;
    }
}
typedef SIZE_T (WINAPI *xm_changes_fn)(uint64_t *, uintptr_t *, uint64_t *, SIZE_T);
static uint64_t rz_changes_seen, rz_change_ranges, rz_change_overflows;
/* Marks reserved textures over title pages xmem mapped or unmapped since the
 * last call. Caller holds upload_lock (xmem's lock is taken inside). */
static void rz_drain_changes(void) {
    static xm_changes_fn changes;
    static int loaded;
    if (!loaded) {
        HMODULE x = GetModuleHandleA("xmem.dll");
        changes = x ? (xm_changes_fn)(void *)GetProcAddress(x, "VispotXMemMapChanges") : NULL;
        loaded = 1;
    }
    if (!changes) return;
    uintptr_t va[512];
    uint64_t len[512];
    for (int rounds = 0; rounds < 64; rounds++) {
        SIZE_T n = changes(&rz_changes_seen, va, len, 512);
        if (!n) break;
        if (n == (SIZE_T)-1 || (rz_index_stale && !rz_index_build())) {
            ++rz_change_overflows;
            for (placed_texture *t = textures; t; t = t->next)
                if (t->reserved) t->rz_recheck = t->rz_gone_check = TRUE;
            break;
        }
        rz_change_ranges += n;
        for (SIZE_T i = 0; i < n; i++) rz_mark_range(va[i], len[i]);
        if (n < 512) break;
    }
}
/* ---- Superseded units ------------------------------------------------------
 * The title recycles texture memory without releasing the older resource: it
 * places a new texture over pages an older live texture spans, and streams
 * the new texture's bytes into them. On the console, those bytes are the new
 * texture's; the older texture has no content of its own there any more. Its
 * units over such pages (committed, overlapped by a newer placement) are
 * therefore released like unmapped ones and not bound again, while the newer
 * texture is backed normally. An identical re-placement (same VA, same
 * description) is counted separately. VISPOT_TEX_SUPERSEDE=0 keeps them. */
static int rz_supersede_on(void) {
    static int on = -1;
    if (on < 0) on = env_int("VISPOT_TEX_SUPERSEDE", 1) != 0;
    return on;
}
static placed_texture *rz_new_list;
static uint64_t rz_place_seq, rz_super_units, rz_super_tiles, rz_super_same;
static void rz_supersede_pass(void) {
    if (!rz_new_list) return;
    if (rz_index_stale && !rz_index_build()) return;
    placed_texture *n = rz_new_list;
    rz_new_list = NULL;
    for (; n; n = n->next_new) {
        uintptr_t lo = n->va, hi = n->va + n->size;
        for (size_t a = rz_index_first(lo); a < rz_index_n && rz_index[a].texture->va < hi; a++) {
            placed_texture *o = rz_index[a].texture;
            if (!o->reserved || o == n || o->placed_seq >= n->placed_seq || o->va + o->size <= lo || o->pinned)
                continue;
            if (o->va == n->va && !memcmp(&o->title_desc, &n->title_desc, sizeof o->title_desc)) ++rz_super_same;
            for (UINT i = 0; i < o->count; i++) {
                texture_subresource *u = &o->sub[i];
                if (!u->rz_tiles || u->rz_super) continue;
                /* Overlap of the unit's span(s) with the new texture, on committed pages. */
                BOOL hit = FALSE;
                for (UINT k = i; k < o->count && !hit; k++) {
                    if (k != i && !(u->rz_packed && o->sub[k].rz_packed)) continue;
                    uintptr_t ulo = o->va + o->sub[k].offset, uhi = ulo + o->sub[k].size;
                    uintptr_t x = ulo > lo ? ulo : lo, y = uhi < hi ? uhi : hi;
                    hit = x < y && range_has_backing(x, y - x);
                    if (!u->rz_packed) break;
                }
                if (!hit) continue;
                static volatile LONG logged;
                LONG k = InterlockedIncrement(&logged);
                if (k <= 64 || vs_should_log(k))
                    vs_log("d3d12_xs: residency: supersede #%ld: unit %u of %llux%u mips %u fmt %d va %#llx+%#llx "
                           "(slot refs %ld, resident %d) under newer %llux%u mips %u fmt %d va %#llx+%#llx (%s)", k, i,
                           (unsigned long long)o->title_desc.Width, o->title_desc.Height, o->title_desc.MipLevels,
                           o->title_desc.Format, (unsigned long long)o->va, (unsigned long long)o->size,
                           (long)o->slot_refs, o->resident, (unsigned long long)n->title_desc.Width,
                           n->title_desc.Height, n->title_desc.MipLevels, n->title_desc.Format,
                           (unsigned long long)n->va, (unsigned long long)n->size,
                           n->reserved ? "reserved" : "committed");
                u->rz_super = TRUE;
                ++rz_super_units;
                rz_super_tiles += u->rz_tiles;
                o->rz_gone_check = TRUE;
            }
        }
    }
}

/* Staggered fallback re-check (private title memory has no change log). */
static BOOL rz_stagger_due(const placed_texture *t) {
    static int every = -1;
    if (every < 0) {
        every = env_int("VISPOT_TEX_RECHECK_EVERY", 256);
        if (every < 1) every = 1;
    }
    uint64_t key = ((uint64_t)(uintptr_t)t >> 4) * UINT64_C(0x9E3779B97F4A7C15);
    return (uint32_t)((key >> 32) + rz_epoch) % (uint32_t)every == 0;
}
/* Bound units whose title pages are gone: noted at the epoch they are first
 * seen, released once every submission up to that epoch has completed (the
 * title unmaps pages only after its GPU work on them; later submissions do
 * not read them). GPU-written textures keep their units. */
static BOOL rz_release_gone(placed_texture *t, uint64_t safe) {
    BOOL any = FALSE;
    if (t->pinned) return FALSE;
    BOOL check = t->rz_gone_check || rz_stagger_due(t);
    t->rz_gone_check = FALSE;
    for (UINT i = 0; i < t->count; i++) {
        texture_subresource *u = &t->sub[i];
        if (!u->rz_tiles || !u->rz_bound) continue;
        if (check || u->rz_zero) {
            BOOL mapped = rz_unit_mapped(t, i) && !u->rz_zero;
            if (mapped && u->rz_gone) { u->rz_gone = 0; t->rz_gone_n--; }
            else if (!mapped && !u->rz_gone) { u->rz_gone = rz_epoch; t->rz_gone_n++; }
        }
        if (u->rz_gone && u->rz_gone <= safe) {
            if (t->rc) rc_restore(t->rc, RC_WHY_EVICT, 0); /* title bytes back first */
            rz_unbind_unit(t, i);
            ++rz_unit_releases;
            t->rz_checked = 0; /* re-check binding the next time it is reached */
            any = TRUE;
        }
    }
    return any;
}

/* Tests and diagnostics: residency state of a texture (-1 not reserved,
 * 0 unbacked, 1 backed, at least partly) and counters {binds, evictions,
 * resident tiles, its bound tiles, its tiles} (5 entries). */
__declspec(dllexport) int WINAPI VispotTextureResidency(void *res, uint64_t *counters) {
    tex_lock();
    placed_texture *t = tracked(res);
    int state = t && t->reserved ? !!t->resident : -1;
    if (counters) {
        counters[0] = rz_binds;
        counters[1] = rz_evictions;
        counters[2] = rz_resident_tiles;
        counters[3] = t && t->reserved ? t->tiles_bound : 0;
        counters[4] = t && t->reserved ? t->tiles : 0;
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
    if ((rz_epoch - checked < 16 && !rz_want_tiles) || !rz_resident_tiles) return;
    checked = rz_epoch;
    static int after = -1;
    if (after < 0) after = env_int("VISPOT_TEX_EVICT_AFTER", 120);
    uint64_t usage = 0, budget = 0, over = 0;
    uint64_t headroom = (uint64_t)env_int("VISPOT_TEX_VRAM_HEADROOM_MIB", 512) << 20;
    if (mem_device_demand(&usage, &budget) && budget && usage + headroom > budget)
        over = (usage + headroom - budget + RZ_TILE - 1) / RZ_TILE;
    if (rz_want_tiles > over) over = rz_want_tiles; /* the gate deferred binds: make room */
    rz_want_tiles = 0;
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
                e[k++] = (rz_entry){.last_used = t->last_reach, .tiles = t->tiles_bound, .resident = 1,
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
                for (uint32_t i = 0; i < k; i++) resident += who[i]->resident ? who[i]->tiles_bound : 0;
                target = resident > over ? resident - over : 0;
            }
            uint64_t resident = 0;
            for (uint32_t i = 0; i < k; i++) {
                e[i].resident = who[i]->resident;
                e[i].tiles = who[i]->tiles_bound;
                resident += e[i].resident ? e[i].tiles : 0;
            }
            rz_choose_evictions(e, k, resident, target, rz_epoch, pass == 0 ? (uint64_t)after : 8);
            for (uint32_t i = 0; i < k; i++)
                if (e[i].evict) {
                    if (who[i]->rc) rc_restore(who[i]->rc, RC_WHY_EVICT, 0); /* title bytes back first */
                    rz_unbind(who[i]);
                    any = TRUE;
                }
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
    t->video_plane = t->scan_unwatched && count == 1 && tex_video_plane_desc(desc);
    if (reserved) {
        UINT tiles = 0, nsub = count;
        D3D12_PACKED_MIP_INFO packed = {0};
        D3D12_SUBRESOURCE_TILING *tl = HeapAlloc(GetProcessHeap(), 0, count * sizeof *tl);
        if (!tl) { hr = E_OUTOFMEMORY; goto fail; }
        ID3D12Device_GetResourceTiling(dev, res, &tiles, &packed, NULL, &nsub, 0, tl);
        uint64_t sum = 0;
        t->packed_owner = UINT_MAX;
        for (UINT i = 0; i < count && nsub == count; i++) {
            texture_subresource *sub = &t->sub[i];
            if (tl[i].StartTileIndexInOverallResource == D3D12_PACKED_TILE) {
                sub->rz_packed = TRUE;
                if (t->packed_owner == UINT_MAX) {
                    t->packed_owner = i;
                    sub->rz_start = packed.StartTileIndexInOverallResource;
                    sub->rz_tiles = packed.NumTilesForPackedMips;
                }
            } else {
                sub->rz_start = tl[i].StartTileIndexInOverallResource;
                sub->rz_tiles = tl[i].WidthInTiles * tl[i].HeightInTiles * tl[i].DepthInTiles;
            }
            sum += sub->rz_tiles;
        }
        HeapFree(GetProcessHeap(), 0, tl);
        if (!tiles || t->gpu_target || nsub != count || sum != tiles ||
            (t->packed_owner != UINT_MAX && !t->sub[t->packed_owner].rz_tiles)) {
            static volatile LONG odd;
            if (tiles && !t->gpu_target)
                VS_LOG_ONCE_PER_POW2(odd, "d3d12_xs: residency: unexpected tiling (%u tiles, units sum %llu, %u of %u "
                                     "subresources): committed", tiles, (unsigned long long)sum, nsub, count);
            hr = E_INVALIDARG;
            goto fail;
        }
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
    /* A placement over reclaimed title pages: they hold the truth again first. */
    tex_reclaim_restore_range((const void *)(uintptr_t)va, size);
    t->watch = watch_for(va, size);
    /* On a new placement, pages might have been reset by another texture in
     * the region. Inspect this range once even when the watch has no hits. */
    t->initial = t->scan_unwatched;
    t->next = textures;
    textures = t;
    rz_index_stale = TRUE;
    t->placed_seq = ++rz_place_seq;
    t->title_desc = *desc;
    if (tex_residency_on() && rz_supersede_on() && !t->gpu_target) {
        t->next_new = rz_new_list;
        rz_new_list = t;
    }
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
    rz_index_stale = TRUE;
    InterlockedIncrement64(&released_textures);
    for (placed_texture **nl = &rz_new_list; *nl; nl = &(*nl)->next_new)
        if (*nl == t) { *nl = t->next_new; break; }
    if (t->reserved) {
        AcquireSRWLockExclusive(&rz_lock);
        pmap_del(t);
        by_serial[t->serial] = NULL;
        ReleaseSRWLockExclusive(&rz_lock);
        /* The image is gone with its last reference: its tiles are free once
         * nothing that ran before can still use them. */
        for (UINT i = 0; i < t->count; i++) /* (a pending unbind holds a reference: never pending here) */
            if (t->sub[i].rz_bound) rz_free_run(t->sub[i].rz_pool, t->sub[i].rz_first, t->sub[i].rz_tiles);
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
static BOOL notify_from_storage; /* io_drain: the writes are XCRDAPI's (upload_lock) */
static void notify_write(const void *address, uint64_t size, const VispotXGComputer *computer, UINT index) {
    uintptr_t begin = (uintptr_t)address;
    if (!size || size > UINTPTR_MAX - begin) return;
    uintptr_t end = begin + size;
    /* XCRDAPI completions arrive in batches that share this index. Direct
     * writes can interleave with placement and would rebuild it too often. */
    const BOOL indexed = notify_from_storage && !rz_index_stale;
    size_t at = indexed ? rz_index_first(begin) : 0;
    for (placed_texture *t = indexed ? (at < rz_index_n ? rz_index[at].texture : NULL) : textures;
         t; t = indexed ? (++at < rz_index_n ? rz_index[at].texture : NULL) : t->next) {
        if (indexed && t->va >= end) break;
        if (t->inactive || begin >= t->va + t->size || end <= t->va) continue;
        t->last_change = submissions;
        if (notify_from_storage) t->storage_since_upload = TRUE;
        if (t->reserved) t->rz_recheck = TRUE; /* unbound (zero) units may have content now */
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

/* Storage writes (XCRDAPI) are tracked under io_lock, the innermost lock:
 * XCRDAPI publishes paged writes from inside xmem's page callback, which holds
 * xmem's lock, while tex_lock holders call into xmem (reclaim guards).
 * Completed writes are marked dirty at the next submission (io_drain), before
 * anything inspects the textures, as before. */
static SRWLOCK io_lock = SRWLOCK_INIT;
static struct io_range { uintptr_t address; uint64_t size; } *io_done;
static size_t io_ndone, io_cap;
void tex_reclaim_restore_range(const void *address, uint64_t size);

__declspec(dllexport) void WINAPI VispotTextureStorageWrite(vs_texture_io *write, UINT event) {
    /* Reclaimed title pages are restored before the write (outside xmem's
     * page callback; inside it, xmem restored them already). */
    if (event == VS_TEXTURE_IO_BEGIN) tex_reclaim_restore_range(write->address, write->size);
    AcquireSRWLockExclusive(&io_lock);
    if (event == VS_TEXTURE_IO_BEGIN) {
        write->next = storage_writes;
        storage_writes = write;
    } else {
        vs_texture_io **link = &storage_writes;
        while (*link && *link != write) link = &(*link)->next;
        if (*link) *link = write->next;
        if (event == VS_TEXTURE_IO_COMPLETE) {
            if (io_ndone == io_cap) {
                size_t cap = io_cap ? io_cap * 2 : 256;
                struct io_range *next = resize(io_done, cap * sizeof *next);
                if (next) io_done = next, io_cap = cap;
            }
            if (io_ndone < io_cap) io_done[io_ndone++] = (struct io_range){(uintptr_t)write->address, write->size};
            else {
                static volatile LONG lost;
                VS_LOG_ONCE_PER_POW2(lost, "d3d12_xs: storage write completion not recorded (out of memory)");
            }
        }
    }
    ReleaseSRWLockExclusive(&io_lock);
}

/* Caller holds upload_lock. */
static void io_drain(void) {
    if (!io_ndone) return;
    AcquireSRWLockExclusive(&io_lock);
    size_t n = io_ndone;
    struct io_range local[64], *v = n <= 64 ? local : HeapAlloc(GetProcessHeap(), 0, n * sizeof *v);
    if (v) {
        memcpy(v, io_done, n * sizeof *v);
        io_ndone = 0;
    }
    ReleaseSRWLockExclusive(&io_lock);
    if (!v) return;
    if (n && rz_index_stale) rz_index_build();
    notify_from_storage = TRUE;
    for (size_t i = 0; i < n; i++) notify_write((const void *)v[i].address, v[i].size, NULL, 0);
    notify_from_storage = FALSE;
    if (v != local) HeapFree(GetProcessHeap(), 0, v);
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

static volatile LONG rc_live;
/* A texture whose title span is only partly mapped (the title streams mips
 * by mapping their pages over time): committed ranges are read, the rest
 * reads as zero, as unbacked tiles do. Fails if a committed range cannot be
 * read. */
static uint64_t partial_snapshots;
static BOOL snapshot_committed(uintptr_t va, BYTE *dst, uint64_t size) {
    uintptr_t end = va + size;
    while (va < end) {
        BOOL committed;
        uintptr_t hi = backing_span_end(va, end, &committed);
        if (hi <= va) return FALSE;
        SIZE_T bytes = hi - va;
        if (!committed) memset(dst, 0, bytes);
        else if (!ReadProcessMemory(GetCurrentProcess(), (void *)va, dst, bytes, NULL)) return FALSE;
        dst += bytes;
        va = hi;
    }
    ++partial_snapshots;
    return TRUE;
}
static BOOL snapshot_range(uintptr_t va, BYTE *dst, uint64_t size) {
    if (ReadProcessMemory(GetCurrentProcess(), (void *)va, dst, size, NULL)) return TRUE;
    if (rc_live) {
        tex_reclaim_restore_range((const void *)va, size);
        if (ReadProcessMemory(GetCurrentProcess(), (void *)va, dst, size, NULL)) return TRUE;
    }
    return snapshot_committed(va, dst, size);
}
static BOOL snapshot_texture(const placed_texture *t) {
    if (t->size > snapshot_size) {
        BYTE *next = resize(snapshot, t->size);
        if (!next) return FALSE;
        snapshot = next;
        snapshot_size = t->size;
    }
    /* Partly backed reserved texture: only its bound units are uploaded. */
    if (t->reserved && !t->rz_full) {
        memset(snapshot, 0, t->size);
        for (UINT i = 0; i < t->count; i++) {
            if (!rz_unit_bound(t, i)) continue;
            if (i && t->sub[i].offset == t->sub[i - 1].offset && t->sub[i].size == t->sub[i - 1].size) continue;
            if (!snapshot_range(t->va + t->sub[i].offset, snapshot + t->sub[i].offset, t->sub[i].size))
                return FALSE;
            read_bytes += t->sub[i].size;
        }
        return TRUE;
    }
    if (!ReadProcessMemory(GetCurrentProcess(), (void *)t->va, snapshot, t->size, NULL)) {
        /* Reclaimed title pages (of another texture) are inaccessible:
         * restore them and read again. */
        if (rc_live) tex_reclaim_restore_range((const void *)t->va, t->size);
        if ((!rc_live || !ReadProcessMemory(GetCurrentProcess(), (void *)t->va, snapshot, t->size, NULL)) &&
            !snapshot_committed(t->va, snapshot, t->size))
            return FALSE;
    }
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
static BOOL inspect_subresource(const placed_texture *t, const texture_subresource *sub,
                                BOOL scan_texture, BOOL has_watch) {
    return scan_texture || sub->dirty ||
           (has_watch && watch_hit(t->watch, t->va + sub->offset, sub->size));
}

/* An unbound unit of t may have been written since the last submission: a
 * write-watch hit on it, or (unwatched memory) its due scan, which is every
 * submission for video planes. Unbound units are skipped by stage_texture, so
 * without this check a unit left unbacked because its bytes were all zero
 * (zero-content residency) only saw later plain CPU stores at the staggered
 * re-check, VISPOT_TEX_RECHECK_EVERY (256) submissions later. Meanwhile it read
 * as zero: a Bink chroma plane read as 0 instead of 128 turned the intro green
 * (R and B lost, G + 135). */
static BOOL rz_unbound_written(const placed_texture *t) {
    const watch_region *watch = t->watch && t->watch->valid ? t->watch : NULL;
    if (watch ? !watch->count : !(t->scan_unwatched && scan_due(t))) return FALSE;

    for (UINT i = 0; i < t->count; i++) {
        const texture_subresource *sub = &t->sub[i];
        if ((!sub->rz_tiles && !sub->rz_packed) || rz_unit_bound(t, i)) continue;
        if (!watch || watch_hit(watch, t->va + sub->offset, sub->size)) return TRUE;
    }
    return FALSE;
}

static BOOL storage_overlaps(const placed_texture *t) {
    BOOL hit = FALSE;
    AcquireSRWLockShared(&io_lock);
    for (const vs_texture_io *write = storage_writes; write && !hit; write = write->next) {
        uintptr_t begin = (uintptr_t)write->address;
        if (write->size <= UINTPTR_MAX - begin && begin < t->va + t->size && begin + write->size > t->va)
            hit = TRUE;
    }
    ReleaseSRWLockShared(&io_lock);
    return hit;
}

static uint64_t linear_digest(const struct upload_subresource *job, const BYTE *data) {
    const D3D12_SUBRESOURCE_FOOTPRINT *fp = &job->footprint.Footprint;
    uint64_t hash = 0;
    for (SIZE_T row = 0, count = (SIZE_T)fp->Depth * job->rows; row < count; ++row)
        hash = hash * UINT64_C(1099511628211) ^ digest(data + row * fp->RowPitch, job->row_bytes);
    return hash;
}

static staging *stage_texture(placed_texture *t) {
    const BOOL has_watch = t->watch && t->watch->valid;
    const BOOL scan_texture = t->initial || t->size <= scan_every_limit() ||
                              (t->scan_unwatched && (!has_watch || scan_all()) && scan_due(t));
    UINT first = 0;
    /* Unbound units are refreshed when they acquire backing. Do not read a
     * title texture just because one of those units was selected for a scan. */
    while (first < t->count &&
           ((t->reserved && !rz_unit_bound(t, first)) || !inspect_subresource(t, &t->sub[first], scan_texture, has_watch)))
        ++first;
    if (first == t->count) return NULL;
    if (storage_overlaps(t) || !snapshot_texture(t)) {
        /* A placement can precede the title committing its backing pages.
         * Preserve explicit writes or consumed watch hits for retry. */
        if (has_watch)
            for (UINT i = first; i < t->count; ++i)
                if (watch_hit(t->watch, t->va + t->sub[i].offset, t->sub[i].size)) t->sub[i].dirty = TRUE;
        return NULL;
    }
    staging *stage = NULL;
    UINT64 total = 0;
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(t->image);
    for (UINT i = first; i < t->count; ++i) {
        texture_subresource *sub = &t->sub[i];
        if (t->reserved && !rz_unit_bound(t, i)) continue; /* uploaded in full when bound */
        if (!inspect_subresource(t, sub, scan_texture, has_watch)) continue;
        uint64_t hash = digest(snapshot + sub->offset, sub->size);
        if (t->reserved && sub->rz_tiles && !sub->rz_packed && rz_zero_backing_on()) {
            /* Exact: a bound unit whose bytes are now all zero is released
             * (unbacked tiles read zero); nonzero again clears it. */
            /* Both digest implementations start at zero and preserve zero.
             * A zero digest still needs byte verification before eviction. */
            BOOL zero = !hash && bytes_are_zero(snapshot + sub->offset, sub->size);
            if (zero != sub->rz_zero) {
                sub->rz_zero = zero;
                /* Zero: release it. Nonzero again: cancel a pending release. */
                t->rz_gone_check = TRUE;
            }
        }
        if (!sub->dirty && hash == sub->digest) continue;
        if (t->uploaded && sub->digest && hash != sub->digest) {
            if (t->storage_since_upload) t->changed_storage = TRUE;
            else t->changed_cpu = TRUE;
        }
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
    BYTE *map = NULL;
    HRESULT hr = S_OK;
    uint64_t ring_off = 0;
    const int rr = ring_alloc(t->device, total, &ring_off, &stage->ring_seq);
    if (rr == 0) {
        /* Full: the caller submits what it staged, waits and retries. */
        ring_full_hit = TRUE;
        free_heap(stage);
        return NULL;
    }
    if (rr > 0) {
        stage->buffer = ring.buffer;
        map = ring.map + ring_off;
        for (UINT i = 0; i < stage->count; ++i) stage->sub[i].footprint.Offset += ring_off;
    } else {
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = total,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        hr = ID3D12Device_CreateCommittedResource(t->device, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&stage->buffer);
        if (SUCCEEDED(hr)) mem_ledger_add(stage->buffer, MEM_STAGING, total);
        D3D12_RANGE read = {0, 0};
        if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(stage->buffer, 0, &read, (void **)&map);
    }
    /* Footprint offsets below are relative to the stage; map points at it. */
    const uint64_t base = rr > 0 ? ring_off : 0;
    if (SUCCEEDED(hr)) {
        UINT filled = 0;
        for (UINT i = 0; i < stage->count; ++i) {
            struct upload_subresource *job = &stage->sub[i];
            texture_subresource *sub = &t->sub[job->index];
            UINT64 offset = job->footprint.Offset - base;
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
        if (!stage->ring_seq) ID3D12Resource_Unmap(stage->buffer, 0, NULL);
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
    if (stage->ring_seq) ring_free(stage->ring_seq);
    else if (stage->buffer) ID3D12Resource_Release(stage->buffer);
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

/* Completed batches' fence, allocator and list, reused instead of created on
 * the submit thread (story-loading 12.26). */
#define BATCH_POOL_MAX 16
static SRWLOCK pool_lock = SRWLOCK_INIT;
static upload_batch *batch_pool;
static UINT batch_pool_n;
static uint64_t batch_pool_hits, batch_pool_misses;

static HRESULT record_upload(upload_batch *batch, ID3D12Device *dev, upload_batch *previous) {
    batch->device = dev;
    (void)previous;
    /* One upload queue: binds of reserved images precede their copies. */
    HRESULT hr = rz_queues(dev);
    if (FAILED(hr)) return hr;
    batch->queue = upload_queue;
    ID3D12CommandQueue_AddRef(batch->queue);
    upload_batch *pooled = NULL;
    AcquireSRWLockExclusive(&pool_lock);
    for (upload_batch **link = &batch_pool; *link; link = &(*link)->next)
        if ((*link)->device == dev) {
            pooled = *link;
            *link = pooled->next;
            batch_pool_n--;
            break;
        }
    if (pooled) batch_pool_hits++;
    else batch_pool_misses++;
    ReleaseSRWLockExclusive(&pool_lock);
    if (pooled && SUCCEEDED(ID3D12CommandAllocator_Reset(pooled->allocator)) &&
        SUCCEEDED(ID3D12GraphicsCommandList_Reset(pooled->list, pooled->allocator, NULL))) {
        batch->fence = pooled->fence, batch->allocator = pooled->allocator, batch->list = pooled->list;
        batch->value = pooled->value + 1;
        free_heap(pooled);
    } else {
        if (pooled) {
            ID3D12GraphicsCommandList_Release(pooled->list);
            ID3D12CommandAllocator_Release(pooled->allocator);
            ID3D12Fence_Release(pooled->fence);
            free_heap(pooled);
        }
        batch->value = 1;
        hr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&batch->fence);
        if (FAILED(hr)) return hr;
        hr = ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&batch->allocator);
        if (FAILED(hr)) return hr;
        hr = ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch->allocator, NULL,
                                          &IID_ID3D12GraphicsCommandList, (void **)&batch->list);
        if (FAILED(hr)) return hr;
    }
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
        if (stage->ring_seq) ring_free(stage->ring_seq);
        else ID3D12Resource_Release(stage->buffer);
        mem_release_staged_texture(stage->texture->image);
        free_heap(stage);
    }
}

static void release_batches(upload_batch *batches) {
    while (batches) {
        upload_batch *batch = batches;
        batches = batch->next;
        if (batch->queue) ID3D12CommandQueue_Release(batch->queue);
        release_stages(batch->stages);
        /* A completed, closed batch returns its objects to the pool. */
        if (batch->signaled && batch->list && batch->allocator && batch->fence &&
            ID3D12Fence_GetCompletedValue(batch->fence) >= batch->value) {
            AcquireSRWLockExclusive(&pool_lock);
            const BOOL keep = batch_pool_n < BATCH_POOL_MAX;
            if (keep) {
                batch->stages = NULL, batch->queue = NULL;
                batch->next = batch_pool;
                batch_pool = batch;
                batch_pool_n++;
            }
            ReleaseSRWLockExclusive(&pool_lock);
            if (keep) continue;
        }
        if (batch->list) ID3D12GraphicsCommandList_Release(batch->list);
        if (batch->allocator) ID3D12CommandAllocator_Release(batch->allocator);
        if (batch->fence) ID3D12Fence_Release(batch->fence);
        free_heap(batch);
    }
}

/* Caller holds upload_lock. Drop GPU references after releasing the lock. */
static upload_batch *collect_batches(void) {
    upload_batch *retired = NULL;
    upload_batch **link = &pending;
    while (*link) {
        upload_batch *old = *link;
        if (ID3D12Fence_GetCompletedValue(old->fence) < old->value) {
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
    ring_drop_garbage();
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
    hr = ID3D12CommandQueue_Signal(batch->queue, batch->fence, batch->value);
    /* Keep resources alive if a removed device rejects its signal. */
    batch->next = pending;
    pending = batch;
    if (FAILED(hr)) {
        VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: texture upload fence signal failed %#lx", (unsigned long)hr);
        return prior;
    }
    batch->signaled = TRUE;
    for (staging *s = batch->stages; s; s = s->next)
        if (s->ring_seq) ring_submitted(s->ring_seq, batch->fence, batch->value);
    for (staging *s = batch->stages; s; s = s->next) {
        if (!s->texture->uploaded) {
            ++images;
            s->texture->uploaded = TRUE;
        }
        s->texture->storage_since_upload = FALSE;
        s->texture->last_change = submissions;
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

/* ---- Title-memory reclaim -------------------------------------------------
 * A CPU-sourced texture whose title bytes are uploaded and quiet has two
 * copies: the title pages (the truth) and the backend image. Reclaim frees the
 * title pages' RAM and rebuilds them exactly when anything touches them.
 *
 *  1. Guard: every alias of the texture's title pages becomes read-only
 *     (physical pages: every mapped VA and xmem's chunk view, VispotXMemGuard;
 *     private memory: its one VA). Writes now fault and cancel the reclaim.
 *  2. Verify: the image is read back on the upload queue (after every earlier
 *     upload into it), re-tiled into the title layout (xg_xs
 *     VispotXGRetileSubresource) and compared with the title bytes. The
 *     difference (bytes no subresource covers, e.g. padding) is kept as a
 *     sparse residual; textures whose residual is large are not reclaimed.
 *  3. Discard: the pages become inaccessible and their backing is freed
 *     (physical: madvise MADV_REMOVE on the shmem section via vispot_unix.dll;
 *     private: MEM_RESET).
 *  4. Restore, before anything can observe the pages: read the image back,
 *     re-tile, apply the residual, check the image digest recorded at step 2,
 *     and write the bytes while the title's aliases are still inaccessible
 *     (physical: through the chunk view; private: /proc/self/mem through
 *     vispot_unix.dll); then reopen every alias. Triggers: a CPU access fault
 *     (any thread; vectored handler), xmem remapping/unmapping/freeing/
 *     DirectStorage-writing a guarded page (xmem guard hook), title
 *     VirtualAlloc/VirtualFree/ReadFile/WriteFile on the range (title_hooks.c),
 *     XCRDAPI writes, a GPU import of the range (memory.c), a new texture
 *     placed over it, an image that is about to change (GPU write, dirty
 *     upload, residency unbind, release).
 * Exact by construction: restored bytes = retile(image) XOR residual, where
 * residual = title XOR retile(image) at step 2 and the image cannot change
 * while reclaimed (nothing uploads into it, unbinds it or writes it; the
 * digest check proves it). Excluded: GPU targets, GPU-written (pinned)
 * textures, video planes, unaligned spans, textures overlapping another live
 * texture, and pages imported for the GPU.
 * Opt-in: VISPOT_TEX_RECLAIM=1 (it also needs vispot_unix.dll). Off by default
 * because in story loading it frees ~70 MiB for ~4 ms per present (rc2-rc5,
 * analysis/texture-residency.md); the RAM there is not in uploaded textures. */
typedef struct rc_rec {
    placed_texture *t;
    uint32_t id;
    BOOL physical, discarded, canceled;
    BOOL zero;                   /* the pages were all zero: no image involved, a restore just reopens them */
    uint64_t pages;              /* physical: 64 KiB pages of [t->va, t->va + t->size) */
    uint64_t *pfns;              /* physical: xmem page indices */
    void **views;                /* physical: chunk-view address of each page */
    void *alloc_base;            /* private: AllocationBase when guarded */
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp; /* pending: its readback in the ring */
    UINT *rows;
    uint64_t *row_bytes, total;
    uint64_t digest;             /* of the image's linear rows when verified */
    uint32_t nruns;
    struct rc_run { uint32_t off, len; } *runs;
    BYTE *resid;                 /* nruns runs of residual bytes, back to back */
    uint64_t resid_bytes;
} rc_rec;

#undef RC_WHY_EVICT
enum { RC_WHY_READ, RC_WHY_WRITE, RC_WHY_XMEM, RC_WHY_RANGE, RC_WHY_DIRTY, RC_WHY_PINNED, RC_WHY_EVICT,
       RC_WHY_RELEASE, RC_WHY_COUNT };
_Static_assert(RC_WHY_EVICT == 6, "RC_WHY_EVICT forward value");
static const char *const rc_why_name[RC_WHY_COUNT] = {"read fault", "write fault", "xmem", "range", "dirty",
                                                      "GPU write", "unbind", "release"};
enum { RC_REJ_UNALIGNED, RC_REJ_OVERLAP, RC_REJ_MEMORY, RC_REJ_IMPORTED, RC_REJ_GUARD, RC_REJ_RESIDUAL,
       RC_REJ_RETILE, RC_REJ_DISCARD, RC_REJ_NONZERO, RC_REJ_COUNT };
static const char *const rc_rej_name[RC_REJ_COUNT] = {"unaligned", "overlap", "memory type", "imported",
                                                      "guard", "residual", "retile", "discard",
                                                      "not uploaded, not zero"};

/* rc_live (declared above snapshot_texture): records, pending or discarded. */
static rc_rec **rc_by_id;          /* id -> record */
static uint32_t rc_id_cap, rc_id_next = 1, *rc_free_ids, rc_nfree;
static SRWLOCK rc_tab_lock = SRWLOCK_INIT; /* rc_spans: innermost, never held across calls out */
static struct rc_span { uintptr_t lo, hi; uint32_t id; } *rc_spans;
static size_t rc_nspans, rc_spans_cap;
static uint64_t rc_discarded_bytes, rc_resid_total, rc_zero_bytes, rc_zero_reclaims;
static uint64_t rc_reclaims, rc_reclaimed_total, rc_restores[RC_WHY_COUNT], rc_restored_total, rc_canceled;
static uint64_t rc_rejects[RC_REJ_COUNT], rc_reject_bytes[RC_REJ_COUNT], rc_digest_mismatch, rc_restore_failures;
static uint64_t rc_restore_ticks, rc_restore_max, rc_pass_ticks, rc_pass_reported;
static _Thread_local int rc_in_restore;
static int rc_trace; /* VISPOT_TEX_RECLAIM_TRACE=1: log every reclaim step */
#define RC_TRACE(...) do { if (rc_trace) vs_log("d3d12_xs: reclaim trace: " __VA_ARGS__); } while (0)
/* Submissions a texture's bytes must stay unchanged before reclaim
 * (VISPOT_TEX_RECLAIM_QUIET); also the base of the back-off after restores. */
static uint64_t rc_quiet = 240;

/* GPU imports of title memory (memory.c calls tex_note_import under upload_lock). */
static struct { uintptr_t lo, hi; } *rc_imports;
static size_t rc_nimports, rc_imports_cap;

typedef HRESULT (WINAPI *xm_guard_fn)(void *, uint64_t, uint32_t, uint64_t *, void **);
typedef HRESULT (WINAPI *xm_pages_fn)(const uint64_t *, uint64_t);
typedef HRESULT (WINAPI *xm_release_fn)(const uint64_t *, uint64_t, const uint8_t *);
typedef SIZE_T (WINAPI *xm_owners_fn)(const void *, uint64_t, uint32_t *, SIZE_T);
typedef int (WINAPI *ux_write_fn)(void *, const void *, SIZE_T);
static xm_guard_fn xm_guard;
static xm_pages_fn xm_discard;
static xm_release_fn xm_release;
static xm_owners_fn xm_owners;
static ux_write_fn ux_write;
static __typeof__(&VispotXGRetileSubresource) retile;
static void WINAPI rc_xmem_hook(const uint32_t *owners, size_t count);
static LONG CALLBACK rc_fault(EXCEPTION_POINTERS *ep);
void tex_install_title_hooks(void);

static BOOL CALLBACK rc_load(INIT_ONCE *once, void *param, void **context) {
    HMODULE xm = GetModuleHandleA("xmem.dll"), ux = LoadLibraryA("vispot_unix.dll"), xg = LoadLibraryA("xg_xs.dll");
    BOOL (WINAPI *ready)(void) = ux ? (void *)GetProcAddress(ux, "VispotUnixReady") : NULL;
    BOOL (WINAPI *available)(void) = xm ? (void *)GetProcAddress(xm, "VispotXMemGuardAvailable") : NULL;
    void (WINAPI *set_hook)(void *) = xm ? (void *)GetProcAddress(xm, "VispotXMemSetGuardHook") : NULL;
    if (xm) {
        xm_guard = (xm_guard_fn)(void *)GetProcAddress(xm, "VispotXMemGuard");
        xm_discard = (xm_pages_fn)(void *)GetProcAddress(xm, "VispotXMemGuardDiscard");
        xm_release = (xm_release_fn)(void *)GetProcAddress(xm, "VispotXMemGuardRelease");
        xm_owners = (xm_owners_fn)(void *)GetProcAddress(xm, "VispotXMemGuardOwners");
    }
    if (ready && ready()) ux_write = (ux_write_fn)(void *)GetProcAddress(ux, "VispotUnixWriteForce");
    if (xg) retile = (void *)GetProcAddress(xg, "VispotXGRetileSubresource");
    BOOL ok = env_int("VISPOT_TEX_RECLAIM", 0) && ux_write && retile && xm_guard && xm_discard && xm_release &&
              xm_owners && set_hook && available && available();
    if (ok) {
        set_hook((void *)rc_xmem_hook);
        AddVectoredExceptionHandler(1, rc_fault);
        tex_install_title_hooks();
    }
    vs_log("d3d12_xs: title-memory reclaim %s (VISPOT_TEX_RECLAIM=%d, vispot_unix %s, xmem guards %s, retile %s)",
           ok ? "on" : "off", env_int("VISPOT_TEX_RECLAIM", 0), ux_write ? "ready" : "missing",
           available && available() ? "ready" : "missing", retile ? "ready" : "missing");
    rc_trace = env_int("VISPOT_TEX_RECLAIM_TRACE", 0);
    int quiet = env_int("VISPOT_TEX_RECLAIM_QUIET", 240);
    rc_quiet = quiet > 0 ? (uint64_t)quiet : 1;
    *(int *)param = ok;
    return TRUE;
}
static int rc_enabled(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static int ok;
    InitOnceExecuteOnce(&once, rc_load, &ok, NULL);
    return ok;
}

/* Called by memory.c with upload_lock held, before and after a GPU import. */
void tex_before_import(const void *base, uint64_t len) { tex_reclaim_restore_range(base, len); }
void tex_note_import(const void *base, uint64_t len) {
    if (rc_nimports == rc_imports_cap) {
        size_t cap = rc_imports_cap ? rc_imports_cap * 2 : 256;
        void *next = resize(rc_imports, cap * sizeof *rc_imports);
        if (!next) return;
        rc_imports = next;
        rc_imports_cap = cap;
    }
    rc_imports[rc_nimports].lo = (uintptr_t)base;
    rc_imports[rc_nimports++].hi = (uintptr_t)base + len;
}
static BOOL rc_imported(uintptr_t lo, uintptr_t hi) {
    for (size_t i = 0; i < rc_nimports; i++)
        if (lo < rc_imports[i].hi && rc_imports[i].lo < hi) return TRUE;
    return FALSE;
}

/* Span table (title VA of each record) for fault and range lookups. */
static size_t rc_span_at(uintptr_t a) { /* first span with hi > a */
    size_t lo = 0, hi = rc_nspans;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (rc_spans[mid].hi <= a) lo = mid + 1; else hi = mid;
    }
    return lo;
}
static BOOL rc_span_add(uintptr_t lo, uintptr_t hi, uint32_t id) {
    AcquireSRWLockExclusive(&rc_tab_lock);
    BOOL ok = TRUE;
    if (rc_nspans == rc_spans_cap) {
        size_t cap = rc_spans_cap ? rc_spans_cap * 2 : 1024;
        void *next = resize(rc_spans, cap * sizeof *rc_spans);
        if (next) rc_spans = next, rc_spans_cap = cap;
        else ok = FALSE;
    }
    if (ok) {
        size_t at = rc_span_at(lo);
        memmove(&rc_spans[at + 1], &rc_spans[at], (rc_nspans - at) * sizeof *rc_spans);
        rc_spans[at] = (struct rc_span){lo, hi, id};
        rc_nspans++;
    }
    ReleaseSRWLockExclusive(&rc_tab_lock);
    return ok;
}
static void rc_span_del(uintptr_t lo, uint32_t id) {
    AcquireSRWLockExclusive(&rc_tab_lock);
    for (size_t at = rc_span_at(lo); at < rc_nspans && rc_spans[at].lo <= lo; at++)
        if (rc_spans[at].id == id) {
            memmove(&rc_spans[at], &rc_spans[at + 1], (rc_nspans - at - 1) * sizeof *rc_spans);
            rc_nspans--;
            break;
        }
    ReleaseSRWLockExclusive(&rc_tab_lock);
}
/* Owners of records whose pages intersect [a, a + len): the span table
 * (title VAs) and xmem (every alias and chunk view of guarded pages). */
static size_t rc_owners(uintptr_t a, uint64_t len, uint32_t *ids, size_t cap) {
    size_t n = 0;
    if (!rc_live || !len) return 0;
    AcquireSRWLockShared(&rc_tab_lock);
    for (size_t at = rc_span_at(a); at < rc_nspans && rc_spans[at].lo < a + len && n < cap; at++)
        ids[n++] = rc_spans[at].id;
    ReleaseSRWLockShared(&rc_tab_lock);
    uint32_t more[16];
    size_t m = xm_owners ? xm_owners((const void *)a, len, more, ARRAYSIZE(more)) : 0;
    for (size_t i = 0; i < m && n < cap; i++) {
        size_t j = 0;
        while (j < n && ids[j] != more[i]) j++;
        if (j == n) ids[n++] = more[i];
    }
    return n;
}

static rc_rec *rc_get(uint32_t id) { return id && id < rc_id_cap ? rc_by_id[id] : NULL; }
static rc_rec *rc_new(placed_texture *t) {
    uint32_t id = rc_nfree ? rc_free_ids[--rc_nfree] : rc_id_next;
    if (id >= rc_id_cap) {
        uint32_t cap = rc_id_cap ? rc_id_cap * 2 : 4096;
        rc_rec **next = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof *next);
        uint32_t *ids = resize(rc_free_ids, cap * sizeof *ids);
        if (!next || !ids) {
            free_heap(next);
            if (ids) rc_free_ids = ids;
            if (rc_nfree < rc_id_cap && id != rc_id_next) rc_free_ids[rc_nfree++] = id;
            return NULL;
        }
        if (rc_by_id) memcpy(next, rc_by_id, rc_id_cap * sizeof *next);
        free_heap(rc_by_id);
        rc_by_id = next;
        rc_free_ids = ids;
        rc_id_cap = cap;
    }
    rc_rec *r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *r);
    if (!r) {
        rc_free_ids[rc_nfree++] = id;
        return NULL;
    }
    if (id == rc_id_next) rc_id_next++;
    r->t = t;
    r->id = id;
    rc_by_id[id] = r;
    return r;
}
static void rc_free(rc_rec *r) {
    rc_by_id[r->id] = NULL;
    rc_free_ids[rc_nfree++] = r->id;
    free_heap(r->pfns);
    free_heap(r->views);
    free_heap(r->fp);
    free_heap(r->rows);
    free_heap(r->row_bytes);
    free_heap(r->runs);
    free_heap(r->resid);
    free_heap(r);
}

static void rc_reject(placed_texture *t, int why, uint64_t retry_after) {
    rc_rejects[why]++;
    rc_reject_bytes[why] += t->size;
    t->rc_retry = submissions + retry_after;
}

/* Private memory: every page of [va, va+size) committed private read-write. */
static BOOL rc_private_rw(uintptr_t va, uint64_t size, void **alloc_base) {
    for (uintptr_t p = va; p < va + size;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE ||
            mbi.Protect != PAGE_READWRITE || (p != va && mbi.AllocationBase != *alloc_base))
            return FALSE;
        *alloc_base = mbi.AllocationBase;
        p = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return TRUE;
}

/* Ends a record's guard. data (the exact title bytes of the whole texture) is
 * required once discarded. Caller holds upload_lock. */
static HRESULT rc_unguard(rc_rec *r, const BYTE *data) {
    placed_texture *t = r->t;
    if (r->physical) return xm_release(r->pfns, r->pages, !r->discarded ? NULL : r->zero ? (const BYTE *)1 : data);
    DWORD old;
    if (!r->discarded) return VirtualProtect((void *)t->va, (SIZE_T)t->size, PAGE_READWRITE, &old) ? S_OK : E_FAIL;
    /* Each page the title has not replaced since (still ours: inaccessible,
     * committed, same allocation) gets its bytes, written while it is still
     * inaccessible, then reopens. */
    HRESULT hr = S_OK;
    for (uintptr_t p = t->va; p < t->va + t->size;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)p, &mbi, sizeof mbi)) { hr = E_FAIL; break; }
        uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (end > t->va + t->size) end = t->va + t->size;
        if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_NOACCESS && mbi.AllocationBase == r->alloc_base) {
            /* Zero records: MEM_RESET pages read as zeros already. */
            int e = r->zero ? 0 : ux_write((void *)p, data + (p - t->va), (SIZE_T)(end - p));
            if (e || !VirtualProtect((void *)p, (SIZE_T)(end - p), PAGE_READWRITE, &old)) {
                vs_log("d3d12_xs: reclaim: restore of private %p+%#llx failed (%d, err %lu)", (void *)p,
                       (unsigned long long)(end - p), e, GetLastError());
                hr = E_FAIL;
            }
        } else {
            static volatile LONG replaced;
            VS_LOG_ONCE_PER_POW2(replaced, "d3d12_xs: reclaim: title replaced reclaimed private pages %p+%#llx "
                                 "(state %#lx prot %#lx): not restored", (void *)p, (unsigned long long)(end - p),
                                 (unsigned long)mbi.State, (unsigned long)mbi.Protect);
        }
        p = end;
    }
    return hr;
}

/* Restore-queue objects (any thread, under upload_lock). */
static ID3D12CommandQueue *rs_queue;
static ID3D12CommandAllocator *rs_alloc;
static ID3D12GraphicsCommandList *rs_list;
static ID3D12Fence *rs_fence;
static uint64_t rs_value;
static HANDLE rs_event;
static ID3D12Resource *rs_buffer;
static uint64_t rs_size;
static BYTE *rc_tiled;
static uint64_t rc_tiled_size;

static ID3D12Resource *rc_readback_buffer(ID3D12Device *dev, uint64_t size) {
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *res = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                    (void **)&res)))
        return NULL;
    return res;
}

/* Footprints of t's subresources at `base` in a buffer; returns the size. */
static uint64_t rc_footprints(placed_texture *t, uint64_t base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp, UINT *rows,
                              uint64_t *row_bytes) {
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(t->image);
    uint64_t total = UINT64_MAX;
    ID3D12Device_GetCopyableFootprints(t->device, &desc, 0, t->count, base, fp, rows, row_bytes, &total);
    return total == UINT64_MAX ? 0 : total;
}
static void rc_record_readback(ID3D12GraphicsCommandList *list, placed_texture *t, ID3D12Resource *buffer,
                               const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp) {
    for (UINT i = 0; i < t->count; ++i) {
        D3D12_RESOURCE_STATES state = t->sub[i].state;
        D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = buffer, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                           .PlacedFootprint = fp[i]};
        D3D12_TEXTURE_COPY_LOCATION src = {.pResource = t->image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                                           .SubresourceIndex = i};
        transition(list, t->image, i, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        transition(list, t->image, i, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    }
}
static uint64_t rc_digest(const BYTE *map, placed_texture *t, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp,
                          const UINT *rows, const uint64_t *row_bytes) {
    uint64_t h = 0;
    for (UINT i = 0; i < t->count; ++i)
        for (UINT r = 0, n = rows[i] * fp[i].Footprint.Depth; r < n; ++r)
            h = h * UINT64_C(1099511628211) ^ digest(map + fp[i].Offset + (uint64_t)r * fp[i].Footprint.RowPitch,
                                                     (size_t)row_bytes[i]);
    return h;
}
/* rc_tiled = the title layout of the read-back image (bytes no subresource
 * writes stay zero). */
static BOOL rc_retile(placed_texture *t, const BYTE *map, uint64_t map_size,
                      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp, const UINT *rows) {
    if (t->size > rc_tiled_size) {
        BYTE *next = resize(rc_tiled, (SIZE_T)t->size);
        if (!next) return FALSE;
        rc_tiled = next;
        rc_tiled_size = t->size;
    }
    memset(rc_tiled, 0, (size_t)t->size);
    for (UINT i = 0; i < t->count; ++i) {
        SIZE_T pitch = fp[i].Footprint.RowPitch;
        HRESULT hr = retile(t->computer, 0, i, map + fp[i].Offset, (SIZE_T)(map_size - fp[i].Offset), rc_tiled,
                            (SIZE_T)t->size, pitch, pitch * rows[i]);
        if (FAILED(hr)) {
            static volatile LONG failures;
            VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: reclaim: retile of subresource %u failed %#lx", i,
                                 (unsigned long)hr);
            return FALSE;
        }
    }
    return TRUE;
}

/* Restores a record's pages exactly and drops the record. Caller holds
 * upload_lock (any thread). */
static void rc_restore(rc_rec *r, int why, uintptr_t written) {
    placed_texture *t = r->t;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    rc_in_restore = 1;
    RC_TRACE("restore %p+%#llx (%s, %s) begin", (void *)t->va, (unsigned long long)t->size, rc_why_name[why],
             r->discarded ? "discarded" : "pending");
    HRESULT hr = S_OK;
    if (!r->discarded) {
        hr = rc_unguard(r, NULL);
        rc_canceled++;
    } else if (r->zero) {
        hr = rc_unguard(r, NULL);
        if (FAILED(hr)) {
            ++rc_restore_failures;
            vs_log("d3d12_xs: reclaim: ERROR reopening zero pages %p+%#llx failed %#lx", (void *)t->va,
                   (unsigned long long)t->size, (unsigned long)hr);
        }
        rc_discarded_bytes -= t->size;
        rc_zero_bytes -= t->size;
        rc_restored_total += t->size;
        rc_restores[why]++;
    } else {
        ID3D12Device *dev = t->device;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp = HeapAlloc(GetProcessHeap(), 0, t->count * sizeof *fp);
        UINT *rows = HeapAlloc(GetProcessHeap(), 0, t->count * sizeof *rows);
        uint64_t *row_bytes = HeapAlloc(GetProcessHeap(), 0, t->count * sizeof *row_bytes);
        uint64_t total = fp && rows && row_bytes ? rc_footprints(t, 0, fp, rows, row_bytes) : 0;
        hr = total ? S_OK : E_OUTOFMEMORY;
        D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
        if (SUCCEEDED(hr) && !rs_queue)
            hr = ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&rs_queue);
        if (SUCCEEDED(hr) && !rs_alloc)
            hr = ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&rs_alloc);
        if (SUCCEEDED(hr) && !rs_list) {
            hr = ID3D12Device_CreateCommandList(dev, 0, qd.Type, rs_alloc, NULL, &IID_ID3D12GraphicsCommandList,
                                                (void **)&rs_list);
            if (SUCCEEDED(hr)) hr = ID3D12GraphicsCommandList_Close(rs_list);
        }
        if (SUCCEEDED(hr) && !rs_fence)
            hr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&rs_fence);
        if (SUCCEEDED(hr) && !rs_event && !(rs_event = CreateEventA(NULL, FALSE, FALSE, NULL))) hr = E_FAIL;
        /* A reserved image's tile binding is on the upload queue. */
        if (SUCCEEDED(hr) && t->reserved && bind_fence && ID3D12Fence_GetCompletedValue(bind_fence) < bind_value)
            hr = ID3D12CommandQueue_Wait(rs_queue, bind_fence, bind_value);
        if (SUCCEEDED(hr) && total > rs_size) {
            if (rs_buffer) ID3D12Resource_Release(rs_buffer);
            rs_buffer = rc_readback_buffer(dev, total);
            rs_size = rs_buffer ? total : 0;
            if (!rs_buffer) hr = E_OUTOFMEMORY;
        }
        if (SUCCEEDED(hr)) hr = ID3D12CommandAllocator_Reset(rs_alloc);
        if (SUCCEEDED(hr)) hr = ID3D12GraphicsCommandList_Reset(rs_list, rs_alloc, NULL);
        if (SUCCEEDED(hr)) {
            rc_record_readback(rs_list, t, rs_buffer, fp);
            hr = ID3D12GraphicsCommandList_Close(rs_list);
        }
        if (SUCCEEDED(hr)) {
            ID3D12CommandList *lists[] = {(ID3D12CommandList *)rs_list};
            ID3D12CommandQueue_ExecuteCommandLists(rs_queue, 1, lists);
            hr = ID3D12CommandQueue_Signal(rs_queue, rs_fence, ++rs_value);
        }
        if (SUCCEEDED(hr) && ID3D12Fence_GetCompletedValue(rs_fence) < rs_value) {
            hr = ID3D12Fence_SetEventOnCompletion(rs_fence, rs_value, rs_event);
            if (SUCCEEDED(hr) && WaitForSingleObject(rs_event, 30000) != WAIT_OBJECT_0) hr = E_FAIL;
        }
        BYTE *map = NULL;
        D3D12_RANGE all = {0, (SIZE_T)total}, none = {0, 0};
        if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(rs_buffer, 0, &all, (void **)&map);
        if (SUCCEEDED(hr)) {
            if (rc_digest(map, t, fp, rows, row_bytes) != r->digest) {
                /* The image changed while reclaimed: a bug (the bytes below are
                 * then not the title's). Loud, counted, never silent. */
                ++rc_digest_mismatch;
                vs_log("d3d12_xs: reclaim: ERROR image %p changed while its title memory %p+%#llx was reclaimed",
                       (void *)t->image, (void *)t->va, (unsigned long long)t->size);
            }
            if (!rc_retile(t, map, total, fp, rows)) hr = E_FAIL;
            ID3D12Resource_Unmap(rs_buffer, 0, &none);
        }
        if (SUCCEEDED(hr)) {
            const BYTE *src = r->resid;
            for (uint32_t k = 0; k < r->nruns; src += r->runs[k].len, k++)
                for (uint32_t b = 0; b < r->runs[k].len; b++) rc_tiled[r->runs[k].off + b] ^= src[b];
            hr = rc_unguard(r, rc_tiled);
        }
        free_heap(fp);
        free_heap(rows);
        free_heap(row_bytes);
        if (FAILED(hr)) {
            ++rc_restore_failures;
            vs_log("d3d12_xs: reclaim: ERROR restoring %p+%#llx (%s) failed %#lx", (void *)t->va,
                   (unsigned long long)t->size, rc_why_name[why], (unsigned long)hr);
        }
        rc_discarded_bytes -= t->size;
        rc_resid_total -= r->resid_bytes;
        rc_restored_total += t->size;
        rc_restores[why]++;
    }
    rc_in_restore = 0;
    RC_TRACE("restore %p done %#lx", (void *)t->va, (unsigned long)hr);
    rc_span_del(t->va, r->id);
    InterlockedDecrement(&rc_live);
    t->rc = NULL;
    t->last_change = submissions;
    t->rc_restores++;
    /* Back off: a texture that keeps being touched stays resident in RAM. */
    t->rc_retry = submissions + (rc_quiet << (t->rc_restores < 8 ? t->rc_restores : 8));
    if (written) {
        /* The write may come through any alias of the pages: the whole
         * texture is re-uploaded, and textures at that VA are notified. */
        for (UINT i = 0; i < t->count; ++i) t->sub[i].dirty = t->sub[i].force = TRUE;
        notify_write((const void *)(written & ~(uintptr_t)0xfff), 0x1000, NULL, 0);
    }
    if (r->fp) r->canceled = TRUE; /* still in the reclaim batch: freed (and its reference dropped) there */
    else {
        rz_defer_release(t->image);
        rc_free(r);
    }
    QueryPerformanceCounter(&t1);
    uint64_t dt = (uint64_t)(t1.QuadPart - t0.QuadPart);
    rc_restore_ticks += dt;
    if (dt > rc_restore_max) rc_restore_max = dt;
}

/* Restores every record touching [address, address + size). Any thread. */
void tex_reclaim_restore_range(const void *address, uint64_t size) {
    if (!rc_live || !size) return;
    uint32_t ids[64];
    size_t n = rc_owners((uintptr_t)address, size, ids, ARRAYSIZE(ids));
    if (!n) return;
    int mine = tex_lock_held;
    if (!mine) tex_lock();
    for (;;) {
        for (size_t i = 0; i < n; i++) {
            rc_rec *r = rc_get(ids[i]);
            if (r && !r->canceled) rc_restore(r, RC_WHY_RANGE, 0);
        }
        if (n < ARRAYSIZE(ids)) break;
        n = rc_owners((uintptr_t)address, size, ids, ARRAYSIZE(ids));
        if (!n) break;
    }
    if (!mine) tex_unlock();
}

static void WINAPI rc_xmem_hook(const uint32_t *owners, size_t count) {
    int mine = tex_lock_held;
    if (!mine) tex_lock();
    for (size_t i = 0; i < count; i++) {
        rc_rec *r = rc_get(owners[i]);
        if (r && !r->canceled) rc_restore(r, RC_WHY_XMEM, 0);
    }
    if (!mine) tex_unlock();
}

static BOOL rc_access_ok(uintptr_t a, BOOL write) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD))
        return FALSE;
    DWORD p = mbi.Protect & 0xff;
    if (write) return p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE ||
                      p == PAGE_EXECUTE_WRITECOPY;
    return p != PAGE_NOACCESS;
}

/* CPU access to reclaimed (or guarded) title pages, on any thread. */
static LONG CALLBACK rc_fault(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || rc_in_restore)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t a = (uintptr_t)er->ExceptionInformation[1];
    BOOL write = er->ExceptionInformation[0] == 1;
    if (!rc_live) return EXCEPTION_CONTINUE_SEARCH;
    uint32_t ids[4];
    size_t n = rc_owners(a, 1, ids, ARRAYSIZE(ids));
    int mine = tex_lock_held;
    if (!mine) tex_lock(); /* also waits out a restore in progress on another thread */
    if (mine && n) {
        static volatile LONG nested;
        VS_LOG_ONCE_PER_POW2(nested, "d3d12_xs: reclaim: fault at %p inside upload_lock (ip %p)", (void *)a,
                             er->ExceptionAddress);
    }
    for (size_t i = 0; i < n; i++) {
        rc_rec *r = rc_get(ids[i]);
        if (r && !r->canceled) rc_restore(r, write ? RC_WHY_WRITE : RC_WHY_READ, write ? a : 0);
    }
    if (!mine) tex_unlock();
    return rc_access_ok(a, write) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

/* ---- reclaim batches (render thread, upload queue) ---- */
static ID3D12CommandAllocator *rc_alloc;
static ID3D12GraphicsCommandList *rc_list;
static ID3D12Fence *rc_fence;
static uint64_t rc_value;
static ID3D12Resource *rc_ring;
static uint64_t rc_ring_size;
static rc_rec **rc_batch;
static UINT rc_nbatch, rc_batch_cap;

static uint64_t rc_param(const char *name, int fallback) {
    int v = env_int(name, fallback);
    return v > 0 ? (uint64_t)v : 0;
}

/* Verifies and discards a completed batch. Caller holds upload_lock. */
static void rc_finish_batch(void) {
    BYTE *map = NULL;
    D3D12_RANGE all = {0, (SIZE_T)rc_ring_size}, none = {0, 0};
    if (FAILED(ID3D12Resource_Map(rc_ring, 0, &all, (void **)&map))) map = NULL;
    for (UINT k = 0; k < rc_nbatch; k++) {
        rc_rec *r = rc_batch[k];
        placed_texture *t = r->t;
        if (r->canceled) {
            rz_defer_release(t->image);
            rc_free(r);
            continue;
        }
        int reject = -1;
        if (!map || !rc_retile(t, map, rc_ring_size, r->fp, r->rows)) reject = RC_REJ_RETILE;
        if (reject < 0) {
            r->digest = rc_digest(map, t, r->fp, r->rows, r->row_bytes);
            /* Residual: title bytes the re-tiled image does not reproduce. The
             * title pages are read-only, so they are stable here. */
            const BYTE *title = (const BYTE *)t->va;
            uint64_t limit = t->size / 16, diff = 0;
            uint32_t nruns = 0, cap = 0;
            struct rc_run *runs = NULL;
            for (uint64_t off = 0; off < t->size && diff <= limit;) {
                if (!(off & 4095) && off + 4096 <= t->size && !memcmp(title + off, rc_tiled + off, 4096)) {
                    off += 4096;
                    continue;
                }
                if (off + 8 <= t->size && !memcmp(title + off, rc_tiled + off, 8)) { off += 8; continue; }
                if (title[off] == rc_tiled[off]) { off++; continue; }
                uint64_t end = off + 1, gap = 0;
                for (; end < t->size && gap < 16; end++)
                    gap = title[end] == rc_tiled[end] ? gap + 1 : 0;
                end -= gap;
                if (nruns == cap) {
                    cap = cap ? cap * 2 : 16;
                    struct rc_run *next = resize(runs, cap * sizeof *runs);
                    if (!next) { diff = limit + 1; break; }
                    runs = next;
                }
                runs[nruns++] = (struct rc_run){(uint32_t)off, (uint32_t)(end - off)};
                diff += end - off;
                off = end;
            }
            if (diff > limit || t->size > UINT32_MAX) {
                free_heap(runs);
                reject = RC_REJ_RESIDUAL;
            } else {
                r->runs = runs;
                r->nruns = nruns;
                r->resid_bytes = diff;
                r->resid = diff ? HeapAlloc(GetProcessHeap(), 0, (SIZE_T)diff) : NULL;
                if (diff && !r->resid) reject = RC_REJ_RESIDUAL;
                BYTE *dst = r->resid;
                for (uint32_t i = 0; reject < 0 && i < nruns; dst += runs[i].len, i++)
                    for (uint32_t b = 0; b < runs[i].len; b++)
                        dst[b] = title[runs[i].off + b] ^ rc_tiled[runs[i].off + b];
            }
        }
        if (reject < 0) { /* discard */
            HRESULT hr;
            if (r->physical) hr = xm_discard(r->pfns, r->pages);
            else {
                DWORD old;
                hr = VirtualProtect((void *)t->va, (SIZE_T)t->size, PAGE_NOACCESS, &old) &&
                     VirtualAlloc((void *)t->va, (SIZE_T)t->size, MEM_RESET, PAGE_NOACCESS) ? S_OK : E_FAIL;
                if (FAILED(hr)) VirtualProtect((void *)t->va, (SIZE_T)t->size, PAGE_READONLY, &old);
            }
            if (FAILED(hr)) reject = RC_REJ_DISCARD;
        }
        free_heap(r->fp);
        r->fp = NULL;
        if (reject >= 0) RC_TRACE("rejected %p+%#llx: %s", (void *)t->va, (unsigned long long)t->size, rc_rej_name[reject]);
        if (reject == RC_REJ_DISCARD && r->physical) {
            /* Pages discarded before the failure get their exact bytes back
             * (re-tiled image XOR residual = the title bytes read above). */
            const BYTE *src = r->resid;
            for (uint32_t k = 0; k < r->nruns; src += r->runs[k].len, k++)
                for (uint32_t b = 0; b < r->runs[k].len; b++) rc_tiled[r->runs[k].off + b] ^= src[b];
            r->discarded = TRUE;
            if (FAILED(rc_unguard(r, rc_tiled)))
                vs_log("d3d12_xs: reclaim: ERROR unguarding %p+%#llx", (void *)t->va, (unsigned long long)t->size);
            r->discarded = FALSE;
        } else if (reject >= 0) {
            /* Never discarded: the pages still hold their bytes. */
            if (FAILED(rc_unguard(r, NULL)))
                vs_log("d3d12_xs: reclaim: ERROR unguarding %p+%#llx", (void *)t->va, (unsigned long long)t->size);
            rc_span_del(t->va, r->id);
            InterlockedDecrement(&rc_live);
            t->rc = NULL;
            rc_reject(t, reject, reject == RC_REJ_RESIDUAL ? 1u << 20 : 4096);
            rz_defer_release(t->image);
            rc_free(r);
            continue;
        }
        RC_TRACE("discarded %p+%#llx (residual %llu bytes in %u runs)", (void *)t->va, (unsigned long long)t->size,
                 (unsigned long long)r->resid_bytes, r->nruns);
        r->discarded = TRUE;
        rc_reclaims++;
        rc_reclaimed_total += t->size;
        rc_discarded_bytes += t->size;
        rc_resid_total += r->resid_bytes;
    }
    if (map) ID3D12Resource_Unmap(rc_ring, 0, &none);
    rc_nbatch = 0;
}

/* Report: why live textures are not candidates (first failing condition). */
enum { RC_NOT_RECLAIMED, RC_NOT_INACTIVE, RC_NOT_UPLOADED, RC_NOT_TARGET, RC_NOT_VIDEO, RC_NOT_PINNED,
       RC_NOT_STAGED, RC_NOT_UNBACKED, RC_NOT_SMALL, RC_NOT_RETRY, RC_NOT_CHANGING, RC_NOT_DIRTY, RC_NOT_OK,
       RC_NOT_COUNT };
static const char *const rc_not_name[RC_NOT_COUNT] = {"reclaimed", "released", "never uploaded", "GPU target",
    "video plane", "GPU-written", "upload/unbind in flight", "unbacked", "small", "backing off", "changed recently",
    "dirty/split", "candidate"};
static int rc_why_not(const placed_texture *t, uint64_t quiet, uint64_t min_size) {
    if (t->rc) return RC_NOT_RECLAIMED;
    if (t->inactive) return RC_NOT_INACTIVE;
    if (!t->uploaded) return RC_NOT_UPLOADED;
    if (t->gpu_target) return RC_NOT_TARGET;
    if (t->video_plane) return RC_NOT_VIDEO;
    if (t->pinned) return RC_NOT_PINNED;
    if (t->stage_refs || t->unbind_value) return RC_NOT_STAGED;
    if (t->reserved && !t->rz_full) return RC_NOT_UNBACKED;
    if (t->size < min_size) return RC_NOT_SMALL;
    if (submissions < t->rc_retry) return RC_NOT_RETRY;
    if (submissions - t->last_change < quiet) return RC_NOT_CHANGING;
    for (UINT i = 0; i < t->count; ++i)
        if (t->sub[i].dirty || t->sub[i].force || t->sub[i].split) return RC_NOT_DIRTY;
    return RC_NOT_OK;
}

/* A candidate's cheap conditions. Caller holds upload_lock. */
static BOOL rc_candidate(const placed_texture *t, ID3D12Device *dev, uint64_t quiet, uint64_t min_size) {
    if (t->rc || t->inactive || !t->uploaded || t->gpu_target || t->video_plane || t->pinned || t->device != dev ||
        t->stage_refs || t->unbind_value || (t->reserved && !t->rz_full) || t->size < min_size ||
        submissions < t->rc_retry || submissions - t->last_change < quiet)
        return FALSE;
    for (UINT i = 0; i < t->count; ++i)
        if (t->sub[i].dirty || t->sub[i].force || t->sub[i].split) return FALSE;
    return TRUE;
}

/* Guards r's pages read-only and enters its span. On failure the texture is
 * rejected and r freed. Caller holds upload_lock. */
static BOOL rc_guard(rc_rec *r, uint64_t quiet) {
    placed_texture *t = r->t;
    HRESULT hr = S_OK;
    if (r->physical) {
        r->pages = t->size >> 16;
        r->pfns = HeapAlloc(GetProcessHeap(), 0, r->pages * sizeof *r->pfns);
        r->views = HeapAlloc(GetProcessHeap(), 0, r->pages * sizeof *r->views);
        hr = r->pfns && r->views ? xm_guard((void *)t->va, r->pages, r->id, r->pfns, r->views) : E_OUTOFMEMORY;
        /* Imports of the same pages through their chunk views. */
        for (uint64_t k = 0; SUCCEEDED(hr) && k < r->pages; k++)
            if (rc_imported((uintptr_t)r->views[k], (uintptr_t)r->views[k] + 0x10000)) {
                xm_release(r->pfns, r->pages, NULL);
                hr = HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION);
            }
    } else {
        DWORD old;
        hr = rc_private_rw(t->va, t->size, &r->alloc_base) &&
             VirtualProtect((void *)t->va, (SIZE_T)t->size, PAGE_READONLY, &old) ? S_OK : E_FAIL;
    }
    if (FAILED(hr)) RC_TRACE("guard %p+%#llx failed %#lx", (void *)t->va, (unsigned long long)t->size, (unsigned long)hr);
    if (FAILED(hr) || !rc_span_add(t->va, t->va + t->size, r->id)) {
        if (SUCCEEDED(hr)) rc_unguard(r, NULL);
        rc_reject(t, hr == HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION) ? RC_REJ_IMPORTED : RC_REJ_GUARD,
                  hr == HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION) ? 1u << 30 : quiet * 4);
        rc_free(r);
        return FALSE;
    }
    return TRUE;
}

/* Zero records: a texture whose title bytes are all zero needs no image to
 * be rebuilt (discarded shmem and MEM_RESET pages read as zeros). Most title
 * texture memory in story loading is allocated, zeroed and not yet streamed
 * (rc2: 3.85 GB of textures never uploaded). Returns 1 if reclaimed, 0 if
 * the bytes are not all zero (unchanged), -1 if it could not be guarded.
 * Caller holds upload_lock. */
static int rc_try_zero(placed_texture *t, BOOL physical, uint64_t quiet) {
    rc_rec *r = rc_new(t);
    if (!r) return -1;
    r->physical = physical;
    if (!rc_guard(r, quiet)) return -1;
    /* Read-only now: the bytes cannot change while they are checked. */
    const uint64_t *w = (const uint64_t *)t->va;
    uint64_t acc = 0;
    for (uint64_t i = 0, n = t->size / 8; i < n && !acc; i += 512)
        for (uint64_t j = 0; j < 512 && i + j < n; j++) acc |= w[i + j];
    if (acc) {
        rc_unguard(r, NULL);
        rc_span_del(t->va, r->id);
        rc_free(r);
        return 0;
    }
    HRESULT hr;
    if (physical) hr = xm_discard(r->pfns, r->pages);
    else {
        DWORD old;
        hr = VirtualProtect((void *)t->va, (SIZE_T)t->size, PAGE_NOACCESS, &old) &&
             VirtualAlloc((void *)t->va, (SIZE_T)t->size, MEM_RESET, PAGE_NOACCESS) ? S_OK : E_FAIL;
    }
    r->zero = r->discarded = TRUE; /* even after a partial discard, every page reads as zero */
    if (FAILED(hr)) {
        if (FAILED(rc_unguard(r, NULL)))
            vs_log("d3d12_xs: reclaim: ERROR reopening %p+%#llx", (void *)t->va, (unsigned long long)t->size);
        rc_span_del(t->va, r->id);
        rc_reject(t, RC_REJ_DISCARD, 4096);
        rc_free(r);
        return -1;
    }
    RC_TRACE("zero %p+%#llx discarded", (void *)t->va, (unsigned long long)t->size);
    ID3D12Resource_AddRef(t->image);
    ++t->stage_refs;
    t->rc = r;
    InterlockedIncrement(&rc_live);
    rc_zero_reclaims++;
    rc_reclaims++;
    rc_reclaimed_total += t->size;
    rc_discarded_bytes += t->size;
    rc_zero_bytes += t->size;
    return 1;
}

/* Zero-path conditions: no image needed, so unbacked or never-uploaded
 * textures qualify; every subresource's last digest must be zero. */
static BOOL rc_zero_candidate(const placed_texture *t, uint64_t quiet, uint64_t min_size) {
    if (t->rc || t->inactive || t->gpu_target || t->video_plane || t->pinned || t->stage_refs || t->unbind_value ||
        t->size < min_size || submissions < t->rc_retry || submissions - t->last_change < quiet)
        return FALSE;
    for (UINT i = 0; i < t->count; ++i)
        if (t->sub[i].dirty || t->sub[i].force || t->sub[i].split || t->sub[i].digest) return FALSE;
    return TRUE;
}

/* Starts verifying candidates (at most VISPOT_TEX_RECLAIM_MIB per batch).
 * Caller holds upload_lock; one batch in flight. */
static void rc_start_batch(ID3D12Device *dev) {
    static uint64_t min_size, budget;
    uint64_t quiet = rc_quiet;
    if (!budget) {
        min_size = rc_param("VISPOT_TEX_RECLAIM_MIN_KIB", 256) << 10;
        budget = rc_param("VISPOT_TEX_RECLAIM_MIB", 16) << 20;
        if (!budget) budget = 1;
    }
    if (FAILED(rz_queues(dev))) return;
    uint64_t used = 0, checked = 0; /* ring bytes; zero-checked bytes */
    BOOL recording = FALSE;
    for (placed_texture *t = textures; t && used < budget && checked < 4 * budget; t = t->next) {
        BOOL image_ok = rc_candidate(t, dev, quiet, min_size);
        BOOL zero_ok = rc_zero_candidate(t, quiet, min_size);
        if (!image_ok && !zero_ok) continue;
        AcquireSRWLockShared(&rz_lock);
        BOOL pinned = t->pinned;
        ReleaseSRWLockShared(&rz_lock);
        if (pinned) continue;
        if (storage_overlaps(t)) { rc_reject(t, RC_REJ_OVERLAP, quiet); continue; }
        MEMORY_BASIC_INFORMATION mbi;
        BOOL physical = VirtualQuery((void *)t->va, &mbi, sizeof mbi) && mbi.Type == MEM_MAPPED;
        uint64_t grain = physical ? 0x10000 : 0x1000;
        if ((t->va | t->size) & (grain - 1)) { rc_reject(t, RC_REJ_UNALIGNED, 1u << 30); continue; }
        if (!physical && (mbi.Type != MEM_PRIVATE)) { rc_reject(t, RC_REJ_MEMORY, 1u << 30); continue; }
        if (rc_imported(t->va, t->va + t->size)) { rc_reject(t, RC_REJ_IMPORTED, 1u << 30); continue; }
        BOOL overlap = FALSE;
        for (placed_texture *u = textures; u && !overlap; u = u->next)
            overlap = u != t && !u->inactive && u->va < t->va + t->size && t->va < u->va + u->size;
        if (overlap) { rc_reject(t, RC_REJ_OVERLAP, quiet * 4); continue; }
        if (zero_ok) {
            int z = rc_try_zero(t, physical, quiet);
            checked += t->size;
            if (z) continue;
            if (!image_ok) { rc_reject(t, RC_REJ_NONZERO, quiet * 4); continue; }
        }
        /* Readback space for its subresources in the ring. */
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp = HeapAlloc(GetProcessHeap(), 0, t->count * sizeof *fp);
        UINT *rows = HeapAlloc(GetProcessHeap(), 0, t->count * sizeof *rows);
        uint64_t *row_bytes = HeapAlloc(GetProcessHeap(), 0, t->count * sizeof *row_bytes);
        uint64_t base = (used + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                        ~(uint64_t)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        uint64_t end = fp && rows && row_bytes ? rc_footprints(t, base, fp, rows, row_bytes) : 0;
        if (!end || (used && end > budget)) {
            free_heap(fp), free_heap(rows), free_heap(row_bytes);
            if (!end) rc_reject(t, RC_REJ_RETILE, 1u << 30);
            if (used) break;
            continue;
        }
        if (end > rc_ring_size) { /* grows only while the ring is idle (no batch in flight) */
            if (used) { free_heap(fp), free_heap(rows), free_heap(row_bytes); break; }
            if (rc_ring) ID3D12Resource_Release(rc_ring);
            uint64_t size = end > budget ? end : budget;
            rc_ring = rc_readback_buffer(dev, size);
            rc_ring_size = rc_ring ? size : 0;
            if (!rc_ring) { free_heap(fp), free_heap(rows), free_heap(row_bytes); break; }
        }
        rc_rec *r = rc_new(t);
        if (!r) { free_heap(fp), free_heap(rows), free_heap(row_bytes); break; }
        r->physical = physical;
        r->fp = fp;
        r->rows = rows;
        r->row_bytes = row_bytes;
        if (!rc_guard(r, quiet)) continue;
        if (!recording) {
            HRESULT lr = S_OK;
            if (!rc_alloc)
                lr = ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         &IID_ID3D12CommandAllocator, (void **)&rc_alloc);
            else lr = ID3D12CommandAllocator_Reset(rc_alloc);
            if (SUCCEEDED(lr) && !rc_list)
                lr = ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, rc_alloc, NULL,
                                                    &IID_ID3D12GraphicsCommandList, (void **)&rc_list);
            else if (SUCCEEDED(lr)) lr = ID3D12GraphicsCommandList_Reset(rc_list, rc_alloc, NULL);
            if (SUCCEEDED(lr) && !rc_fence)
                lr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&rc_fence);
            if (FAILED(lr)) {
                rc_unguard(r, NULL);
                rc_span_del(t->va, r->id);
                rc_free(r);
                break;
            }
            recording = TRUE;
        }
        RC_TRACE("verify %p+%#llx (%s)", (void *)t->va, (unsigned long long)t->size, physical ? "physical" : "private");
        rc_record_readback(rc_list, t, rc_ring, fp);
        ID3D12Resource_AddRef(t->image);
        ++t->stage_refs;
        t->rc = r;
        InterlockedIncrement(&rc_live);
        if (rc_nbatch == rc_batch_cap) {
            UINT cap = rc_batch_cap ? rc_batch_cap * 2 : 64;
            rc_rec **next = resize(rc_batch, cap * sizeof *next);
            if (next) rc_batch = next, rc_batch_cap = cap;
        }
        if (rc_nbatch < rc_batch_cap) rc_batch[rc_nbatch++] = r;
        used = end;
    }
    if (!recording) return;
    if (SUCCEEDED(ID3D12GraphicsCommandList_Close(rc_list))) {
        ID3D12CommandList *lists[] = {(ID3D12CommandList *)rc_list};
        ID3D12CommandQueue_ExecuteCommandLists(upload_queue, 1, lists);
    }
    ID3D12CommandQueue_Signal(upload_queue, rc_fence, ++rc_value);
}

/* Before the title's lists run: images about to change get their title bytes
 * back. Caller holds upload_lock. */
static void rc_before_submit(void) {
    if (!rc_live) return;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    for (uint32_t id = 1; id < rc_id_next && id < rc_id_cap; id++) {
        rc_rec *r = rc_by_id[id];
        if (!r || r->canceled) continue;
        placed_texture *t = r->t;
        /* pinned is set under rz_lock while a list is recorded, which
         * happens before that list is submitted here. */
        BOOL pinned = *(volatile BOOL *)&t->pinned;
        BOOL dirty = FALSE;
        for (UINT i = 0; i < t->count && !dirty; ++i) dirty = t->sub[i].dirty;
        if (pinned) rc_restore(r, RC_WHY_PINNED, 0);
        else if (t->inactive) rc_restore(r, RC_WHY_RELEASE, 0);
        else if (dirty) rc_restore(r, RC_WHY_DIRTY, 0);
    }
    QueryPerformanceCounter(&t1);
    rc_pass_ticks += (uint64_t)(t1.QuadPart - t0.QuadPart);
}

/* After the title's lists: finish the batch in flight, then start the next.
 * Caller holds upload_lock. */
static void rc_after_submit(ID3D12Device *dev) {
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    if (rc_nbatch && ID3D12Fence_GetCompletedValue(rc_fence) >= rc_value) rc_finish_batch();
    if (!rc_nbatch) rc_start_batch(dev);
    QueryPerformanceCounter(&t1);
    rc_pass_ticks += (uint64_t)(t1.QuadPart - t0.QuadPart);
}

/* Tests and diagnostics: 1 if res's title memory is reclaimed (discarded),
 * 2 while it is being verified, 0 otherwise; counters {reclaims, restores,
 * discarded bytes, digest mismatches, restore failures}. */
__declspec(dllexport) int WINAPI VispotTextureReclaimState(void *res, uint64_t *counters) {
    tex_lock();
    placed_texture *t = tracked(res);
    int state = t && t->rc ? (t->rc->discarded ? 1 : 2) : 0;
    if (counters) {
        uint64_t restores = 0;
        for (int i = 0; i < RC_WHY_COUNT; i++) restores += rc_restores[i];
        counters[0] = rc_reclaims;
        counters[1] = restores;
        counters[2] = rc_discarded_bytes;
        counters[3] = rc_digest_mismatch;
        counters[4] = rc_restore_failures;
    }
    tex_unlock();
    return state;
}

static void rc_report(void) {
    if (!rc_enabled()) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    tex_lock();
    uint64_t restores = 0;
    for (int i = 0; i < RC_WHY_COUNT; i++) restores += rc_restores[i];
    char why[256] = "", rej[320] = "";
    for (int i = 0, o = 0; i < RC_WHY_COUNT; i++)
        if (rc_restores[i]) o += snprintf(why + o, sizeof why - o, "%s%s %llu", o ? ", " : "", rc_why_name[i],
                                          (unsigned long long)rc_restores[i]);
    for (int i = 0, o = 0; i < RC_REJ_COUNT; i++)
        if (rc_rejects[i]) o += snprintf(rej + o, sizeof rej - o, "%s%s %llu (%.0f MiB)", o ? ", " : "",
                                         rc_rej_name[i], (unsigned long long)rc_rejects[i],
                                         rc_reject_bytes[i] / 1048576.0);
    vs_log("d3d12_xs: reclaim: %ld textures = %.0f MiB title memory discarded now (all-zero %.0f MiB, residual %.1f MiB); reclaims %llu "
           "(%.0f MiB), restores %llu (%.0f MiB: %s), canceled %llu; restore mean %.2f ms max %.2f ms; "
           "pass %.1f ms (interval); digest mismatches %llu, restore failures %llu; rejected: %s",
           (long)rc_live, rc_discarded_bytes / 1048576.0, rc_zero_bytes / 1048576.0, rc_resid_total / 1048576.0,
           (unsigned long long)rc_reclaims, rc_reclaimed_total / 1048576.0, (unsigned long long)restores,
           rc_restored_total / 1048576.0, why[0] ? why : "none", (unsigned long long)rc_canceled,
           restores ? 1000.0 * rc_restore_ticks / f.QuadPart / restores : 0.0, 1000.0 * rc_restore_max / f.QuadPart,
           1000.0 * (rc_pass_ticks - rc_pass_reported) / f.QuadPart, (unsigned long long)rc_digest_mismatch,
           (unsigned long long)rc_restore_failures, rej[0] ? rej : "none");
    rc_pass_reported = rc_pass_ticks;
    uint64_t nb[RC_NOT_COUNT] = {0}, nn[RC_NOT_COUNT] = {0};
    uint64_t min_size = rc_param("VISPOT_TEX_RECLAIM_MIN_KIB", 256) << 10;
    for (placed_texture *t = textures; t; t = t->next) {
        int k = rc_why_not(t, rc_quiet, min_size);
        nb[k] += t->size;
        nn[k]++;
    }
    char why_not[512] = "";
    for (int i = 0, o = 0; i < RC_NOT_COUNT; i++)
        if (nn[i]) o += snprintf(why_not + o, sizeof why_not - o, "%s%s %llu = %.0f MiB", o ? ", " : "",
                                 rc_not_name[i], (unsigned long long)nn[i], nb[i] / 1048576.0);
    vs_log("d3d12_xs: reclaim: live textures by state: %s", why_not);
    /* Real RAM per class: distinct mapped physical pages (aliases and
     * unmapped sparse slots count once / not at all) and private span bytes. */
    static uint64_t (WINAPI *distinct)(const void *const *, const uint64_t *, SIZE_T, uint64_t *);
    if (!distinct) {
        HMODULE xm = GetModuleHandleA("xmem.dll");
        distinct = xm ? (void *)GetProcAddress(xm, "VispotXMemDistinctPages") : NULL;
    }
    size_t cap = 0;
    for (int k = 0; k < RC_NOT_COUNT; k++) cap += (size_t)nn[k];
    const void **vas = distinct && cap ? HeapAlloc(GetProcessHeap(), 0, cap * sizeof *vas) : NULL;
    uint64_t *sizes = vas ? HeapAlloc(GetProcessHeap(), 0, cap * sizeof *sizes) : NULL;
    if (sizes) {
        char ram[640] = "";
        uint64_t st[3] = {0}, all = 0;
        int o = 0;
        for (int k = 0; k < RC_NOT_COUNT; k++) {
            if (!nn[k]) continue;
            size_t n = 0;
            uint64_t priv = 0;
            for (placed_texture *t = textures; t && n < cap; t = t->next) {
                if (rc_why_not(t, rc_quiet, min_size) != k) continue;
                MEMORY_BASIC_INFORMATION mbi;
                if (VirtualQuery((void *)t->va, &mbi, sizeof mbi) && mbi.Type == MEM_PRIVATE) priv += t->size;
                else vas[n] = (void *)t->va, sizes[n++] = t->size;
            }
            uint64_t d = distinct(vas, sizes, n, st);
            all += d;
            o += snprintf(ram + o, sizeof ram - o, "%s%s phys %.0f + private %.0f", o ? ", " : "", rc_not_name[k],
                          d / 16.0, priv / 1048576.0);
        }
        vs_log("d3d12_xs: reclaim: texture RAM by state (MiB): %s; physical pages in use %.0f MiB, discarded %.0f MiB",
               ram, st[0] / 16.0, st[2] / 16.0);
        (void)all;
    }
    free_heap(vas);
    free_heap(sizes);
    tex_unlock();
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
        io_drain();
        if (tex_residency_on()) {
            ++rz_epoch;
            rz_collect();
            BOOL bound = FALSE, partial = rz_partial_on();
            if (partial) {
                rz_drain_changes();
                if (rz_supersede_on()) rz_supersede_pass();
            }
            uint64_t safe = partial ? rz_safe_epoch() : 0;
            if (partial)
                for (placed_texture *t = textures; t; t = t->next)
                    if (t->reserved && !t->inactive && t->device == dev && t->resident &&
                        (t->rz_gone_check || t->rz_gone_n || rz_stagger_due(t)))
                        bound |= rz_release_gone(t, safe);
            /* Pass 1 binds within the VRAM admission gate. Units the gate
             * refused are for textures this submission uses: eviction makes
             * room (idle textures first), then pass 2 binds what is still
             * unbacked, in existing pools or past the gate. */
            BOOL gated = FALSE;
            for (int pass = 0; pass < 2; pass++) {
                if (pass) {
                    rz_evict_for_budget();
                    if (!gated) break;
                }
                AcquireSRWLockExclusive(&rz_lock);
                for (placed_texture *t = textures; t; t = t->next) {
                    if (!t->reserved || t->inactive || t->device != dev) continue;
                    if (!(t->slot_refs > 0 || t->needed || t->pinned)) continue;
                    t->last_reach = rz_epoch;
                    BOOL all = t->pinned || !partial; /* GPU-written: backed in full */
                    if (pass && !t->rz_recheck) continue; /* pass 2: only textures the gate deferred */
                    if (!t->rz_full &&
                        (all || !t->rz_checked || t->rz_recheck || rz_stagger_due(t) || rz_unbound_written(t))) {
                        t->rz_recheck = FALSE;
                        int r = rz_bind_units(t, all, pass == 1);
                        t->rz_checked = rz_epoch;
                        if (r > 0) bound = TRUE;
                        gated |= t->rz_recheck;
                        if (r < 0) continue; /* stays needed */
                    }
                    t->needed = FALSE;
                }
                ReleaseSRWLockExclusive(&rz_lock);
                if (bound) ID3D12CommandQueue_Signal(upload_queue, bind_fence, ++bind_value);
                bound = FALSE;
            }
        }
        BOOL reclaim = rc_enabled();
        if (reclaim) rc_before_submit();
        for (placed_texture *t = textures; t; t = t->next) {
            if (t->inactive) continue;
            if (t->reserved && !t->resident) continue; /* uploaded in full when bound */
            if (t->rc) continue; /* its title bytes cannot change unseen (restored first) */
            if (t->device != dev) {
                // Preserve hits when allocating resources across devices.
                if (t->watch && t->watch->valid)
                    for (UINT i = 0; i < t->count; ++i)
                        if (watch_hit(t->watch, t->va + t->sub[i].offset, t->sub[i].size)) t->sub[i].dirty = TRUE;
                continue;
            }
            ring_full_hit = FALSE;
            staging *stage = stage_texture(t);
            for (int tries = 0; !stage && ring_full_hit && tries < 4; tries++) {
                /* Staging ring full: submit what this pass staged, wait for
                 * the oldest batch, retry (never a driver allocation here). */
                ring_full_hit = FALSE;
                if (stages) {
                    wait = submit_upload(dev, wait, &stages, &retired);
                    if (upload_queue && bind_fence) ID3D12CommandQueue_Signal(upload_queue, bind_fence, ++bind_value);
                    ring.flushes++;
                }
                if (!ring_wait_oldest() && !stages) break;
                stage = stage_texture(t);
            }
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
        if (wait && ID3D12Fence_GetCompletedValue(wait->fence) < wait->value) {
            HRESULT hr = ID3D12CommandQueue_Wait(queue, wait->fence, wait->value);
            if (FAILED(hr))
                VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: title queue texture upload wait failed %#lx", (unsigned long)hr);
        }
        /* Reclaim readbacks follow on the upload queue; no title queue waits for them. */
        if (reclaim) rc_after_submit(dev);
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
    ring_drop_garbage();
    if (rz_nlater) rz_release_later();
}

typedef struct { uintptr_t va, end; size_t age; } span_ent;
static int span_cmp(const void *a, const void *b) {
    const span_ent *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
}
/* Working-set telemetry: which live textures a shader can reach now (a view in
 * a shader-visible or raw-table slot). */
typedef struct { void *image; uintptr_t va; uint64_t size, gpu_bytes; BOOL gpu_target, bindable, resident_reserved, reserved; size_t age; } bind_ent;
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

/* Reserved textures by the state of their title memory: how many backend
 * tiles each class holds, and how many a per-subresource rule (back only the
 * subresources whose title span has committed pages) would hold. */
static void report_reserved_mapping(void) {
    uint64_t cnt[3] = {0}, res_tiles[3] = {0}, all_tiles[3] = {0}, need_tiles = 0, need_resident = 0;
    uint64_t subs_mapped = 0, subs_total = 0;
    tex_lock();
    for (placed_texture *t = textures; t; t = t->next) {
        if (!t->reserved) continue;
        uint64_t m = committed_bytes(t->va, t->size);
        int c = m == 0 ? 0 : m < t->size ? 1 : 2;
        cnt[c]++;
        all_tiles[c] += t->tiles;
        res_tiles[c] += t->tiles_bound;
        if (c == 0) continue;
        UINT total = 0, nsub = t->count;
        D3D12_PACKED_MIP_INFO packed;
        D3D12_SUBRESOURCE_TILING tl[64];
        if (nsub > 64) nsub = 64;
        ID3D12Device_GetResourceTiling(t->device, t->image, &total, &packed, NULL, &nsub, 0, tl);
        uint64_t need = 0;
        BOOL packed_needed = FALSE;
        for (UINT i = 0; i < nsub; i++) {
            BOOL mapped = c == 2 || committed_bytes(t->va + t->sub[i].offset, t->sub[i].size) != 0;
            subs_total++;
            subs_mapped += mapped;
            if (!mapped) continue;
            if (tl[i].StartTileIndexInOverallResource == D3D12_PACKED_TILE) packed_needed = TRUE;
            else need += (uint64_t)tl[i].WidthInTiles * tl[i].HeightInTiles * tl[i].DepthInTiles;
        }
        if (packed_needed) need += packed.NumTilesForPackedMips;
        need_tiles += need;
        if (t->resident) need_resident += need;
    }
    tex_unlock();
    vs_log("d3d12_xs: residency: reserved by title memory: unmapped %llu (%.0f MiB if bound, %.0f resident), "
           "partly mapped %llu (%.0f / %.0f), fully mapped %llu (%.0f / %.0f); per-subresource rule would back "
           "%.0f MiB (%.0f of the resident textures); subresources mapped %llu of %llu",
           (unsigned long long)cnt[0], all_tiles[0] / 16.0, res_tiles[0] / 16.0, (unsigned long long)cnt[1],
           all_tiles[1] / 16.0, res_tiles[1] / 16.0, (unsigned long long)cnt[2], all_tiles[2] / 16.0,
           res_tiles[2] / 16.0, need_tiles / 16.0, need_resident / 16.0, (unsigned long long)subs_mapped,
           (unsigned long long)subs_total);
}
/* CPU-sourced textures by the provenance of their title bytes: distinct
 * physical (xmem) pages and backend bytes per class (story-loading 12.25). */
static void report_provenance(void) {
    enum { NEVER, SAME, STORAGE, CPU, GPU, NCLASS };
    static const char *const name[NCLASS] = {"never uploaded", "unchanged since upload", "changed by storage only",
                                             "changed by CPU", "GPU-written"};
    static uint64_t (WINAPI *distinct)(const void *const *, const uint64_t *, SIZE_T, uint64_t *);
    if (!distinct) {
        HMODULE xm = GetModuleHandleA("xmem.dll");
        distinct = xm ? (void *)GetProcAddress(xm, "VispotXMemDistinctPages") : NULL;
    }
    tex_lock();
    size_t n = 0;
    for (placed_texture *t = textures; t; t = t->next) n++;
    const void **va = n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof *va) : NULL;
    uint64_t *sz = n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof *sz) : NULL;
    BYTE *cls = n ? HeapAlloc(GetProcessHeap(), 0, n) : NULL;
    uint64_t cnt[NCLASS] = {0}, gpu[NCLASS] = {0}, title[NCLASS] = {0};
    size_t m = 0;
    if (va && sz && cls)
        for (placed_texture *t = textures; t; t = t->next) {
            if (t->gpu_target || t->inactive) continue;
            const int c = t->pinned ? GPU : !t->uploaded ? NEVER : t->changed_cpu ? CPU : t->changed_storage ? STORAGE : SAME;
            va[m] = (const void *)t->va, sz[m] = t->size, cls[m++] = (BYTE)c;
            cnt[c]++, gpu[c] += t->gpu_bytes, title[c] += t->size;
        }
    tex_unlock();
    char line[768];
    int at = 0;
    const void **pv = m ? HeapAlloc(GetProcessHeap(), 0, m * sizeof *pv) : NULL;
    uint64_t *ps = m ? HeapAlloc(GetProcessHeap(), 0, m * sizeof *ps) : NULL;
    for (int c = 0; c < NCLASS && pv && ps; c++) {
        size_t k = 0;
        for (size_t i = 0; i < m; i++)
            if (cls[i] == c) pv[k] = va[i], ps[k++] = sz[i];
        const uint64_t pages = distinct && k ? distinct(pv, ps, k, NULL) : 0;
        at += snprintf(line + at, sizeof line - at, "%s%s %llu = %.0f MiB title, %.0f MiB physical, %.0f MiB backend",
                       c ? "; " : "", name[c], (unsigned long long)cnt[c], title[c] / 1048576.0, pages / 16.0,
                       gpu[c] / 1048576.0);
        if (at >= (int)sizeof line) break;
    }
    free_heap((void *)pv);
    free_heap(ps);
    free_heap((void *)va);
    free_heap(sz);
    free_heap(cls);
    if (m) vs_log("d3d12_xs: CPU-sourced texture provenance: %s", line);
}

static void report_bindable(void) {
    tex_lock();
    size_t n = 0;
    for (placed_texture *t = textures; t; t = t->next) n++;
    bind_set set = {n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof(bind_ent)) : NULL, 0};
    if (set.v)
        for (placed_texture *t = textures; t; t = t->next, set.n++) /* list order: newest first */
            set.v[set.n] = (bind_ent){t->image, t->va, t->size, t->gpu_bytes, t->gpu_target, FALSE,
                                      t->reserved && t->resident, t->reserved, set.n};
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
        /* Physical pages (xmem): title aliasing of the same pages at several VAs. */
        static uint64_t (WINAPI *distinct)(const void *const *, const uint64_t *, SIZE_T, uint64_t *);
        if (!distinct) {
            HMODULE xm = GetModuleHandleA("xmem.dll");
            distinct = xm ? (void *)GetProcAddress(xm, "VispotXMemDistinctPages") : NULL;
        }
        uint64_t phys = 0;
        const void **pv = distinct && m ? HeapAlloc(GetProcessHeap(), 0, m * sizeof *pv) : NULL;
        uint64_t *ps = pv ? HeapAlloc(GetProcessHeap(), 0, m * sizeof *ps) : NULL;
        if (ps) {
            size_t k = 0;
            for (size_t i = 0; i < set.n; i++)
                if (set.v[i].gpu_target == target) pv[k] = (void *)set.v[i].va, ps[k++] = set.v[i].size;
            phys = distinct(pv, ps, k, NULL);
        }
        free_heap(pv);
        free_heap(ps);
        vs_log("d3d12_xs: texture title memory (%s): %zu textures, summed %.0f MiB, distinct VA %.0f MiB, distinct "
               "physical pages %.0f MiB", target ? "GPU targets" : "CPU-sourced", m, sum / 1048576.0,
               uni / 1048576.0, phys / 16.0);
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
                /* Committed CPU-sourced images (below the reserved threshold) by
                 * title size, and how many a newer placement overlaps. */
                uint64_t cn[4] = {0}, cb[4] = {0}, on = 0, ob = 0;
                for (size_t i = 0; i < set.n; i++) {
                    if (v[i].reserved || v[i].gpu_target) continue;
                    int k = v[i].size < 16384 ? 0 : v[i].size < 65536 ? 1 : v[i].size < 131072 ? 2 : 3;
                    cn[k]++, cb[k] += v[i].gpu_bytes;
                    if (hit[i]) on++, ob += v[i].gpu_bytes;
                }
                vs_log("d3d12_xs: committed CPU-sourced images by title size (backend MiB): <16K %llu = %.0f, 16-64K %llu = "
                       "%.0f, 64-128K %llu = %.0f, >=128K %llu = %.0f; overlapped by newer %llu = %.0f",
                       (unsigned long long)cn[0], cb[0] / 1048576.0, (unsigned long long)cn[1], cb[1] / 1048576.0,
                       (unsigned long long)cn[2], cb[2] / 1048576.0, (unsigned long long)cn[3], cb[3] / 1048576.0,
                       (unsigned long long)on, ob / 1048576.0);
                HeapFree(GetProcessHeap(), 0, hit);
            }
            HeapFree(GetProcessHeap(), 0, v);
        }
    }
    vs_log("d3d12_xs: texture staging live %.0f MiB (peak %.0f MiB); ring %.0f MiB, %llu allocations, %llu full waits "
           "(%lld ms, max %lld), %llu early submits, %llu own buffers, %llu grows; batch pool %llu reused, %llu created",
           staging_live / 1048576.0, staging_peak / 1048576.0, ring.size / 1048576.0, (unsigned long long)ring.allocs,
           (unsigned long long)ring.waits, (long long)ring.wait_ms, (long long)ring.wait_max_ms,
           (unsigned long long)ring.flushes, (unsigned long long)ring.own_buffers, (unsigned long long)ring.grows,
           (unsigned long long)batch_pool_hits, (unsigned long long)batch_pool_misses);
    if (tex_residency_on()) {
        tex_lock();
        uint64_t reserved = 0, reserved_tiles = 0, pinned = 0, pool_tiles = 0;
        for (placed_texture *t = textures; t; t = t->next)
            if (t->reserved) reserved++, reserved_tiles += t->tiles, pinned += t->pinned;
        for (UINT i = 0; i < rz_npools; i++) pool_tiles += rz_pools[i].heap ? rz_pools[i].tiles : 0;
        vs_log("d3d12_xs: residency: reserved textures %llu (%.0f MiB if all bound), resident %.0f MiB in pools of "
               "%.0f MiB, pinned %llu, binds %llu, evictions %llu, bind failures %llu; units bound %llu, released "
               "(title unmapped or superseded) %llu; superseded units %llu (%.0f MiB; identical re-placements %llu); "
               "map changes %llu (overflows %llu); partial snapshots %llu; zero units skipped %llu of %llu checks (%.0f MiB "
               "read); gate: new pools refused %llu, units deferred %llu (%.0f MiB), pools past it for textures in use %llu "
               "(%.0f MiB)",
               (unsigned long long)reserved, reserved_tiles / 16.0, rz_resident_tiles / 16.0, pool_tiles / 16.0,
               (unsigned long long)pinned, (unsigned long long)rz_binds, (unsigned long long)rz_evictions,
               (unsigned long long)rz_bind_failures, (unsigned long long)rz_unit_binds,
               (unsigned long long)rz_unit_releases, (unsigned long long)rz_super_units, rz_super_tiles / 16.0,
               (unsigned long long)rz_super_same, (unsigned long long)rz_change_ranges,
               (unsigned long long)rz_change_overflows, (unsigned long long)partial_snapshots,
               (unsigned long long)rz_zero_skips, (unsigned long long)rz_zero_checks, rz_zero_bytes_read / 1048576.0,
               (unsigned long long)rz_gate_hits, (unsigned long long)rz_deferred_units, rz_deferred_tiles / 16.0,
               (unsigned long long)rz_gate_over, rz_gate_over_tiles / 16.0);
        tex_unlock();
    }
    if (tex_residency_on()) report_reserved_mapping();
    rc_report();
    HeapFree(GetProcessHeap(), 0, set.v);
}

/* Cheap periodic line (no texture walk): residency pools and staging. */
void tex_residency_brief(void) {
    if (!tex_residency_on()) return;
    tex_lock();
    uint64_t pool_tiles = 0;
    for (UINT i = 0; i < rz_npools; i++) pool_tiles += rz_pools[i].heap ? rz_pools[i].tiles : 0;
    vs_log("d3d12_xs: residency (10 s): resident %.0f MiB in pools of %.0f MiB, binds %llu, units bound %llu, "
           "released %llu, evictions %llu, in use left unbacked %llu, pools past the gate %llu; staging live %.0f MiB",
           rz_resident_tiles / 16.0, pool_tiles / 16.0, (unsigned long long)rz_binds,
           (unsigned long long)rz_unit_binds, (unsigned long long)rz_unit_releases,
           (unsigned long long)rz_evictions, (unsigned long long)rz_bind_failures, (unsigned long long)rz_gate_over,
           staging_live / 1048576.0);
    tex_unlock();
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
    report_provenance();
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

__declspec(dllexport) void WINAPI VispotTextureRingStats(UINT64 out[7]) {
    AcquireSRWLockExclusive(&ring_lock);
    out[0] = ring.size, out[1] = ring.allocs, out[2] = ring.waits, out[3] = ring.flushes;
    out[4] = ring.own_buffers, out[5] = ring.grows;
    ReleaseSRWLockExclusive(&ring_lock);
    out[6] = batch_pool_hits;
}
