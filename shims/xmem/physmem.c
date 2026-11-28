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
    uint64_t dirty[CHUNK_PAGES / 64]; /* page has been handed out before */
    uint32_t nfree;
    uint8_t **mapped_at;         /* VISPOT_XMEM_ALIAS_LOG: last VA each page was mapped at */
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

/* Diagnostics: VISPOT_XMEM_ALIAS_LOG=1 logs pages mapped at a second VA while
 * still mapped at the first (legal on Xbox, but a sign of overlapping pools). */
static int alias_log = -1;
static void note_mapped(uint64_t pfn, uint8_t *va, void *caller) {
    if (alias_log < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_XMEM_ALIAS_LOG", v, sizeof v);
        alias_log = n == 1 && v[0] == '1';
    }
    if (!alias_log) return;
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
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
    if (alias_log <= 0 || pfn / CHUNK_PAGES >= nchunks) return;
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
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
    return c;
}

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
                if (c->dirty[w] & (1ull << b)) memset(c->view + (uint64_t)i * PG, 0, (size_t)PG);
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

int phys_free_pages(uint64_t *count, const uint64_t *pfns) {
    if (!count || !pfns) return 0;
    AcquireSRWLockExclusive(&lock);
    uint64_t freed = 0;
    for (uint64_t k = 0; k < *count; k++) {
        if (!page_valid(pfns[k])) continue;
        chunk_t *c = chunks[pfns[k] / CHUNK_PAGES];
        uint32_t i = (uint32_t)(pfns[k] % CHUNK_PAGES);
        c->used[i / 64] &= ~(1ull << (i % 64));
        c->nfree++;
        freed++;
    }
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
        for (uint64_t k = 0; k < n; k++) {
            uint8_t *pv = va + k * PG;
            if (k + 1 < n) VirtualFree(pv, (SIZE_T)PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            if (p_mv3(c->section, GetCurrentProcess(), pv, ((pfn + k) % CHUNK_PAGES) * PG, (SIZE_T)PG,
                      MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) != pv) {
                vs_log("xmem: per-page map %p failed err=%lu", (void *)pv, GetLastError());
                return 0;
            }
        }
        /* Record as single-page views. */
        r->spans[si].len = 1;
        r->spans[si].view = 1;
        r->slot[idx] = (uint32_t)pfn;
        for (uint64_t k = 0; k < n; k++) note_mapped(pfn + k, va + k * PG, __builtin_return_address(0));
        for (uint64_t k = 1; k < n; k++) {
            if (!span_insert(r, (uint32_t)(si + k), (uint32_t)(idx + k), 1, 1)) return 0;
            r->slot[idx + k] = (uint32_t)(pfn + k);
        }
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

int phys_map(void *va, uint64_t count, const uint64_t *pfns) {
    AcquireSRWLockExclusive(&lock);
    int ok = 1;
    uint64_t idx;
    region_t *r = find_region(va, &idx);
    if (!r || ((uintptr_t)va & (PG - 1)) || idx + count > r->pages) {
        vs_log("xmem: map %p x%llu outside MEM_PHYSICAL reservations", va, (unsigned long long)count);
        ok = 0;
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
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

int phys_map_scatter(void *const *vas, uint64_t count, const uint64_t *pfns) {
    AcquireSRWLockExclusive(&lock);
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
    }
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

/* VIspot-internal (not an Xbox API): contiguous run of mapped 64 KiB slots
 * containing `va`, so the D3D12 layer can import whole runs as GPU heaps. */
int phys_mapped_run(const void *va, void **base, uint64_t *size) {
    AcquireSRWLockShared(&lock);
    uint64_t idx;
    region_t *r = find_region(va, &idx);
    int ok = r && r->slot[idx] != SLOT_UNSPLIT;
    if (ok) {
        uint64_t lo = idx, hi = idx;
        while (lo > 0 && r->slot[lo - 1] != SLOT_UNSPLIT) lo--;
        while (hi + 1 < r->pages && r->slot[hi + 1] != SLOT_UNSPLIT) hi++;
        *base = r->base + lo * PG;
        *size = (hi - lo + 1) * PG;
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
        uint32_t pfn = r->slot[idx];
        uint64_t lo = idx, hi = idx;
        while (lo > 0 && r->slot[lo - 1] != SLOT_UNSPLIT && r->slot[lo] % CHUNK_PAGES &&
               r->slot[lo - 1] == r->slot[lo] - 1)
            lo--;
        while (hi + 1 < r->pages && r->slot[hi + 1] != SLOT_UNSPLIT && (r->slot[hi] + 1) % CHUNK_PAGES &&
               r->slot[hi + 1] == r->slot[hi] + 1)
            hi++;
        *chunk_view = chunks[pfn / CHUNK_PAGES]->view;
        *chunk_bytes = (uint64_t)CHUNK_PAGES * PG;
        *run_va = r->base + lo * PG;
        *run_len = (hi - lo + 1) * PG;
        *run_chunk_off = (uint64_t)(r->slot[lo] % CHUNK_PAGES) * PG;
    }
    ReleaseSRWLockShared(&lock);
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
     * callback. File I/O and decompression happen before acquiring this lock. */
    AcquireSRWLockExclusive(&lock);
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
    hr = callback(context, pages, aliases, alias_count);

unlock:
    ReleaseSRWLockExclusive(&lock);
out:
    if (aliases != local_aliases) HeapFree(heap, 0, aliases);
    if (pages && pages != local_pages) HeapFree(heap, 0, pages);
    if (sorted && sorted != local_sorted) HeapFree(heap, 0, sorted);
    return hr;
}
