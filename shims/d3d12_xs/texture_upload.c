/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include "vispot_shim.h"
#include <d3d12.h>
#include <nmmintrin.h>
#include <stdlib.h>
#include "d3d12_xs_internal.h"
#include "vs_texture_write.h"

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
    UINT count, stage_refs;
    BOOL scan_unwatched, initial, inactive, uploaded, decays;
    BOOL gpu_target; /* RT or UAV at placement: the GPU renders it */
    BOOL video_plane; /* CPU-written single-subresource R8 (Bink video planes) */
    texture_subresource sub[];
} placed_texture;

typedef struct staging {
    struct staging *next;
    placed_texture *texture;
    ID3D12Resource *buffer;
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

void tex_register(ID3D12Device *dev, ID3D12Resource *res, uint64_t va, const D3D12_RESOURCE_DESC *desc) {
    if (!va || desc->SampleDesc.Count != 1 || (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return;
    VispotXGComputer *computer = NULL;
    if (FAILED(xg_texture_computer(desc, &computer)) || !computer) return;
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
    hr = ID3D12Resource_SetPrivateData(res, &tracking_id, sizeof(t), &t);
    if (FAILED(hr)) goto fail;
    tex_lock();
    t->watch = watch_for(va, size);
    /* On a new placement, pages might have been reset by another texture in
     * the region. Inspect this range once even when the watch has no hits. */
    t->initial = t->scan_unwatched;
    t->next = textures;
    textures = t;
    tex_unlock();
    return;
fail:
    free_heap(t);
    release_computer(computer);
    static volatile LONG failures;
    VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: placed texture upload unavailable format=%u layout=%#x -> %#lx",
                        desc->Format, desc->Layout, (unsigned long)hr);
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
    HRESULT hr;
    if (previous) {
        batch->queue = previous->queue;
        ID3D12CommandQueue_AddRef(batch->queue);
    } else {
        D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
        hr = ID3D12Device_CreateCommandQueue(dev, &desc, &IID_ID3D12CommandQueue, (void **)&batch->queue);
        if (FAILED(hr)) return hr;
    }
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
        for (placed_texture *t = textures; t; t = t->next) {
            if (t->inactive) continue;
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
        if (stages) wait = submit_upload(dev, wait, &stages, &retired);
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
    for (UINT i = 0; i < count; ++i) apply_journal(journals[i], type);
    tex_unlock();
    release_batches(retired);
    release_stages(stages);
}

typedef struct { uintptr_t va, end; size_t age; } span_ent;
static int span_cmp(const void *a, const void *b) {
    const span_ent *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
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
