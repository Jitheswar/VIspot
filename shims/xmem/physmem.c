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

#define PG ((uint64_t)64 * 1024)
#define CHUNK_PAGES 4096u /* 256 MiB per section: allocation granularity, not a limit */
#define MAX_CHUNKS 4096u  /* address-space bookkeeping only (1 TiB of pages) */
#define MAX_REGIONS 64u

#define SLOT_UNSPLIT 0xffffffffu  /* inside the original large placeholder */
#define SLOT_ISOLATED 0xfffffffeu /* own 64 KiB placeholder, nothing mapped */

typedef PVOID(WINAPI *PFN_VA2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *PFN_MV3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *PFN_UV2)(HANDLE, PVOID, ULONG);

typedef struct {
    HANDLE section;
    uint8_t *view;               /* whole-chunk view for zeroing */
    uint64_t used[CHUNK_PAGES / 64];
    uint64_t dirty[CHUNK_PAGES / 64]; /* page has been handed out before */
    uint32_t nfree;
} chunk_t;

typedef struct {
    uint8_t *base;
    uint64_t pages;
    uint32_t *slot; /* per 64 KiB page: SLOT_* or mapped page number */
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

static region_t *find_region(const uint8_t *va, uint64_t *idx);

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
            p = addr;
            goto out;
        }
    }
    if (!resolve() || nregions >= MAX_REGIONS) goto out;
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
    if (!r->slot) {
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

/* Maps (pfn != NO_PAGE) or unmaps one 64 KiB slot. Caller holds the lock. */
static int map_slot(region_t *r, uint64_t idx, uint64_t pfn) {
    uint8_t *va = r->base + idx * PG;
    uint32_t s = r->slot[idx];
    if (s < SLOT_ISOLATED) {
        if (pfn == s) return 1;
        if (!p_uv2(GetCurrentProcess(), va, MEM_PRESERVE_PLACEHOLDER)) {
            vs_log("xmem: unmap %p failed err=%lu", (void *)va, GetLastError());
            return 0;
        }
        r->slot[idx] = s = SLOT_ISOLATED;
    }
    if (pfn == PHYS_NO_PAGE) return 1;
    if (!page_valid(pfn)) {
        vs_log("xmem: map %p: invalid page %#llx", (void *)va, (unsigned long long)pfn);
        return 0;
    }
    if (s == SLOT_UNSPLIT) {
        /* Splitting fails when the remaining placeholder is already exactly
         * this page (all neighbours split off); then it can be replaced as is. */
        VirtualFree(va, (SIZE_T)PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        r->slot[idx] = SLOT_ISOLATED;
    }
    chunk_t *c = chunks[pfn / CHUNK_PAGES];
    void *v = p_mv3(c->section, GetCurrentProcess(), va, (pfn % CHUNK_PAGES) * PG, (SIZE_T)PG,
                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    if (v != va) {
        vs_log("xmem: map page %#llx at %p failed err=%lu", (unsigned long long)pfn, (void *)va,
               GetLastError());
        return 0;
    }
    r->slot[idx] = (uint32_t)pfn;
    return 1;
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
    for (uint64_t k = 0; ok && k < count; k++) ok = map_slot(r, idx + k, pfns ? pfns[k] : PHYS_NO_PAGE);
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
    int ok = r && r->slot[idx] < SLOT_ISOLATED;
    if (ok) {
        uint64_t lo = idx, hi = idx;
        while (lo > 0 && r->slot[lo - 1] < SLOT_ISOLATED) lo--;
        while (hi + 1 < r->pages && r->slot[hi + 1] < SLOT_ISOLATED) hi++;
        *base = r->base + lo * PG;
        *size = (hi - lo + 1) * PG;
    }
    ReleaseSRWLockShared(&lock);
    return ok;
}
