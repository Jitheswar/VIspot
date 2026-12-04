/* xmem physical-page backend (MIT OR Apache-2.0), clean-room.
 *
 * Xbox titles allocate 64 KiB "physical" pages (XMemAllocatePhysicalPages ->
 * opaque page numbers) and map them into MEM_PHYSICAL virtual reservations
 * (XMemMapPhysicalPages / ...Scatter), possibly at several addresses at once.
 *
 * Backend (verified on Wine 11.20 by tests/win/placeholder_probe):
 *  - page store: pagefile-backed section "chunks"; page number =
 *    chunk * CHUNK_PAGES + index. Each chunk also keeps one whole-chunk view
 *    used to zero pages when they are handed out again.
 *  - MEM_PHYSICAL reservations are VirtualAlloc2 placeholders.
 *  - every mapped 64 KiB page is its own MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)
 *    view, so aliasing, remapping and partial unmapping are exact.
 */
#include "vispot_shim.h"
#include "physmem.h"
#include <stdlib.h>

#define PG ((uint64_t)64 * 1024)
#define CHUNK_PAGES 4096u /* 256 MiB per section: allocation granularity, not a limit */
#define MAX_CHUNKS 4096u  /* address-space bookkeeping only (1 TiB of pages) */
#define MAX_REGIONS 4096u /* the Series S profile makes ~300 small MEM_PHYSICAL reservations */

#define SLOT_UNSPLIT 0xffffffffu  /* inside a placeholder that may span many pages */
/* Runs of consecutive pages are mapped as one multi-page view: Wine's per-view
 * cost made per-page views quadratic (16k pages: 9 s; now ~1 ms). */

typedef PVOID(WINAPI *PFN_VA2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *PFN_MV3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *PFN_UV2)(HANDLE, PVOID, ULONG);

typedef struct {
    HANDLE section;
    uint8_t *view;               /* whole-chunk view for zeroing */
    uint64_t used[CHUNK_PAGES / 64];
    uint64_t dirty[CHUNK_PAGES / 64]; /* backing may contain old bytes */
    uint32_t nfree;
    uint8_t **mapped_at;         /* VISPOT_XMEM_ALIAS_LOG: last VA each page was mapped at */
    uint16_t maps[CHUNK_PAGES]; /* per page: VA slots, saturated pages stay mapped */
    uint64_t imported[CHUNK_PAGES / 64]; /* cached GPU host imports retain these offsets */
    uint64_t free_pending[CHUNK_PAGES / 64]; /* freed by the title while still mapped */
    /* Reclaim guards (see "Reclaim guards" below). */
    uint64_t guard[CHUNK_PAGES / 64]; /* every alias and the chunk view are protected */
    uint64_t gone[CHUNK_PAGES / 64];  /* ...and the backing was discarded */
    uint32_t *owner;                  /* per page: guard owner (lazy) */
    volatile LONG *gpu_refs;          /* per page: live d3d12_xs GPU placements over it (lazy) */
} chunk_t;

typedef struct {
    uint8_t *base;
    uint64_t pages;
    uint32_t *slot; /* per 64 KiB page: SLOT_UNSPLIT (free) or mapped page number */
    /* Sorted, contiguous, non-overlapping spans covering [0, pages): each is
     * either one placeholder or one view (runs of consecutive pages). */
    struct span { uint32_t start, len; uint8_t view; } *spans;
    uint32_t nspans, capspans;
} region_t;

static SRWLOCK lock = SRWLOCK_INIT;
static chunk_t *chunks[MAX_CHUNKS];
static uint32_t nchunks;
static region_t regions[MAX_REGIONS];
static uint32_t nregions;
static PFN_VA2 p_va2;
static PFN_MV3 p_mv3;
static PFN_UV2 p_uv2;

static int resolve(void) {
    if (p_va2) return 1;
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    p_va2 = (PFN_VA2)(void *)GetProcAddress(kb, "VirtualAlloc2");
    p_mv3 = (PFN_MV3)(void *)GetProcAddress(kb, "MapViewOfFile3");
    p_uv2 = (PFN_UV2)(void *)GetProcAddress(kb, "UnmapViewOfFile2");
    if (!p_va2 || !p_mv3 || !p_uv2) {
        vs_log("xmem: placeholder APIs unavailable (VirtualAlloc2=%p MapViewOfFile3=%p)",
               (void *)p_va2, (void *)p_mv3);
        p_va2 = NULL;
        return 0;
    }
    return 1;
}

/* Reclaim guards: pages guarded by d3d12_xs (see below). Every xmem
 * operation that would remap, unmap, free or write a guarded page first hands
 * its owners to the guard hook, outside the lock, which restores them. */
static volatile LONG guarded_pages;
static _Thread_local int in_page_callback; /* inside phys_access_pages' callback (lock held) */
static vispot_xmem_guard_hook guard_hook;
static int page_guarded(uint64_t pfn);
static size_t add_owner(uint32_t *owners, size_t n, size_t cap, uint64_t pfn);
static void run_guard_hook(const uint32_t *owners, size_t n);
#define GUARD_OWNERS 64
static uint32_t span_find(region_t *r, uint64_t idx);
/* Owners of guarded pages in the view containing mapped slot i. */
static size_t span_owners(region_t *r, uint64_t i, uint32_t *owners, size_t no) {
    uint32_t si = span_find(r, i);
    for (uint32_t k = 0; k < r->spans[si].len && no < GUARD_OWNERS; k++) {
        uint32_t pfn = r->slot[r->spans[si].start + k];
        if (pfn != SLOT_UNSPLIT && page_guarded(pfn)) no = add_owner(owners, no, GUARD_OWNERS, pfn);
    }
    return no;
}

/* Diagnostics: VISPOT_XMEM_ALIAS_LOG=1 logs pages mapped at a second VA while
 * still mapped at the first (legal on Xbox, but a sign of overlapping pools). */
static int alias_log = -1;
static uint64_t pending_frees, deferred_frees;
static BOOL pending_unmap; /* a pending page reached zero aliases during this map operation */
static void note_mapped(uint64_t pfn, uint8_t *va, void *caller) {
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
    uint16_t *maps = &c->maps[pfn % CHUNK_PAGES];
    if (*maps < UINT16_MAX) ++*maps;
    if (alias_log < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_XMEM_ALIAS_LOG", v, sizeof v);
        alias_log = n == 1 && v[0] == '1';
    }
    if (!alias_log) return;
    if (!c->mapped_at) c->mapped_at = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CHUNK_PAGES * sizeof *c->mapped_at);
    if (!c->mapped_at) return;
    uint8_t **slot = &c->mapped_at[pfn % CHUNK_PAGES];
    static volatile LONG aliases;
    if (*slot && *slot != va) {
        LONG n = InterlockedIncrement(&aliases);
        if (n <= 32 || vs_should_log(n))
            vs_log("xmem: alias #%ld: page %#llx mapped at %p, still mapped at %p (caller %p)", n,
                   (unsigned long long)pfn, (void *)va, (void *)*slot, caller);
    }
    *slot = va;
}
static void note_unmapped(uint64_t pfn, uint8_t *va) {
    if (pfn / CHUNK_PAGES >= nchunks) return;
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
    uint32_t i = (uint32_t)(pfn % CHUNK_PAGES);
    if (c->maps[i] && c->maps[i] != UINT16_MAX && !--c->maps[i] &&
        (c->free_pending[i / 64] & (1ull << (i % 64)))) pending_unmap = TRUE;
    if (alias_log <= 0) return;
    if (c->mapped_at && c->mapped_at[pfn % CHUNK_PAGES] == va) c->mapped_at[pfn % CHUNK_PAGES] = NULL;
}

static region_t *find_region(const uint8_t *va, uint64_t *idx);
static void span_mark(region_t *r, uint64_t a, uint64_t n);

void *phys_reserve(void *addr, uint64_t size) {
    AcquireSRWLockExclusive(&lock);
    void *p = NULL;
    /* Sub-range of a placeholder region we already manage (the title reserves
     * a large placeholder, splits it and re-reserves parts as MEM_PHYSICAL with
     * MEM_REPLACE_PLACEHOLDER): its slots are already mappable. */
    if (addr) {
        uint64_t idx;
        region_t *r = find_region(addr, &idx);
        if (r && ((uintptr_t)addr & (PG - 1)) == 0 && idx + (size + PG - 1) / PG <= r->pages) {
            /* The title split this range out itself: mirror the boundary. */
            span_mark(r, idx, (size + PG - 1) / PG);
            p = addr;
            goto out;
        }
    }
    if (!resolve()) goto out;
    if (nregions >= MAX_REGIONS) {
        static volatile LONG full;
        VS_LOG_ONCE_PER_POW2(full, "xmem: placeholder region table full (%u regions); reserve %#llx fails",
                             MAX_REGIONS, (unsigned long long)size);
        goto out;
    }
    size = (size + PG - 1) & ~(PG - 1);
    p = p_va2(NULL, addr, (SIZE_T)size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
    if (!p) {
        vs_log("xmem: placeholder reserve %#llx failed err=%lu", (unsigned long long)size, GetLastError());
        goto out;
    }
    region_t *r = &regions[nregions];
    r->pages = size / PG;
    r->slot = VirtualAlloc(NULL, (SIZE_T)(r->pages * sizeof(uint32_t)), MEM_RESERVE | MEM_COMMIT,
                           PAGE_READWRITE);
    r->capspans = 64;
    r->spans = r->slot ? HeapAlloc(GetProcessHeap(), 0, r->capspans * sizeof *r->spans) : NULL;
    if (r->spans) {
        r->spans[0].start = 0;
        r->spans[0].len = (uint32_t)r->pages;
        r->spans[0].view = 0;
        r->nspans = 1;
    }
    if (!r->slot || !r->spans) {
        VirtualFree(p, 0, MEM_RELEASE);
        p = NULL;
        goto out;
    }
    memset(r->slot, 0xff, (size_t)(r->pages * sizeof(uint32_t)));
    r->base = p;
    nregions++;
out:
    ReleaseSRWLockExclusive(&lock);
    return p;
}

static region_t *find_region(const uint8_t *va, uint64_t *idx) {
    for (uint32_t i = 0; i < nregions; i++) {
        region_t *r = &regions[i];
        if (va >= r->base && va < r->base + r->pages * PG) {
            *idx = (uint64_t)(va - r->base) / PG;
            return r;
        }
    }
    return NULL;
}

static chunk_t *new_chunk(void) {
    if (nchunks >= MAX_CHUNKS) return NULL;
    chunk_t *c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *c);
    if (!c) return NULL;
    uint64_t bytes = CHUNK_PAGES * PG;
    c->section = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT,
                                    (DWORD)(bytes >> 32), (DWORD)bytes, NULL);
    c->view = c->section ? MapViewOfFile(c->section, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)bytes) : NULL;
    if (!c->view) {
        vs_log("xmem: physical chunk creation failed err=%lu", GetLastError());
        if (c->section) CloseHandle(c->section);
        HeapFree(GetProcessHeap(), 0, c);
        return NULL;
    }
    c->nfree = CHUNK_PAGES;
    chunks[nchunks++] = c;
    if (GetEnvironmentVariableA("VISPOT_SMAPS_OWNERS", NULL, 0))
        vs_log("xmem: physical backing view %p", (void *)c->view);
    return c;
}

static void note_gpu_referenced(uint64_t pfn, const char *what, void *caller);
static int alloc_page(uint32_t *out) {
    for (;;) {
        for (uint32_t ci = 0; ci < nchunks; ci++) {
            chunk_t *c = chunks[ci];
            if (!c->nfree) continue;
            for (uint32_t w = 0; w < CHUNK_PAGES / 64; w++) {
                if (c->used[w] == ~0ull) continue;
                uint32_t b = (uint32_t)__builtin_ctzll(~c->used[w]);
                uint32_t i = w * 64 + b;
                c->used[w] |= 1ull << b;
                c->nfree--;
                if (c->dirty[w] & (1ull << b)) {
                    note_gpu_referenced((uint64_t)ci * CHUNK_PAGES + i, "handed out (zeroed) again",
                                        __builtin_return_address(0));
                    memset(c->view + (uint64_t)i * PG, 0, (size_t)PG);
                }
                c->dirty[w] |= 1ull << b;
                *out = ci * CHUNK_PAGES + i;
                return 1;
            }
        }
        if (!new_chunk()) return 0;
    }
}

static int page_valid(uint64_t pfn) {
    uint64_t ci = pfn / CHUNK_PAGES, i = pfn % CHUNK_PAGES;
    return ci < nchunks && (chunks[ci]->used[i / 64] & (1ull << (i % 64)));
}

/* ---- GPU references (diagnostics) ------------------------------------------
 * d3d12_xs counts, per physical page, the live GPU placements (backend
 * buffers over a chunk view or a VA import) that address it. On the console
 * the GPU follows the page tables, so a placement never outlives the mapping
 * it was made for; here it addresses the pages it was created over. A page
 * freed or handed out again while still referenced means GPU work through
 * that placement can write into memory the title now uses for something else
 * (analysis/story-loading.md section 11). */
static LONG gpu_ref_of(uint64_t pfn) {
    if (pfn / CHUNK_PAGES >= nchunks) return 0;
    volatile LONG *r = chunks[pfn / CHUNK_PAGES]->gpu_refs;
    return r ? r[pfn % CHUNK_PAGES] : 0;
}
void phys_gpu_ref(const uint32_t *pfns, uint64_t n, int delta) {
    for (uint64_t k = 0; k < n; k++) {
        uint64_t pfn = pfns[k];
        if (pfn == UINT32_MAX || pfn / CHUNK_PAGES >= nchunks) continue;
        chunk_t *c = chunks[pfn / CHUNK_PAGES];
        if (!c->gpu_refs) {
            volatile LONG *a = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CHUNK_PAGES * sizeof *a);
            if (!a) continue;
            if (InterlockedCompareExchangePointer((void *volatile *)&c->gpu_refs, (void *)a, NULL))
                HeapFree(GetProcessHeap(), 0, (void *)a);
        }
        InterlockedAdd(&c->gpu_refs[pfn % CHUNK_PAGES], delta);
    }
}
static void note_gpu_referenced(uint64_t pfn, const char *what, void *caller) {
    LONG refs = gpu_ref_of(pfn);
    if (refs <= 0) return;
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 64 || vs_should_log(k))
        vs_log("xmem: page %#llx %s while %ld live GPU placement(s) still address it (caller %p) #%ld",
               (unsigned long long)pfn, what, (long)refs, caller, (long)k);
}

int phys_alloc_pages(uint64_t *count, uint64_t *pfns) {
    if (!count || !pfns) return 0;
    AcquireSRWLockExclusive(&lock);
    uint64_t want = *count, got = 0;
    for (; got < want; got++) {
        uint32_t p;
        if (!alloc_page(&p)) break;
        pfns[got] = p;
    }
    *count = got;
    ReleaseSRWLockExclusive(&lock);
    if (got != want)
        vs_log("xmem: physical allocation short: %llu of %llu pages", (unsigned long long)got,
               (unsigned long long)want);
    return got == want;
}

typedef int (WINAPI *discard_fn)(void *, SIZE_T);
static discard_fn unix_discard;
static discard_fn discard_shared(void);

/* Caller holds lock and has observed zero guest aliases. The chunk view is
 * shared and permanent. MADV_REMOVE punches its file offset with KEEP_SIZE. */
static void release_page(chunk_t *c, uint32_t i) {
    uint32_t word = i / 64;
    uint64_t bit = 1ull << (i % 64);
    if (!(c->imported[word] & bit) && (c->dirty[word] & bit) && !(c->guard[word] & bit)) {
        discard_fn discard = unix_discard;
        if (discard) {
            int err = discard(c->view + (uint64_t)i * PG, (SIZE_T)PG);
            if (!err) c->dirty[word] &= ~bit;
            else {
                static volatile LONG failures;
                VS_LOG_ONCE_PER_POW2(failures, "xmem: physical backing hole punch failed (%d)", err);
            }
        }
    }
    c->used[word] &= ~bit;
    c->nfree++;
}

/* A map operation can temporarily remove and restore part of a view. Finish
 * pending frees only after all of its remaps, while the map lock is held. */
static void finish_pending_frees(void) {
    if (!pending_unmap) return;
    pending_unmap = FALSE;
    for (uint32_t ci = 0; pending_frees && ci < nchunks; ci++) {
        chunk_t *c = chunks[ci];
        for (uint32_t w = 0; w < CHUNK_PAGES / 64; w++) {
            uint64_t pending = c->free_pending[w];
            while (pending) {
                uint32_t b = (uint32_t)__builtin_ctzll(pending);
                uint64_t bit = 1ull << b;
                pending &= ~bit;
                uint32_t i = w * 64 + b;
                if (c->maps[i]) continue;
                c->free_pending[w] &= ~bit;
                pending_frees--;
                release_page(c, i);
            }
        }
    }
}

int phys_free_pages(uint64_t *count, const uint64_t *pfns) {
    if (!count || !pfns) return 0;
    discard_shared();
    for (int tries = 0;; tries++) {
        AcquireSRWLockExclusive(&lock);
        uint32_t owners[GUARD_OWNERS];
        size_t no = 0;
        for (uint64_t k = 0; guarded_pages && k < *count && no < GUARD_OWNERS; k++)
            if (page_guarded(pfns[k])) no = add_owner(owners, no, GUARD_OWNERS, pfns[k]);
        if (!no || tries >= 64) break;
        ReleaseSRWLockExclusive(&lock);
        run_guard_hook(owners, no);
    }
    uint64_t freed = 0, before = deferred_frees;
    for (uint64_t k = 0; k < *count; k++) {
        if (!page_valid(pfns[k])) continue;
        chunk_t *c = chunks[pfns[k] / CHUNK_PAGES];
        uint32_t i = (uint32_t)(pfns[k] % CHUNK_PAGES);
        freed++;
        note_gpu_referenced(pfns[k], c->maps[i] ? "freed (still mapped)" : "freed",
                            __builtin_return_address(0));
        if (c->maps[i]) {
            /* Still mapped at some VA: the console never hands out (and zeroes)
             * a page that is still mapped. Handing it out again here zeroed
             * live title objects through the old mapping (story-loading CPU
             * crashes, analysis/story-loading.md section 11). It returns to
             * the free pool when its last mapping goes. */
            if (!(c->free_pending[i / 64] & (1ull << (i % 64)))) {
                c->free_pending[i / 64] |= 1ull << (i % 64);
                pending_frees++;
                deferred_frees++;
            }
            continue;
        }
        release_page(c, i);
    }
    static LONG deferring_calls;
    if (deferred_frees != before && (++deferring_calls <= 8 || vs_should_log(deferring_calls)))
        vs_log("xmem: %llu pages freed while still mapped (deferred until unmapped; %llu pending)",
               (unsigned long long)deferred_frees, (unsigned long long)pending_frees);
    int ok = freed == *count;
    *count = freed;
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

/* ---- span bookkeeping ---------------------------------------------------- */
static uint32_t span_find(region_t *r, uint64_t idx) { /* span containing idx */
    uint32_t lo = 0, hi = r->nspans;
    while (hi - lo > 1) {
        uint32_t mid = (lo + hi) / 2;
        if (r->spans[mid].start <= idx) lo = mid; else hi = mid;
    }
    return lo;
}

static int span_insert(region_t *r, uint32_t at, uint32_t start, uint32_t len, uint8_t view) {
    if (r->nspans == r->capspans) {
        void *n = HeapReAlloc(GetProcessHeap(), 0, r->spans, r->capspans * 2 * sizeof *r->spans);
        if (!n) return 0;
        r->spans = n;
        r->capspans *= 2;
    }
    memmove(&r->spans[at + 1], &r->spans[at], (r->nspans - at) * sizeof *r->spans);
    r->spans[at].start = start;
    r->spans[at].len = len;
    r->spans[at].view = view;
    r->nspans++;
    return 1;
}

/* Bookkeeping-only split of the free span containing [a, a+n) at its edges
 * (the real placeholder was already split by the title). */
static void span_mark(region_t *r, uint64_t a, uint64_t n) {
    uint32_t si = span_find(r, a);
    struct span sp = r->spans[si];
    if (sp.view || a + n > (uint64_t)sp.start + sp.len) return;
    uint32_t left = (uint32_t)(a - sp.start), right = sp.len - left - (uint32_t)n;
    if (left) {
        r->spans[si].len = left;
        if (!span_insert(r, ++si, (uint32_t)a, (uint32_t)n, 0)) return;
    } else {
        r->spans[si].len = (uint32_t)n;
    }
    if (right) span_insert(r, si + 1, (uint32_t)(a + n), right, 0);
}

/* Carves [a, a+n) out of the free placeholder span containing it, so that it
 * becomes exactly one placeholder span. Returns its span index or -1. */
static int64_t carve(region_t *r, uint64_t a, uint64_t n) {
    uint32_t si = span_find(r, a);
    struct span sp = r->spans[si];
    if (sp.view || a + n > (uint64_t)sp.start + sp.len) return -1;
    if (a == sp.start && n == sp.len) return si;
    /* May fail if the title split this memory itself in ways we did not see;
     * map_run then falls back to per-page splitting. */
    VirtualFree(r->base + a * PG, (SIZE_T)(n * PG), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    uint32_t left = (uint32_t)(a - sp.start), right = sp.len - left - (uint32_t)n;
    if (left) {
        r->spans[si].len = left;
        if (!span_insert(r, ++si, (uint32_t)a, (uint32_t)n, 0)) return -1;
    } else {
        r->spans[si].len = (uint32_t)n;
    }
    if (right && !span_insert(r, si + 1, (uint32_t)(a + n), right, 0)) return -1;
    return si;
}

/* Maps pages [pfn, pfn+n) of one chunk over free slots [idx, idx+n). */
static int map_run(region_t *r, uint64_t idx, uint64_t pfn, uint64_t n) {
    int64_t si = carve(r, idx, n);
    if (si < 0) return 0;
    uint8_t *va = r->base + idx * PG;
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
    void *v = p_mv3(c->section, GetCurrentProcess(), va, (pfn % CHUNK_PAGES) * PG, (SIZE_T)(n * PG),
                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    if (v != va && n > 1) {
        /* Real placeholders differ from our bookkeeping: map page by page. */
        static volatile LONG warned;
        if (InterlockedIncrement(&warned) <= 4)
            vs_log("xmem: %llu-page view at %p not possible (err=%lu); mapping per page", (unsigned long long)n,
                   (void *)va, GetLastError());
        /* Record each successful map before trying the next one. */
        for (uint64_t k = 0; k < n; k++)
            if (!map_run(r, idx + k, pfn + k, 1)) return 0;
        return 1;
    }
    if (v != va) {
        vs_log("xmem: map %llu page(s) %#llx at %p failed err=%lu", (unsigned long long)n,
               (unsigned long long)pfn, (void *)va, GetLastError());
        return 0;
    }
    r->spans[si].view = 1;
    for (uint64_t k = 0; k < n; k++) {
        r->slot[idx + k] = (uint32_t)(pfn + k);
        note_mapped(pfn + k, va + k * PG, __builtin_return_address(0));
    }
    return 1;
}

/* Unmaps the whole view span si; it becomes a placeholder span. */
static int unmap_span(region_t *r, uint32_t si) {
    struct span *sp = &r->spans[si];
    if (!p_uv2(GetCurrentProcess(), r->base + (uint64_t)sp->start * PG, MEM_PRESERVE_PLACEHOLDER)) {
        vs_log("xmem: unmap %p failed err=%lu", (void *)(r->base + (uint64_t)sp->start * PG), GetLastError());
        return 0;
    }
    sp->view = 0;
    for (uint32_t k = 0; k < sp->len; k++) {
        note_unmapped(r->slot[sp->start + k], r->base + (uint64_t)(sp->start + k) * PG);
        r->slot[sp->start + k] = SLOT_UNSPLIT;
    }
    return 1;
}

/* Makes slot idx free (unmapping its view; other pages of a multi-page view
 * are remapped as single-page views). */
static int free_slot(region_t *r, uint64_t idx) {
    if (r->slot[idx] == SLOT_UNSPLIT) return 1;
    uint32_t si = span_find(r, idx);
    struct span sp = r->spans[si];
    uint32_t first = r->slot[sp.start];
    if (!unmap_span(r, si)) return 0;
    int ok = 1;
    for (uint32_t k = 0; k < sp.len && ok; k++)
        if (sp.start + k != idx) ok = map_run(r, sp.start + k, (uint64_t)first + k, 1);
    return ok;
}

/* Maps (pfn != NO_PAGE) or unmaps one 64 KiB slot. Caller holds the lock. */
static int map_slot(region_t *r, uint64_t idx, uint64_t pfn) {
    if (r->slot[idx] != SLOT_UNSPLIT && r->slot[idx] == pfn) return 1;
    if (!free_slot(r, idx)) return 0;
    if (pfn == PHYS_NO_PAGE) return 1;
    if (!page_valid(pfn)) {
        vs_log("xmem: map %p: invalid page %#llx", (void *)(r->base + idx * PG), (unsigned long long)pfn);
        return 0;
    }
    return map_run(r, idx, pfn, 1);
}

/* Length of the run at k that maps as one view: free slots within one
 * placeholder span, consecutive valid pages in one chunk. */
static uint64_t fast_run(region_t *r, uint64_t idx, const uint64_t *pfns, uint64_t k, uint64_t count) {
    uint32_t si = span_find(r, idx + k);
    uint64_t end = (uint64_t)r->spans[si].start + r->spans[si].len;
    uint64_t m = 0;
    while (k + m < count && idx + k + m < end && r->slot[idx + k + m] == SLOT_UNSPLIT &&
           page_valid(pfns[k + m]) && pfns[k + m] == pfns[k] + m &&
           pfns[k + m] / CHUNK_PAGES == pfns[k] / CHUNK_PAGES)
        m++;
    return m;
}


/* ---- Map-change log --------------------------------------------------------
 * Every VA range whose page mapping changed (map, remap, unmap), in order, so
 * d3d12_xs residency re-checks only the textures over changed pages. A ring:
 * a reader that falls behind more than MAPLOG entries is told to re-check
 * everything. Written under `lock` (exclusive), read under it (shared). */
#define MAPLOG 8192u
static struct { uintptr_t va; uint64_t len; } maplog[MAPLOG];
static uint64_t maplog_seq;               /* entries ever written */
static volatile uint64_t maplog_reported; /* entries a reader has seen (never merged into) */
static volatile LONG64 map_gen;           /* bumped by every change, merged or not */
uint64_t phys_map_generation(void) { return (uint64_t)map_gen; }
static void maplog_note(const void *va, uint64_t len) {
    InterlockedIncrement64(&map_gen);
    uint64_t last = maplog_seq - 1;
    if (maplog_seq > maplog_reported && maplog[last % MAPLOG].va + maplog[last % MAPLOG].len == (uintptr_t)va) {
        maplog[last % MAPLOG].len += len; /* contiguous with the previous entry */
        return;
    }
    maplog[maplog_seq % MAPLOG].va = (uintptr_t)va;
    maplog[maplog_seq % MAPLOG].len = len;
    maplog_seq++;
}
size_t phys_map_changes(uint64_t *seq, uintptr_t *va, uint64_t *len, size_t cap) {
    AcquireSRWLockShared(&lock);
    uint64_t from = *seq, to = maplog_seq;
    size_t n = 0;
    if (to - from > MAPLOG || from > to) {
        *seq = to;
        ReleaseSRWLockShared(&lock);
        return SIZE_MAX; /* overflowed: everything may have changed */
    }
    for (uint64_t i = from; i < to && n < cap; i++, n++) {
        va[n] = maplog[i % MAPLOG].va;
        len[n] = maplog[i % MAPLOG].len;
    }
    *seq = from + n;
    if (*seq > maplog_reported) maplog_reported = *seq; /* (one reader: d3d12_xs residency) */
    ReleaseSRWLockShared(&lock);
    return n;
}

int phys_map(void *va, uint64_t count, const uint64_t *pfns) {
    int ok = 1;
    uint64_t idx;
    region_t *r;
    for (int tries = 0;; tries++) {
        AcquireSRWLockExclusive(&lock);
        r = find_region(va, &idx);
        if (!r || ((uintptr_t)va & (PG - 1)) || idx + count > r->pages) {
            vs_log("xmem: map %p x%llu outside MEM_PHYSICAL reservations", va, (unsigned long long)count);
            ok = 0;
            break;
        }
        /* Pages leaving or joining these slots must not be guarded, nor any
         * page sharing a view with a changed slot (fragmenting a view remaps
         * its other pages). */
        uint32_t owners[GUARD_OWNERS];
        size_t no = 0;
        for (uint64_t k = 0; guarded_pages && k < count && no < GUARD_OWNERS; k++) {
            uint32_t old = r->slot[idx + k];
            if (pfns && old == pfns[k]) continue; /* unchanged */
            if (old != SLOT_UNSPLIT) no = span_owners(r, idx + k, owners, no);
            if (pfns && pfns[k] != PHYS_NO_PAGE && page_guarded(pfns[k]))
                no = add_owner(owners, no, GUARD_OWNERS, pfns[k]);
        }
        if (!no || tries >= 64) break;
        ReleaseSRWLockExclusive(&lock);
        run_guard_hook(owners, no);
    }
    for (uint64_t k = 0; ok && k < count;) {
        uint64_t i = idx + k;
        if (r->slot[i] != SLOT_UNSPLIT) {
            if (pfns && r->slot[i] == pfns[k]) { k++; continue; } /* unchanged */
            uint32_t si = span_find(r, i);
            struct span sp = r->spans[si];
            if (sp.start == i && k + sp.len <= count) {
                /* Whole view unmapped or replaced: one unmap call. */
                ok = unmap_span(r, si);
                if (!pfns) { k += sp.len; continue; }
            } else {
                ok = map_slot(r, i, pfns ? pfns[k] : PHYS_NO_PAGE); /* fragments the view */
                k++;
                continue;
            }
        }
        if (!ok) break;
        uint64_t m = pfns ? fast_run(r, idx, pfns, k, count) : 0;
        if (m >= 2) {
            ok = map_run(r, i, pfns[k], m);
            k += m;
            continue;
        }
        ok = map_slot(r, i, pfns ? pfns[k] : PHYS_NO_PAGE);
        k++;
    }
    if (r && count && idx + count <= r->pages) maplog_note(va, count * PG);
    finish_pending_frees();
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

int phys_map_scatter(void *const *vas, uint64_t count, const uint64_t *pfns) {
    for (int tries = 0;; tries++) {
        AcquireSRWLockExclusive(&lock);
        uint32_t owners[GUARD_OWNERS];
        size_t no = 0;
        for (uint64_t k = 0; guarded_pages && k < count && no < GUARD_OWNERS; k++) {
            uint64_t idx;
            region_t *r = find_region(vas[k], &idx);
            if (r && r->slot[idx] != SLOT_UNSPLIT && !(pfns && r->slot[idx] == pfns[k]))
                no = span_owners(r, idx, owners, no);
            if (pfns && pfns[k] != PHYS_NO_PAGE && page_guarded(pfns[k]))
                no = add_owner(owners, no, GUARD_OWNERS, pfns[k]);
        }
        if (!no || tries >= 64) break;
        ReleaseSRWLockExclusive(&lock);
        run_guard_hook(owners, no);
    }
    int ok = 1;
    for (uint64_t k = 0; ok && k < count; k++) {
        uint64_t idx;
        region_t *r = find_region(vas[k], &idx);
        if (!r || ((uintptr_t)vas[k] & (PG - 1))) {
            vs_log("xmem: scatter map %p outside MEM_PHYSICAL reservations", vas[k]);
            ok = 0;
            break;
        }
        ok = map_slot(r, idx, pfns ? pfns[k] : PHYS_NO_PAGE);
        maplog_note(vas[k], PG);
    }
    finish_pending_frees();
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

uint64_t phys_pages_in_use(void) {
    AcquireSRWLockShared(&lock);
    uint64_t n = 0;
    for (uint32_t i = 0; i < nchunks; i++) n += CHUNK_PAGES - chunks[i]->nfree;
    ReleaseSRWLockShared(&lock);
    return n;
}

void phys_stats(uint64_t *used_pages, uint64_t *total_pages, uint64_t *pending_free_pages) {
    AcquireSRWLockShared(&lock);
    uint64_t used = 0;
    for (uint32_t i = 0; i < nchunks; i++) used += CHUNK_PAGES - chunks[i]->nfree;
    if (used_pages) *used_pages = used;
    if (total_pages) *total_pages = (uint64_t)nchunks * CHUNK_PAGES;
    if (pending_free_pages) *pending_free_pages = pending_frees;
    ReleaseSRWLockShared(&lock);
}

/* Forward bytes with a single mapping state in an xmem reservation.
 * A protected mapped view is still committed. Outside xmem, use VirtualQuery. */
uint64_t phys_backing_span(const void *va, BOOL *mapped) {
    AcquireSRWLockShared(&lock);
    uint64_t index, bytes = 0;
    region_t *r = find_region(va, &index);
    if (r) {
        const struct span *span = &r->spans[span_find(r, index)];
        const uint64_t end = (uint64_t)span->start + span->len;
        bytes = end * PG - (uint64_t)((const uint8_t *)va - r->base);
        *mapped = span->view != 0;
    }
    ReleaseSRWLockShared(&lock);
    return bytes;
}

/* VIspot-internal (not an Xbox API): contiguous run of mapped 64 KiB slots
 * containing `va`, so the D3D12 layer can import whole runs as GPU heaps. */
int phys_mapped_run(const void *va, void **base, uint64_t *size) {
    AcquireSRWLockShared(&lock);
    uint64_t idx;
    region_t *r = find_region(va, &idx);
    int ok = r && r->slot[idx] != SLOT_UNSPLIT;
    if (ok) {
        uint32_t left = span_find(r, idx), right = left;
        while (left && r->spans[left - 1].view) left--;
        while (right + 1 < r->nspans && r->spans[right + 1].view) right++;
        const uint64_t lo = r->spans[left].start;
        const uint64_t end = (uint64_t)r->spans[right].start + r->spans[right].len;
        *base = r->base + lo * PG;
        *size = (end - lo) * PG;
    }
    ReleaseSRWLockShared(&lock);
    return ok;
}

/* VIspot-internal: the physical chunk backing `va` and the maximal run of
 * mapped VA pages around it that are consecutive pages of that chunk. The
 * D3D12 layer imports each chunk's permanent whole-chunk view once as a GPU
 * heap and places buffers at the run's chunk offset, instead of importing
 * growing VA runs (overlapping host-pointer imports fail intermittently). */
int phys_contig_run(const void *va, void **chunk_view, uint64_t *chunk_bytes, void **run_va, uint64_t *run_len,
                    uint64_t *run_chunk_off) {
    AcquireSRWLockShared(&lock);
    uint64_t idx;
    region_t *r = find_region(va, &idx);
    int ok = r && r->slot[idx] != SLOT_UNSPLIT && r->slot[idx] / CHUNK_PAGES < nchunks;
    if (ok) {
        const uint32_t pfn = r->slot[idx];
        const uint32_t chunk = pfn / CHUNK_PAGES;
        uint32_t left = span_find(r, idx), right = left;
        uint64_t lo = r->spans[left].start;
        uint64_t end = lo + r->spans[right].len;
        /* A mapped view already covers consecutive pages of one chunk.
         * Only inspect the boundaries between views. */
        while (left && r->spans[left - 1].view && r->slot[lo - 1] / CHUNK_PAGES == chunk &&
               r->slot[lo - 1] + 1 == r->slot[lo])
            lo = r->spans[--left].start;
        while (right + 1 < r->nspans && r->spans[right + 1].view && r->slot[end] / CHUNK_PAGES == chunk &&
               r->slot[end] == r->slot[end - 1] + 1)
            end += r->spans[++right].len;
        *chunk_view = chunks[chunk]->view;
        *chunk_bytes = (uint64_t)CHUNK_PAGES * PG;
        *run_va = r->base + lo * PG;
        *run_len = (end - lo) * PG;
        *run_chunk_off = (uint64_t)(r->slot[lo] % CHUNK_PAGES) * PG;
    }
    ReleaseSRWLockShared(&lock);
    return ok;
}

static void mark_imported(chunk_t *chunk, uint32_t page) {
    chunk->imported[page / 64] |= 1ull << (page % 64);
}

/* The backend caches its host-pointer imports for the device lifetime.
 * Preserve their backing even after the guest removes its last CPU alias. */
HRESULT phys_import(const void *base, uint64_t size, vispot_xmem_import_callback import, void *context) {
    uintptr_t lo = (uintptr_t)base;
    if (!import || !size || size > UINTPTR_MAX - lo) return E_INVALIDARG;
    uintptr_t hi = lo + size;
    AcquireSRWLockExclusive(&lock);
    HRESULT hr = import(context);
    if (SUCCEEDED(hr)) {
        for (uint32_t j = 0; j < nchunks; j++) {
            chunk_t *chunk = chunks[j];
            uintptr_t start = (uintptr_t)chunk->view, end = start + CHUNK_PAGES * PG;
            if (lo >= end || hi <= start) continue;
            uint32_t first = lo > start ? (lo - start) / PG : 0;
            uint32_t last = hi < end ? (hi - start - 1) / PG + 1 : CHUNK_PAGES;
            for (uint32_t i = first; i < last; i++) mark_imported(chunk, i);
        }
        for (uint32_t j = 0; j < nregions; j++) {
            region_t *r = &regions[j];
            uintptr_t start = (uintptr_t)r->base, end = start + r->pages * PG;
            if (lo >= end || hi <= start) continue;
            uint64_t first = lo > start ? (lo - start) / PG : 0;
            uint64_t last = hi < end ? (hi - start - 1) / PG + 1 : r->pages;
            for (uint64_t i = first; i < last; i++) {
                uint32_t pfn = r->slot[i];
                if (pfn != SLOT_UNSPLIT) mark_imported(chunks[pfn / CHUNK_PAGES], pfn % CHUNK_PAGES);
            }
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return hr;
}

/* VIspot-internal: the page number mapped at each of `pages` 64 KiB pages from
 * va (UINT32_MAX where nothing is mapped). Returns how many are mapped. */
uint64_t phys_pages_of(const void *va, uint64_t pages, uint32_t *pfns) {
    uint64_t mapped = 0, k = 0;
    AcquireSRWLockShared(&lock);
    while (k < pages) {
        uint64_t idx;
        region_t *r = find_region((const uint8_t *)va + k * PG, &idx);
        if (!r) {
            pfns[k++] = UINT32_MAX;
            continue;
        }
        for (; k < pages && idx < r->pages; k++, idx++) {
            pfns[k] = r->slot[idx];
            mapped += r->slot[idx] != SLOT_UNSPLIT;
        }
    }
    ReleaseSRWLockShared(&lock);
    return mapped;
}

/* VIspot-internal (diagnostics): state of page `pfn`: bit 0 allocated, bit 1
 * freed by the title while still mapped, bits 8.. VA mappings, bits 24.. live
 * GPU placements (both saturated at 0xffff / 0xff). */
uint32_t phys_page_state(uint64_t pfn) {
    AcquireSRWLockShared(&lock);
    uint32_t st = 0;
    if (pfn / CHUNK_PAGES < nchunks) {
        chunk_t *c = chunks[pfn / CHUNK_PAGES];
        uint32_t i = (uint32_t)(pfn % CHUNK_PAGES);
        LONG g = gpu_ref_of(pfn);
        st = page_valid(pfn) | (c->free_pending[i / 64] >> (i % 64) & 1) << 1 |
             (uint32_t)c->maps[i] << 8 | (uint32_t)(g > 0xff ? 0xff : g < 0 ? 0 : g) << 24;
    }
    ReleaseSRWLockShared(&lock);
    return st;
}

/* 1 when every 64 KiB page of [va, va+size) is mapped and no two of them are
 * the same physical page (a VA import of the span then holds no aliased
 * page, which made the NVIDIA driver fault). */
int phys_pages_unaliased(const void *va, uint64_t size) {
    const uint8_t *lo = (const uint8_t *)((uintptr_t)va & ~(uintptr_t)(PG - 1));
    const uint8_t *hi = (const uint8_t *)(((uintptr_t)va + size + PG - 1) & ~(uintptr_t)(PG - 1));
    uint64_t n = (uint64_t)(hi - lo) / PG;
    if (!n || n > 4096) return 0;
    uint32_t *s = HeapAlloc(GetProcessHeap(), 0, n * sizeof *s);
    if (!s) return 0;
    int ok = 1;
    AcquireSRWLockShared(&lock);
    for (uint64_t k = 0; k < n && ok; k++) {
        uint64_t idx;
        region_t *r = find_region(lo + k * PG, &idx);
        ok = r && r->slot[idx] != SLOT_UNSPLIT;
        if (ok) s[k] = r->slot[idx];
    }
    ReleaseSRWLockShared(&lock);
    for (uint64_t a = 0; a < n && ok; a++)
        for (uint64_t b = a + 1; b < n && ok; b++) ok = s[a] != s[b];
    HeapFree(GetProcessHeap(), 0, s);
    return ok;
}

/* VIspot-internal: maps `count` 64 KiB pages at dst onto the physical pages
 * currently mapped at src (unmapping dst pages whose source page is not
 * mapped). Used for the D3D12.X queue page-mapping update, which points GPU
 * virtual pages at pages of a registered pool. src == NULL unmaps. */
int phys_alias(void *dst, const void *src, uint64_t count) {
    uint64_t *pfns = NULL;
    if (src) {
        pfns = HeapAlloc(GetProcessHeap(), 0, count * sizeof *pfns);
        if (!pfns) return 0;
        AcquireSRWLockShared(&lock);
        for (uint64_t k = 0; k < count; k++) {
            uint64_t idx;
            region_t *r = find_region((const uint8_t *)src + k * PG, &idx);
            pfns[k] = r && r->slot[idx] != SLOT_UNSPLIT ? r->slot[idx] : PHYS_NO_PAGE;
        }
        ReleaseSRWLockShared(&lock);
    }
    int ok = phys_map(dst, count, pfns);
    HeapFree(GetProcessHeap(), 0, pfns);
    return ok;
}

typedef struct {
    uint64_t pfn;
    size_t index;
} requested_page;

static int compare_pages(const void *left, const void *right) {
    const requested_page *a = left, *b = right;
    return (a->pfn > b->pfn) - (a->pfn < b->pfn);
}

static size_t first_requested_page(const requested_page *sorted, size_t count, uint64_t pfn) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sorted[mid].pfn < pfn) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

HRESULT phys_access_pages(const uint64_t *indices, size_t count,
                          vispot_xmem_page_callback callback, void *context) {
    requested_page local_sorted[8], *sorted = local_sorted;
    void *local_pages[8], **pages = local_pages;
    vispot_xmem_alias local_aliases[16], *aliases = local_aliases;
    size_t alias_count = 0, capacity = ARRAYSIZE(local_aliases);
    HANDLE heap = GetProcessHeap();
    HRESULT hr = E_OUTOFMEMORY;
    if (count > ARRAYSIZE(local_sorted)) {
        if (count > SIZE_MAX / sizeof(*sorted)) return E_INVALIDARG;
        sorted = HeapAlloc(heap, 0, count * sizeof(*sorted));
        pages = HeapAlloc(heap, 0, count * sizeof(*pages));
        if (!sorted || !pages) goto out;
    }

    /* Serialize writes and keep the backing and all aliases stable for the
     * callback. File I/O and decompression happen before acquiring this lock.
     * Guarded pages are restored first: the callback writes through the
     * chunk views and may notify d3d12_xs, which must not need this lock. */
    for (int tries = 0;; tries++) {
        AcquireSRWLockExclusive(&lock);
        uint32_t owners[GUARD_OWNERS];
        size_t no = 0;
        for (size_t i = 0; guarded_pages && i < count && no < GUARD_OWNERS; ++i)
            if (page_valid(indices[i]) && page_guarded(indices[i]))
                no = add_owner(owners, no, GUARD_OWNERS, indices[i]);
        if (!no || tries >= 64) break;
        ReleaseSRWLockExclusive(&lock);
        run_guard_hook(owners, no);
    }
    for (size_t i = 0; i < count; ++i) {
        uint64_t pfn = indices[i];
        if (!page_valid(pfn)) {
            hr = E_INVALIDARG;
            goto unlock;
        }
        pages[i] = chunks[pfn / CHUNK_PAGES]->view + (pfn % CHUNK_PAGES) * PG;
        sorted[i] = (requested_page){pfn, i};
    }
    if (count > 1) qsort(sorted, count, sizeof(*sorted), compare_pages);

    for (uint32_t r = 0; r < nregions; ++r) {
        const region_t *region = &regions[r];
        for (uint32_t s = 0; s < region->nspans; ++s) {
            const struct span *span = &region->spans[s];
            if (!span->view) continue;
            /* Each mapped span holds consecutive physical pages. Search the
             * requested pages by PFN, preserving their scatter order via index. */
            uint64_t first = region->slot[span->start];
            size_t i = first_requested_page(sorted, count, first);
            for (; i < count && sorted[i].pfn < first + span->len; ++i) {
                if (alias_count == capacity) {
                    if (capacity > SIZE_MAX / sizeof(*aliases) / 2) goto unlock;
                    capacity *= 2;
                    vispot_xmem_alias *grown = aliases == local_aliases
                        ? HeapAlloc(heap, 0, capacity * sizeof(*aliases))
                        : HeapReAlloc(heap, 0, aliases, capacity * sizeof(*aliases));
                    if (!grown) goto unlock;
                    if (aliases == local_aliases) memcpy(grown, aliases, alias_count * sizeof(*aliases));
                    aliases = grown;
                }
                aliases[alias_count++] = (vispot_xmem_alias){
                    sorted[i].index, region->base + (span->start + sorted[i].pfn - first) * PG,
                };
            }
        }
    }
    in_page_callback = 1;
    hr = callback(context, pages, aliases, alias_count);
    in_page_callback = 0;

unlock:
    ReleaseSRWLockExclusive(&lock);
out:
    if (aliases != local_aliases) HeapFree(heap, 0, aliases);
    if (pages && pages != local_pages) HeapFree(heap, 0, pages);
    if (sorted && sorted != local_sorted) HeapFree(heap, 0, sorted);
    return hr;
}

/* ---- Reclaim guards ------------------------------------------------------
 * VIspot-internal (d3d12_xs texture_upload.c "Title-memory reclaim"). A
 * guarded page has every mapped alias and its chunk-view page protected:
 * PAGE_READONLY while d3d12_xs verifies that it can rebuild the page exactly,
 * then PAGE_NOACCESS with the backing discarded (madvise MADV_REMOVE through
 * vispot_unix.dll: Wine backs pagefile sections with shmem, and no Win32 call
 * frees a section page). A restore writes the exact bytes through the chunk
 * view while the title's aliases are still inaccessible, then reopens them.
 * Aliases cannot change while a page is guarded: phys_map/_scatter/_free and
 * phys_access_pages hand guarded pages to the guard hook (d3d12_xs restores
 * their owners) before touching them. Lock order: callers (d3d12_xs) may hold
 * their own locks; this lock is innermost and never calls out. */
static int page_guarded(uint64_t pfn) {
    uint64_t ci = pfn / CHUNK_PAGES, i = pfn % CHUNK_PAGES;
    return ci < nchunks && (chunks[ci]->guard[i / 64] >> (i % 64) & 1);
}
static int page_gone(uint64_t pfn) {
    uint64_t i = pfn % CHUNK_PAGES;
    return (int)(chunks[pfn / CHUNK_PAGES]->gone[i / 64] >> (i % 64) & 1);
}
static uint32_t page_owner(uint64_t pfn) {
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
    return c->owner ? c->owner[pfn % CHUNK_PAGES] : 0;
}
static size_t add_owner(uint32_t *owners, size_t n, size_t cap, uint64_t pfn) {
    uint32_t o = page_owner(pfn);
    for (size_t i = 0; i < n; i++)
        if (owners[i] == o) return n;
    if (n < cap) owners[n++] = o;
    return n;
}
static void run_guard_hook(const uint32_t *owners, size_t n) {
    vispot_xmem_guard_hook hook = guard_hook;
    static volatile LONG missing;
    if (hook) hook(owners, n);
    else VS_LOG_ONCE_PER_POW2(missing, "xmem: guarded page touched but no guard hook is registered");
}
static void *chunk_page(uint64_t pfn) { return chunks[pfn / CHUNK_PAGES]->view + (pfn % CHUNK_PAGES) * PG; }

void phys_set_guard_hook(vispot_xmem_guard_hook hook) { guard_hook = hook; }

static BOOL (WINAPI *unix_resident)(const void *, SIZE_T, uint64_t *);

static void init_unix_memory(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending = FALSE;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        HMODULE m = LoadLibraryA("vispot_unix.dll");
        BOOL (WINAPI *ready)(void) = m ? (void *)GetProcAddress(m, "VispotUnixReady") : NULL;
        if (ready && ready()) {
            /* VISPOT_XMEM_PUNCH=0 (diagnostics): keep freed physical backing. */
            char v[4];
            if (!(GetEnvironmentVariableA("VISPOT_XMEM_PUNCH", v, sizeof v) == 1 && v[0] == '0'))
                unix_discard = (void *)GetProcAddress(m, "VispotUnixDiscardShared");
            unix_resident = (void *)GetProcAddress(m, "VispotUnixResidentBytes");
        }
        InitOnceComplete(&once, 0, NULL);
    }
}

static discard_fn discard_shared(void) {
    init_unix_memory();
    return unix_discard;
}

BOOL phys_resident_bytes(uint64_t *bytes) {
    init_unix_memory();
    if (!unix_resident) return FALSE;

    /* Chunks and their whole views survive for the process lifetime. */
    const void *views[MAX_CHUNKS];
    AcquireSRWLockShared(&lock);
    uint32_t n = nchunks;
    for (uint32_t i = 0; i < n; i++) views[i] = chunks[i]->view;
    ReleaseSRWLockShared(&lock);

    uint64_t total = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t resident_bytes;
        if (!unix_resident(views[i], CHUNK_PAGES * PG, &resident_bytes)) return FALSE;
        total += resident_bytes;
    }
    *bytes = total;
    return TRUE;
}

BOOL phys_guard_available(void) { return discard_shared() != NULL; }

/* Every mapped title alias of the requested pages (sorted by pfn), via the
 * same span walk as phys_access_pages. Caller holds the lock; *out is freed
 * by the caller. */
static size_t collect_aliases(const requested_page *sorted, size_t count, vispot_xmem_alias **out) {
    size_t n = 0, cap = 64;
    vispot_xmem_alias *v = HeapAlloc(GetProcessHeap(), 0, cap * sizeof *v);
    for (uint32_t r = 0; v && r < nregions; ++r) {
        const region_t *region = &regions[r];
        for (uint32_t s = 0; v && s < region->nspans; ++s) {
            const struct span *span = &region->spans[s];
            if (!span->view) continue;
            uint64_t first = region->slot[span->start];
            for (size_t i = first_requested_page(sorted, count, first); i < count && sorted[i].pfn < first + span->len; ++i) {
                if (n == cap) {
                    vispot_xmem_alias *g = HeapReAlloc(GetProcessHeap(), 0, v, cap * 2 * sizeof *v);
                    if (!g) { HeapFree(GetProcessHeap(), 0, v); v = NULL; break; }
                    v = g;
                    cap *= 2;
                }
                v[n++] = (vispot_xmem_alias){sorted[i].index, region->base + (span->start + sorted[i].pfn - first) * PG};
            }
        }
    }
    *out = v;
    return v ? n : SIZE_MAX;
}

static int protect(void *va, DWORD prot, DWORD *old) {
    DWORD o;
    if (!VirtualProtect(va, (SIZE_T)PG, prot, &o)) {
        vs_log("xmem: guard: VirtualProtect(%p, %#lx) failed err=%lu", va, (unsigned long)prot, GetLastError());
        return 0;
    }
    if (old) *old = o;
    return 1;
}

/* Sets every alias and chunk-view page of pfns[0..n) to prot. Caller holds the lock. */
static int protect_all(const uint64_t *pfns, size_t n, DWORD prot, int views) {
    requested_page local[16], *sorted = n <= 16 ? local : HeapAlloc(GetProcessHeap(), 0, n * sizeof *sorted);
    if (!sorted) return 0;
    for (size_t i = 0; i < n; i++) sorted[i] = (requested_page){pfns[i], i};
    if (n > 1) qsort(sorted, n, sizeof *sorted, compare_pages);
    vispot_xmem_alias *aliases;
    size_t na = collect_aliases(sorted, n, &aliases);
    int ok = na != SIZE_MAX;
    for (size_t i = 0; ok && i < na; i++) ok = protect(aliases[i].address, prot, NULL);
    for (size_t i = 0; ok && views && i < n; i++) ok = protect(chunk_page(pfns[i]), prot, NULL);
    if (aliases) HeapFree(GetProcessHeap(), 0, aliases);
    if (sorted != local) HeapFree(GetProcessHeap(), 0, sorted);
    return ok;
}

/* Guards the `pages` 64 KiB pages mapped at va (owner != 0): every alias and
 * the chunk view become read-only. Fails without changes if any slot is
 * unmapped, any page is already guarded or repeats, or any alias is not
 * plain PAGE_READWRITE. Returns the pages and their chunk-view addresses. */
HRESULT phys_guard(void *va, uint64_t pages, uint32_t owner, uint64_t *pfns, void **views) {
    if (!owner || !pages || ((uintptr_t)va & (PG - 1))) return E_INVALIDARG;
    AcquireSRWLockExclusive(&lock);
    HRESULT hr = S_OK;
    uint64_t idx;
    region_t *r = find_region(va, &idx);
    enum { WHY_NONE, WHY_REGION, WHY_UNMAPPED, WHY_GUARDED, WHY_REPEATED, WHY_PROTECT, WHY_COUNT };
    static volatile LONG why_count[WHY_COUNT];
    static const char *const why_name[WHY_COUNT] = {"", "not in a physical region", "slot unmapped",
                                                    "page already guarded", "page repeated in the range",
                                                    "alias not plain read-write"};
    int why = WHY_NONE;
    if (!r || idx + pages > r->pages) hr = E_INVALIDARG, why = WHY_REGION;
    for (uint64_t k = 0; SUCCEEDED(hr) && k < pages; k++) {
        uint32_t pfn = r->slot[idx + k];
        if (pfn == SLOT_UNSPLIT || !page_valid(pfn)) hr = E_FAIL, why = WHY_UNMAPPED;
        else if (page_guarded(pfn)) hr = E_FAIL, why = WHY_GUARDED;
        for (uint64_t j = 0; SUCCEEDED(hr) && j < k; j++)
            if (pfns[j] == pfn) hr = E_FAIL, why = WHY_REPEATED;
        pfns[k] = pfn;
    }
    /* Only plain read-write title views are guarded (and later reopened). */
    requested_page local[16], *sorted = NULL;
    vispot_xmem_alias *aliases = NULL;
    size_t na = 0;
    if (SUCCEEDED(hr)) {
        sorted = pages <= 16 ? local : HeapAlloc(GetProcessHeap(), 0, pages * sizeof *sorted);
        if (!sorted) hr = E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr)) {
        for (uint64_t k = 0; k < pages; k++) sorted[k] = (requested_page){pfns[k], k};
        if (pages > 1) qsort(sorted, pages, sizeof *sorted, compare_pages);
        na = collect_aliases(sorted, pages, &aliases);
        if (na == SIZE_MAX) hr = E_OUTOFMEMORY;
    }
    for (size_t i = 0; SUCCEEDED(hr) && i < na; i++) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(aliases[i].address, &mbi, sizeof mbi) || mbi.Protect != PAGE_READWRITE ||
            (uint8_t *)mbi.BaseAddress + mbi.RegionSize < (uint8_t *)aliases[i].address + PG)
            hr = E_ACCESSDENIED, why = WHY_PROTECT;
    }
    if (why) {
        LONG n = InterlockedIncrement(&why_count[why]);
        if (vs_should_log(n))
            vs_log("xmem: guard %p x%llu refused: %s (#%ld)", va, (unsigned long long)pages, why_name[why], (long)n);
    }
    if (SUCCEEDED(hr)) {
        size_t done = 0;
        for (; done < na && protect(aliases[done].address, PAGE_READONLY, NULL); done++) {}
        uint64_t vdone = 0;
        if (done == na)
            for (; vdone < pages && protect(chunk_page(pfns[vdone]), PAGE_READONLY, NULL); vdone++) {}
        if (done < na || vdone < pages) { /* undo */
            for (size_t i = 0; i < done; i++) protect(aliases[i].address, PAGE_READWRITE, NULL);
            for (uint64_t k = 0; k < vdone; k++) protect(chunk_page(pfns[k]), PAGE_READWRITE, NULL);
            hr = E_FAIL;
        }
    }
    for (uint64_t k = 0; SUCCEEDED(hr) && k < pages; k++) {
        chunk_t *c = chunks[pfns[k] / CHUNK_PAGES];
        uint32_t i = (uint32_t)(pfns[k] % CHUNK_PAGES);
        if (!c->owner) c->owner = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CHUNK_PAGES * sizeof *c->owner);
        if (c->owner) c->owner[i] = owner;
        c->guard[i / 64] |= 1ull << (i % 64);
        views[k] = chunk_page(pfns[k]);
        InterlockedIncrement(&guarded_pages);
    }
    if (aliases) HeapFree(GetProcessHeap(), 0, aliases);
    if (sorted && sorted != local) HeapFree(GetProcessHeap(), 0, sorted);
    ReleaseSRWLockExclusive(&lock);
    return hr;
}

/* Guarded (read-only) pages become inaccessible and their backing is freed. */
HRESULT phys_guard_discard(const uint64_t *pfns, uint64_t n) {
    discard_fn discard = discard_shared();
    if (!discard) return E_NOTIMPL;
    AcquireSRWLockExclusive(&lock);
    HRESULT hr = S_OK;
    for (uint64_t k = 0; k < n && SUCCEEDED(hr); k++)
        if (!page_valid(pfns[k]) || !page_guarded(pfns[k]) || page_gone(pfns[k])) hr = E_INVALIDARG;
    if (SUCCEEDED(hr) && !protect_all(pfns, (size_t)n, PAGE_NOACCESS, 1)) {
        protect_all(pfns, (size_t)n, PAGE_READONLY, 1);
        hr = E_FAIL;
    }
    for (uint64_t k = 0; SUCCEEDED(hr) && k < n; k++) {
        int e = discard(chunk_page(pfns[k]), (SIZE_T)PG);
        if (e) {
            static volatile LONG failures;
            VS_LOG_ONCE_PER_POW2(failures, "xmem: guard: discard of page %#llx failed (%d)", (unsigned long long)pfns[k], e);
            /* Its data is still there; the caller restores it unchanged. */
            hr = E_FAIL;
            break;
        }
        uint32_t i = (uint32_t)(pfns[k] % CHUNK_PAGES);
        chunks[pfns[k] / CHUNK_PAGES]->gone[i / 64] |= 1ull << (i % 64);
    }
    ReleaseSRWLockExclusive(&lock);
    return hr;
}

/* Ends the guard of pfns[0..n): discarded pages get data[k * 64 KiB ..] first,
 * written through the chunk view while the title aliases are still
 * inaccessible; then every alias and view is read-write again. data may be
 * NULL only if no page was discarded. */
HRESULT phys_guard_release(const uint64_t *pfns, uint64_t n, const uint8_t *data) {
    AcquireSRWLockExclusive(&lock);
    HRESULT hr = S_OK;
    for (uint64_t k = 0; k < n && SUCCEEDED(hr); k++)
        if (!page_valid(pfns[k]) || !page_guarded(pfns[k]) || (page_gone(pfns[k]) && !data)) hr = E_INVALIDARG;
    /* PHYS_ZERO_DATA: the pages were all zero; their discarded backing reads
     * as zeros (a shmem hole), so nothing is written. */
    for (uint64_t k = 0; SUCCEEDED(hr) && data != PHYS_ZERO_DATA && k < n; k++)
        if (page_gone(pfns[k])) {
            if (!protect(chunk_page(pfns[k]), PAGE_READWRITE, NULL)) { hr = E_FAIL; break; }
            memcpy(chunk_page(pfns[k]), data + k * PG, (size_t)PG);
        }
    if (SUCCEEDED(hr) && !protect_all(pfns, (size_t)n, PAGE_READWRITE, 1)) hr = E_FAIL;
    for (uint64_t k = 0; SUCCEEDED(hr) && k < n; k++) {
        chunk_t *c = chunks[pfns[k] / CHUNK_PAGES];
        uint32_t i = (uint32_t)(pfns[k] % CHUNK_PAGES);
        c->guard[i / 64] &= ~(1ull << (i % 64));
        c->gone[i / 64] &= ~(1ull << (i % 64));
        if (c->owner) c->owner[i] = 0;
        InterlockedDecrement(&guarded_pages);
    }
    ReleaseSRWLockExclusive(&lock);
    return hr;
}

/* Owners of guarded pages in [va, va + len), a title VA range or chunk
 * views. Inside a phys_access_pages callback none can be guarded (its pages
 * were restored first) and the lock is held, so it reports none. */
size_t phys_guard_owners(const void *va, uint64_t len, uint32_t *owners, size_t cap) {
    if (!guarded_pages || in_page_callback || !len || (uintptr_t)va > UINTPTR_MAX - len) return 0;
    size_t n = 0;
    const uint8_t *p = (const uint8_t *)((uintptr_t)va & ~(PG - 1)), *end = (const uint8_t *)va + len;
    AcquireSRWLockShared(&lock);
    for (; p < end && n < cap; p += PG) {
        uint64_t idx, pfn = PHYS_NO_PAGE;
        region_t *r = find_region(p, &idx);
        if (r) {
            if (r->slot[idx] != SLOT_UNSPLIT) pfn = r->slot[idx];
        } else {
            for (uint32_t ci = 0; ci < nchunks; ci++)
                if (p >= chunks[ci]->view && p < chunks[ci]->view + CHUNK_PAGES * PG) {
                    pfn = (uint64_t)ci * CHUNK_PAGES + (uint64_t)(p - chunks[ci]->view) / PG;
                    break;
                }
        }
        if (pfn != PHYS_NO_PAGE && page_valid(pfn) && page_guarded(pfn)) n = add_owner(owners, n, cap, pfn);
    }
    ReleaseSRWLockShared(&lock);
    return n;
}

/* Diagnostics: distinct physical pages mapped under n title VA ranges, and
 * pages in use / guarded / discarded overall. */
uint64_t phys_distinct_pages(const void *const *vas, const uint64_t *sizes, size_t n, uint64_t *stats) {
    uint64_t *seen = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((size_t)MAX_CHUNKS * CHUNK_PAGES / 64) * 8);
    if (!seen) return 0;
    uint64_t distinct = 0;
    AcquireSRWLockShared(&lock);
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = (const uint8_t *)((uintptr_t)vas[i] & ~(PG - 1)), *end = (const uint8_t *)vas[i] + sizes[i];
        for (; p < end; p += PG) {
            uint64_t idx;
            region_t *r = find_region(p, &idx);
            if (!r || r->slot[idx] == SLOT_UNSPLIT) continue;
            uint32_t pfn = r->slot[idx];
            if (!(seen[pfn / 64] >> (pfn % 64) & 1)) seen[pfn / 64] |= 1ull << (pfn % 64), distinct++;
        }
    }
    if (stats) {
        stats[0] = stats[1] = stats[2] = 0;
        for (uint32_t c = 0; c < nchunks; c++) {
            stats[0] += CHUNK_PAGES - chunks[c]->nfree;
            for (uint32_t w = 0; w < CHUNK_PAGES / 64; w++)
                stats[1] += (uint64_t)__builtin_popcountll(chunks[c]->guard[w]),
                stats[2] += (uint64_t)__builtin_popcountll(chunks[c]->gone[w]);
        }
    }
    ReleaseSRWLockShared(&lock);
    HeapFree(GetProcessHeap(), 0, seen);
    return distinct;
}
