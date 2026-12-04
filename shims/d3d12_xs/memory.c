/* d3d12_xs memory model (MIT OR Apache-2.0), clean-room.
 *
 * Xbox titles own their GPU memory: they allocate/map physical pages (xmem)
 * and create resources at raw virtual addresses (device +0x428,
 * CreatePlacedResourceX(va, desc, state, clear, iid, out)). On a discrete
 * PC GPU:
 *  - buffers alias the title's memory directly: each contiguous mapped run is
 *    imported once as a heap (ID3D12Device13::OpenExistingHeapFromAddress1,
 *    VK_EXT_external_memory_host) and buffers are placed inside it. Verified
 *    by the heap-import probe: the GPU reads title-written physical pages.
 *  - textures cannot alias host memory (tiled layouts; imported heaps are
 *    cross-adapter = buffers/row-major only): they get VRAM resources; data
 *    the title writes to their VA are uploaded by texture_upload.c.
 *  - title VAs differ from Vulkan device addresses, so an interval map
 *    translates title VAs for APIs taking GPU virtual addresses.
 */
#define COBJMACROS
#include "vispot_shim.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include "d3d12_xs_internal.h"
#include "vkexec.h"
#include "../vispot_unix/heap_stats.h"
#include "../xmem/physmem.h"

#define PG ((uint64_t)64 * 1024)
#define MAX_RANGES 65536

typedef HRESULT(STDMETHODCALLTYPE *PFN_Open1)(void *, const void *, SIZE_T, REFIID, void **);
typedef BOOL(WINAPI *PFN_MappedRun)(const void *, void **, uint64_t *);
typedef BOOL(WINAPI *PFN_ContigRun)(const void *, void **, uint64_t *, void **, uint64_t *, uint64_t *);

static const GUID IID_Device13_ = {0x14eecffc, 0x4df8, 0x40f7, {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
#define DEVICE13_OPEN_HEAP_FROM_ADDRESS1 81 /* ID3D12Device..Device13 vtable slot */

typedef struct {
    uint8_t *base;
    uint64_t size;
    ID3D12Heap *heap;
    ID3D12Resource *implicit;
    int chunk; /* an xmem physical chunk's whole view (base is not a title VA) */
    /* VA imports of xmem physical memory: pages pinned at import, and whether
     * the title has since mapped other pages there (never reused then). */
    uint32_t *pfns, npages;
    int stale;
} heap_ent;
/* Where a title VA range lives in a heap: heap offset = va - va_base; the
 * title VA run [run_va, run_va + run_len) maps contiguously from there. */
typedef struct {
    heap_ent *h;
    uint64_t va_base, run_va, run_len;
} heap_loc;
/* Range kinds. Placed and implicit buffer ranges over xmem physical memory
 * record the pages they were created over (see "Stale placements"). */
enum { RK_TEXTURE, RK_PLACED, RK_IMPLICIT, RK_TITLE_VA };
typedef struct {
    uint64_t va, size, gpu;
    ID3D12Resource *res;
    int buffer;
    uint64_t buffer_end; /* highest exclusive buffer end at or before this entry */
    uint32_t *pfns;      /* physical memory: page mapped at each 64 KiB page at creation (else NULL) */
    uint32_t npages;     /* pages from va & ~0xffff */
    uint8_t kind, writable, stale_logged;
    LONG uses;           /* lookups resolved through it (views, root arguments, copies) */
} range_ent;

static SRWLOCK lock = SRWLOCK_INIT;
static heap_ent *heaps;
static unsigned nheaps;
static size_t heap_capacity;
static volatile LONG64 imported_bytes;
static range_ent *ranges; /* sorted by va */
static unsigned nranges;
static void *dev13;
static PFN_MappedRun mapped_run;
static PFN_ContigRun contig_run;
static vispot_xmem_import_fn xmem_import;
typedef BOOL(WINAPI *PFN_DistinctPages)(const void *, uint64_t);
static PFN_DistinctPages distinct_pages;
typedef BOOL(WINAPI *PFN_ClassOf)(const void *, uint32_t *, uint64_t *);
static PFN_ClassOf class_of;
static ID3D12Device *mem_device;
typedef uint64_t(WINAPI *PFN_MapGeneration)(void);
typedef SIZE_T(WINAPI *PFN_MapChanges)(uint64_t *, uintptr_t *, uint64_t *, SIZE_T);
typedef uint64_t(WINAPI *PFN_PagesOf)(const void *, uint64_t, uint32_t *);
typedef void(WINAPI *PFN_GpuRef)(const uint32_t *, uint64_t, int);
typedef uint32_t(WINAPI *PFN_PageState)(uint64_t);
typedef void(WINAPI *PFN_XMemStats)(uint64_t *, uint64_t *, uint64_t *);
static PFN_MapGeneration map_generation;
static PFN_MapChanges map_changes;
static PFN_PagesOf pages_of;
static PFN_GpuRef gpu_ref;
static PFN_PageState page_state;
static PFN_XMemStats xmem_stats;
static BOOL (WINAPI *xmem_resident_bytes)(uint64_t *);

void mem_init(void *real_device) {
    mem_device = real_device;
    if (FAILED(ID3D12Device_QueryInterface((ID3D12Device *)real_device, &IID_Device13_, &dev13)))
        vs_log("d3d12_xs: backend lacks ID3D12Device13 (host-memory heaps unavailable)");
    HMODULE x = GetModuleHandleA("xmem.dll");
    mapped_run = x ? (PFN_MappedRun)(void *)GetProcAddress(x, "VispotXMemMappedRun") : NULL;
    xmem_import = x ? (vispot_xmem_import_fn)(void *)GetProcAddress(x, "VispotXMemImport") : NULL;
    contig_run = x ? (PFN_ContigRun)(void *)GetProcAddress(x, "VispotXMemContigRun") : NULL;
    class_of = x ? (PFN_ClassOf)(void *)GetProcAddress(x, "VispotXMemClassOf") : NULL;
    distinct_pages = x ? (PFN_DistinctPages)(void *)GetProcAddress(x, "VispotXMemPagesUnaliased") : NULL;
    map_generation = x ? (PFN_MapGeneration)(void *)GetProcAddress(x, "VispotXMemMapGeneration") : NULL;
    map_changes = x ? (PFN_MapChanges)(void *)GetProcAddress(x, "VispotXMemMapChanges") : NULL;
    pages_of = x ? (PFN_PagesOf)(void *)GetProcAddress(x, "VispotXMemPagesOf") : NULL;
    gpu_ref = x ? (PFN_GpuRef)(void *)GetProcAddress(x, "VispotXMemGpuRef") : NULL;
    page_state = x ? (PFN_PageState)(void *)GetProcAddress(x, "VispotXMemPageState") : NULL;
    xmem_stats = x ? (PFN_XMemStats)(void *)GetProcAddress(x, "VispotXMemStats") : NULL;
    xmem_resident_bytes = x ? (void *)GetProcAddress(x, "VispotXMemResidentBytes") : NULL;
    if (!map_generation || !map_changes || !pages_of)
        vs_log("d3d12_xs: xmem lacks map-change tracking: placements over remapped title memory are not refreshed");
    ranges = VirtualAlloc(NULL, MAX_RANGES * sizeof(range_ent), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

/* Caller holds lock. Grow before importing so a failed bookkeeping
 * allocation creates no host pin. No heap_ent pointer outlives the lock. */
static int reserve_heap_entry(void) {
    if (nheaps < heap_capacity) return 1;
    if (heap_capacity > UINT_MAX / 2 || heap_capacity > SIZE_MAX / sizeof(*heaps) / 2) return 0;
    size_t cap = heap_capacity ? heap_capacity * 2 : 64;
    HANDLE allocator = GetProcessHeap();
    heap_ent *next = heaps ? HeapReAlloc(allocator, 0, heaps, cap * sizeof *heaps)
                           : HeapAlloc(allocator, 0, cap * sizeof *heaps);
    if (!next) return 0;
    heaps = next;
    heap_capacity = cap;
    return 1;
}

static heap_ent *append_heap(heap_ent entry) {
    heap_ent *h = &heaps[nheaps++];
    *h = entry;
    InterlockedAdd64(&imported_bytes, (LONG64)entry.size);
    return h;
}

typedef struct {
    const void *base;
    SIZE_T size;
    ID3D12Heap *heap;
} heap_import;

static HRESULT WINAPI import_heap(void *context) {
    heap_import *import = context;
    return ((PFN_Open1)(*(void ***)dev13)[DEVICE13_OPEN_HEAP_FROM_ADDRESS1])(
        dev13, import->base, import->size, &IID_ID3D12Heap, (void **)&import->heap);
}

static ID3D12Heap *open_heap(void *base, uint64_t len) {
    heap_import import = {.base = base, .size = (SIZE_T)len};
    /* Reclaimed title pages in the range get their bytes back first, and
     * reclaim never guards imported pages (texture_upload.c). upload_lock
     * keeps both sides consistent (lock order: this lock, then upload_lock). */
    int locked = tex_lock_unless_held();
    tex_before_import(base, len);
    HRESULT hr = xmem_import ? xmem_import(base, len, import_heap, &import) : import_heap(&import);
    if (SUCCEEDED(hr)) tex_note_import(base, len);
    if (locked) tex_unlock();
    if (FAILED(hr)) {
        /* The patched backend reports a failed host-pointer import instead of
         * silently substituting fresh memory (which the GPU would read as
         * zeros: the black-UI vertex ring). */
        static volatile LONG fails;
        LONG n = InterlockedIncrement(&fails);
        if (n <= 16 || vs_should_log(n))
            vs_log("d3d12_xs: OpenExistingHeapFromAddress1(%p, %#llx) failed %#lx #%ld", base, (unsigned long long)len,
                   (unsigned long)hr, (long)n);
        return NULL;
    }
    return import.heap;
}

/* VISPOT_IMPORT_VERIFY=N: for the first N buffers placed in chunk heaps, copy
 * up to 4 KiB through the new buffer on a private copy queue, wait, and
 * compare with the CPU bytes at the same title VA. A mismatch means the GPU
 * does not see the title's memory through the heap. Caller holds lock. */
static void verify_alias(ID3D12Resource *buf, uint64_t buf_off, const uint8_t *cpu, uint64_t len, const char *what) {
    static LONG budget = -1;
    if (budget < 0) {
        char v[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_IMPORT_VERIFY", v, sizeof v);
        budget = n && n < sizeof v ? atoi(v) : 0;
    }
    if (budget <= 0 || !mem_device) return;
    budget--;
    static ID3D12CommandQueue *q;
    static ID3D12CommandAllocator *a;
    static ID3D12GraphicsCommandList *l;
    static ID3D12Fence *f;
    static ID3D12Resource *rb;
    static uint64_t fv;
    ID3D12Device *d = mem_device;
    if (!q) {
        D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_COPY};
        D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 4096, .Height = 1,
                                  .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                  .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        if (FAILED(ID3D12Device_CreateCommandQueue(d, &qd, &IID_ID3D12CommandQueue, (void **)&q)) ||
            FAILED(ID3D12Device_CreateCommandAllocator(d, D3D12_COMMAND_LIST_TYPE_COPY, &IID_ID3D12CommandAllocator,
                                                       (void **)&a)) ||
            FAILED(ID3D12Device_CreateCommandList(d, 0, D3D12_COMMAND_LIST_TYPE_COPY, a, NULL,
                                                  &IID_ID3D12GraphicsCommandList, (void **)&l)) ||
            FAILED(ID3D12Device_CreateFence(d, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&f)) ||
            FAILED(ID3D12Device_CreateCommittedResource(d, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                        NULL, &IID_ID3D12Resource, (void **)&rb))) {
            vs_log("d3d12_xs: import verify: copy queue setup failed");
            budget = 0;
            return;
        }
        ID3D12GraphicsCommandList_Close(l);
    }
    if (len > 4096) len = 4096;
    ID3D12CommandAllocator_Reset(a);
    ID3D12GraphicsCommandList_Reset(l, a, NULL);
    ID3D12GraphicsCommandList_CopyBufferRegion(l, rb, 0, buf, buf_off, len);
    ID3D12GraphicsCommandList_Close(l);
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, (ID3D12CommandList **)&l);
    ID3D12CommandQueue_Signal(q, f, ++fv);
    for (int i = 0; i < 5000 && ID3D12Fence_GetCompletedValue(f) < fv; i++) Sleep(1);
    uint8_t *g = NULL;
    D3D12_RANGE r = {0, (SIZE_T)len};
    uint64_t diff = 0, nz = 0;
    if (ID3D12Fence_GetCompletedValue(f) >= fv && SUCCEEDED(ID3D12Resource_Map(rb, 0, &r, (void **)&g)) && g) {
        for (uint64_t i = 0; i < len; i++) {
            diff += g[i] != cpu[i];
            nz += cpu[i] != 0;
        }
        ID3D12Resource_Unmap(rb, 0, NULL);
        vs_log("d3d12_xs: import verify %s %p (%llu B, %llu non-zero on the CPU): %llu bytes differ GPU vs CPU%s", what,
               (const void *)cpu, (unsigned long long)len, (unsigned long long)nz, (unsigned long long)diff,
               diff ? " -- NOT ALIASED" : "");
    } else {
        vs_log("d3d12_xs: import verify %s %p: copy did not complete", what, (const void *)cpu);
    }
}

/* Physical memory backed by consecutive pages of one xmem chunk: the chunk's
 * permanent whole view is imported once (never re-imported as the title maps
 * more pages, so no overlapping or growing imports). Caller holds lock. */
/* VISPOT_IMPORT_GRANULE: alignment of imported spans (default 2 MiB; 0 =
 * whole runs). A host import pins every page it covers. */
static uint64_t import_granule(void) {
    static int64_t granule = -1;
    if (granule < 0) {
        char v[24];
        DWORD n = GetEnvironmentVariableA("VISPOT_IMPORT_GRANULE", v, sizeof v);
        int64_t g = n && n < sizeof v ? _atoi64(v) : 2 << 20;
        granule = g < 0 || (g > 0 && (g & (g - 1))) ? 2 << 20 : g; /* a power of two, or 0 */
    }
    return (uint64_t)granule;
}

static int chunk_heap_for(const uint8_t *va, uint64_t size, heap_loc *loc) {
    void *view = NULL, *run_va = NULL;
    uint64_t bytes = 0, run_len = 0, run_off = 0;
    if (!contig_run || !contig_run(va, &view, &bytes, &run_va, &run_len, &run_off)) return 0;
    if ((const uint8_t *)va + size > (uint8_t *)run_va + run_len) {
        static volatile LONG split;
        LONG n = InterlockedIncrement(&split);
        if (vs_should_log(n))
            vs_log("d3d12_xs: %p+%#llx spans non-consecutive physical pages (run %p+%#llx) #%ld: imported by VA",
                   (void *)va, (unsigned long long)size, run_va, (unsigned long long)run_len, (long)n);
        return 0;
    }
    /* Chunk offset of va; import only the granule-aligned span around the
     * request, clamped to the mapped contiguous physical run [run_off,
     * run_off + run_len) so unrelated texture or free pages in the same
     * 256 MiB chunk are never DMA-pinned. */
    uint64_t off = run_off + (uint64_t)(va - (const uint8_t *)run_va), g = import_granule();
    uint64_t lo = g ? off & ~(g - 1) : run_off, hi = g ? (off + size + g - 1) & ~(g - 1) : run_off + run_len;
    if (lo < run_off) lo = run_off;
    if (hi > run_off + run_len) hi = run_off + run_len;
    if (hi > bytes) hi = bytes;
    uint8_t *need = (uint8_t *)view + off;
    heap_ent *h = NULL;
    for (unsigned i = 0; i < nheaps && !h; i++)
        if (heaps[i].chunk && need >= heaps[i].base && need + size <= heaps[i].base + heaps[i].size) h = &heaps[i];
    if (!h) {
        if (!reserve_heap_entry()) return 0;
        ID3D12Heap *heap = open_heap((uint8_t *)view + lo, hi - lo);
        if (!heap) {
            /* Keep the canonical backing if a tighter physical import fits.
             * Falling back to the title VA can repin the same physical pages
             * through a different mapping. */
            uint64_t tight_lo = off & ~(uint64_t)(PG - 1);
            uint64_t tight_hi = (off + size + PG - 1) & ~(uint64_t)(PG - 1);
            if (tight_lo != lo || tight_hi != hi) {
                lo = tight_lo;
                hi = tight_hi;
                heap = open_heap((uint8_t *)view + lo, hi - lo);
            }
        }
        if (!heap) return 0;
        h = append_heap((heap_ent){.base = (uint8_t *)view + lo, .size = hi - lo, .heap = heap, .chunk = 1});
        static volatile LONG imports;
        LONG k = InterlockedIncrement(&imports);
        if (vs_should_log(k))
            vs_log("d3d12_xs: imported physical chunk span %p+%#llx (chunk %p) as heap %p #%ld", h->base,
                   (unsigned long long)h->size, view, (void *)heap, (long)k);
    }
    /* Heap offset 0 = chunk offset h0; the VA run part the heap covers. */
    uint64_t h0 = (uint64_t)(h->base - (uint8_t *)view), h1 = h0 + h->size;
    uint64_t c0 = run_off > h0 ? run_off : h0, c1 = run_off + run_len < h1 ? run_off + run_len : h1;
    *loc = (heap_loc){h, (uint64_t)(uintptr_t)va - (off - h0), (uint64_t)(uintptr_t)run_va + (c0 - run_off), c1 - c0};
    return 1;
}

static uint32_t *physical_pages(uint64_t va, uint64_t size, uint32_t *npages);
static int stale_fix(void);
static void sync_maps(const char *where);
/* A VA-import heap whose pages under [lo, hi) the title has since remapped:
 * not reused for a lookup there (other parts of it still serve). */
static int heap_retired(const heap_ent *h, const uint8_t *lo, const uint8_t *hi) {
    if (!h->stale || !h->pfns || !stale_fix()) return 0;
    uint64_t a = (uint64_t)(((uintptr_t)lo & ~(uintptr_t)(PG - 1)) - (uintptr_t)h->base) / PG;
    uint64_t b = (uint64_t)((uintptr_t)hi - (uintptr_t)h->base + PG - 1) / PG;
    if (b > h->npages) b = h->npages;
    uint32_t stack[64], *now = b - a <= 64 ? stack : HeapAlloc(GetProcessHeap(), 0, (b - a) * sizeof *now);
    if (!now) return 1;
    pages_of(h->base + a * PG, b - a, now);
    int changed = memcmp(now, h->pfns + a, (b - a) * sizeof *now) != 0;
    if (now != stack) HeapFree(GetProcessHeap(), 0, now);
    return changed;
}

/* Heap covering [va, va+size) of title memory; caller holds lock. */
static heap_ent *heap_for_va(const uint8_t *va, uint64_t size);
static _Thread_local const char *heap_why; /* why heap_for failed (logged by callers) */
static int heap_for(const uint8_t *va, uint64_t size, heap_loc *loc) {
    heap_why = "no ID3D12Device13";
    if (!dev13) return 0;
    static int chunks = -1;
    if (chunks < 0) {
        char v[8];
        DWORD n = GetEnvironmentVariableA("VISPOT_IMPORT_PHYS_CHUNKS", v, sizeof v);
        chunks = !(n && n < sizeof v && v[0] == '0');
    }
    /* Physical memory places through the backing chunk view, where each
     * physical page appears once, so pages aliased by the queue page-mapping
     * update need no special case there. */
    if (chunks && chunk_heap_for(va, size, loc)) return 1;
    /* Importing aliased VA ranges (the same physical page at several VAs in
     * one import) made the NVIDIA driver fault (integer divide by zero): VA
     * imports keep away from the alias range. Refusing ordinary buffers in
     * that whole reservation range had made the title's buffer creation fail
     * and crash in its error path (game+0x6eb3f2) during story loading. */
    heap_why = "inside the queue page-mapping alias range";
    if ((uint64_t)(uintptr_t)va >= page_view_lo && (uint64_t)(uintptr_t)va < page_view_hi &&
        distinct_pages && distinct_pages(va, size)) {
        /* A resource over several physical runs (not placeable through one
         * chunk view) whose own pages are all distinct: import exactly its
         * page span, which holds no aliased page. Refusing it made the
         * title's buffer creation fail and crash at game+0x6eb3f2 (run all5). */
        uint8_t *lo = (uint8_t *)((uintptr_t)va & ~(uintptr_t)0xffff);
        uint8_t *hi = (uint8_t *)(((uintptr_t)va + size + 0xffff) & ~(uintptr_t)0xffff);
        heap_ent *h = NULL;
        for (unsigned i = 0; i < nheaps && !h; i++)
            if (!heaps[i].chunk && lo >= heaps[i].base && hi <= heaps[i].base + heaps[i].size &&
                !heap_retired(&heaps[i], lo, hi))
                h = &heaps[i];
        if (!h && reserve_heap_entry()) {
            ID3D12Heap *heap = open_heap(lo, (uint64_t)(hi - lo));
            if (heap) {
                uint32_t np = 0, *pf = physical_pages((uint64_t)(uintptr_t)lo, (uint64_t)(hi - lo), &np);
                h = append_heap((heap_ent){.base = lo, .size = (uint64_t)(hi - lo), .heap = heap,
                                           .pfns = pf, .npages = np});
                static volatile LONG exact;
                LONG k = InterlockedIncrement(&exact);
                if (vs_should_log(k))
                    vs_log("d3d12_xs: imported multi-run span %p+%#llx in the alias range (distinct pages) #%ld", lo,
                           (unsigned long long)(hi - lo), (long)k);
            }
        }
        if (h) {
            *loc = (heap_loc){h, (uint64_t)(uintptr_t)h->base, (uint64_t)(uintptr_t)h->base, h->size};
            return 1;
        }
    }
    if ((uint64_t)(uintptr_t)va >= page_view_lo && (uint64_t)(uintptr_t)va < page_view_hi) {
        static volatile LONG why_logged;
        if (InterlockedIncrement(&why_logged) <= 16) {
            void *rb = NULL, *cv = NULL, *rv = NULL;
            uint64_t rl = 0, cb = 0, rlen = 0, roff = 0;
            BOOL mr = mapped_run && mapped_run(va, &rb, &rl);
            BOOL cr = contig_run && contig_run(va, &cv, &cb, &rv, &rlen, &roff);
            MEMORY_BASIC_INFORMATION mbi = {0};
            VirtualQuery(va, &mbi, sizeof mbi);
            vs_log("d3d12_xs: %p+%#llx in the alias range: mapped run %d (%p+%#llx), contig run %d (%p+%#llx), "
                   "state %#lx type %#lx prot %#lx alloc base %p", (void *)va, (unsigned long long)size, mr, rb,
                   (unsigned long long)rl, cr, rv, (unsigned long long)rlen, (unsigned long)mbi.State,
                   (unsigned long)mbi.Type, (unsigned long)mbi.Protect, mbi.AllocationBase);
        }
        return 0;
    }
    /* Memory classes (xmem) of ordinary committed allocations: GPU imports
     * only of graphics memory. CPU-only ranges (no PAGE_GRAPHICS_READONLY..
     * EXECUTE_READWRITE access bits) are never read by the console GPU; a
     * lookup there is a misread descriptor, so nothing is pinned for it.
     * MEM_PHYSICAL reservations carry plain PAGE_READWRITE and get GPU pages
     * mapped later, so mapped physical runs are exempt. */
    void *run_base = NULL;
    uint64_t run_len = 0;
    if (class_of && !(mapped_run && mapped_run(va, &run_base, &run_len))) {
        uint32_t prot = 0;
        uint64_t attrs = 0;
        BOOL classed = class_of(va, &prot, &attrs);
        /* VISPOT_IMPORT_STRICT=1 (diagnostic): memory that xmem never allocated
         * (plain VirtualAlloc/Wine heap/PE images: CPU-only on the console) is
         * never imported for the GPU. A misread descriptor whose base lands in
         * the Wine heap or a thread stack otherwise becomes a GPU-writable
         * buffer and triggers 0x8007000e import errors. */
        static int strict = -1;
        if (strict < 0) {
            char v[4];
            DWORD n = GetEnvironmentVariableA("VISPOT_IMPORT_STRICT", v, sizeof v);
            strict = n == 1 && v[0] == '1';
        }
        if (!classed && strict) {
            heap_why = "memory not allocated through xmem (strict)";
            static volatile LONG unclassed;
            LONG k = InterlockedIncrement(&unclassed);
            if (k <= 64 || vs_should_log(k)) {
                MEMORY_BASIC_INFORMATION mbi = {0};
                VirtualQuery(va, &mbi, sizeof mbi);
                vs_log("d3d12_xs: strict: no GPU import of unclassed memory %p+%#llx (alloc base %p prot %#lx type %#lx) #%ld",
                       (void *)va, (unsigned long long)size, mbi.AllocationBase, (unsigned long)mbi.AllocationProtect,
                       (unsigned long)mbi.Type, (long)k);
            }
            return 0;
        }
        if (classed && !(prot & 0x1f000)) {
            heap_why = "CPU-only memory (no PAGE_GRAPHICS access)";
            static volatile LONG cpu_only;
            LONG k = InterlockedIncrement(&cpu_only);
            if (vs_should_log(k))
                vs_log("d3d12_xs: no GPU import of CPU-only memory %p+%#llx (prot %#x) #%ld", (void *)va,
                       (unsigned long long)size, prot, (long)k);
            return 0;
        }
    }
    heap_why = "VA import failed (see earlier lines)";
    heap_ent *h = heap_for_va(va, size);
    if (!h) return 0;
    *loc = (heap_loc){h, (uint64_t)(uintptr_t)h->base, (uint64_t)(uintptr_t)h->base, h->size};
    return 1;
}

/* Title memory imported by VA (committed memory, scattered physical runs). */
static heap_ent *heap_for_va(const uint8_t *va, uint64_t size) {
    for (unsigned i = 0; i < nheaps; i++)
        if (!heaps[i].chunk && va >= heaps[i].base && va + size <= heaps[i].base + heaps[i].size &&
            !heap_retired(&heaps[i], va, va + size))
            return &heaps[i];
    if (!reserve_heap_entry()) {
        heap_why = "cannot grow host import ledger";
        return NULL;
    }
    void *base = NULL;
    uint64_t len = 0;
    if (!(mapped_run && mapped_run(va, &base, &len))) {
        /* Ordinary committed memory (XMemVirtualAlloc MEM_COMMIT): import the
         * whole committed run of the allocation that holds va, from its start.
         * VirtualQuery(va) alone starts at va's page, so later lookups below va
         * in the same allocation imported overlapping heaps over the same host
         * pages; in bad boots the GPU then read zeros through the second heap's
         * extra prefix (the interface vertex ring: intermittent black UI,
         * analysis/native-pso.md). VISPOT_IMPORT_WHOLE_ALLOCATION=0 restores
         * the per-query start. */
        MEMORY_BASIC_INFORMATION mbi = {0};
        if (!VirtualQuery(va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Type == MEM_IMAGE) {
            heap_why = mbi.Type == MEM_IMAGE ? "PE image memory" : "memory neither a mapped physical run nor committed";
            return NULL;
        }
        base = mbi.BaseAddress;
        len = mbi.RegionSize;
        static int whole = -1;
        if (whole < 0) {
            char v[8];
            DWORD n = GetEnvironmentVariableA("VISPOT_IMPORT_WHOLE_ALLOCATION", v, sizeof v);
            whole = !(n && n < sizeof v && v[0] == '0');
        }
        if (whole) { /* the allocation's committed run that holds va */
            uint8_t *alloc = mbi.AllocationBase, *p = alloc, *run = NULL;
            MEMORY_BASIC_INFORMATION q;
            while (VirtualQuery(p, &q, sizeof q) && q.AllocationBase == alloc && q.RegionSize) {
                uint8_t *start = q.BaseAddress, *end = start + q.RegionSize;
                if (q.State != MEM_COMMIT) {
                    if (run && (const uint8_t *)va < start) break; /* va's run has ended */
                    run = NULL;
                } else if (!run) {
                    run = start;
                }
                if (run && (const uint8_t *)va < end) {
                    base = run;
                    len = (uint64_t)(end - run);
                }
                p = end;
            }
        }
    }
    if ((uint8_t *)va + size > (uint8_t *)base + len) {
        vs_log("d3d12_xs: resource %p+%#llx exceeds mapped run %p+%#llx", (void *)va,
               (unsigned long long)size, base, (unsigned long long)len);
        return NULL;
    }
    /* Import only the VISPOT_IMPORT_GRANULE-aligned span (default 2 MiB; 0 =
     * the whole run) around the request. A host import pins every page it
     * covers: whole 1-2 GB allocations, which mostly hold texture source data
     * that the GPU never reads from title memory, pinned about 4 GB and drove
     * the 15 GB machine into NVRM out-of-memory during story loading. */
    uint64_t granule = import_granule();
    if (granule > 0) {
        uintptr_t g = (uintptr_t)granule;
        uint8_t *lo = (uint8_t *)((uintptr_t)va & ~(g - 1));
        uint8_t *hi = (uint8_t *)(((uintptr_t)va + size + g - 1) & ~(g - 1));
        if (lo < (uint8_t *)base) lo = base;
        if (hi > (uint8_t *)base + len) hi = (uint8_t *)base + len;
        base = lo;
        len = (uint64_t)(hi - lo);
    }
    /* Suppress repeats of the failed request. A wide import can fail while
     * a narrower resource at the same address still fits the memory budget.
     * Include the candidate span so a newly committed range retries at once. */
    static struct {
        const void *address, *base;
        uint64_t size, length;
        unsigned skip;
    } failed[64];
    for (unsigned i = 0; i < 64; i++)
        if (failed[i].address == va && failed[i].size == size &&
            failed[i].base == base && failed[i].length == len) {
            if (failed[i].skip++ < 1024) {
                heap_why = "host import failed before (cached)";
                return NULL;
            }
            failed[i].length = 0;
            break;
        }
    ID3D12Heap *h = open_heap(base, len);
    if (!h) {
        /* Retry with just the pages the request needs (smaller pin, and no
         * overlap with a neighbouring import's range). */
        uint8_t *lo = (uint8_t *)((uintptr_t)va & ~(uintptr_t)0xffff);
        uint8_t *hi = (uint8_t *)(((uintptr_t)va + size + 0xffff) & ~(uintptr_t)0xffff);
        if (lo < (uint8_t *)base) lo = base;
        if (hi > (uint8_t *)base + len) hi = (uint8_t *)base + len;
        if (lo == base && hi == (uint8_t *)base + len) h = NULL;
        else h = open_heap(lo, (uint64_t)(hi - lo));
        if (!h) {
            static unsigned next;
            unsigned i = next++ % 64;
            failed[i] = (__typeof__(failed[0])){
                .address = va, .base = base, .size = size, .length = len,
            };
            return NULL;
        }
        base = lo;
        len = (uint64_t)(hi - lo);
        vs_log("d3d12_xs: imported the tight range %p+%#llx instead", base, (unsigned long long)len);
    }
    uint32_t np = 0, *pf = physical_pages((uint64_t)(uintptr_t)base, len, &np);
    heap_ent *entry = append_heap((heap_ent){.base = base, .size = len, .heap = h, .pfns = pf, .npages = np});
    VS_INFO("d3d12_xs: imported title memory %p+%#llx as heap %p", base, (unsigned long long)len, (void *)h);
    return entry;
}

/* Caller holds lock. Keep the predecessor search bounded when another
 * placement lies inside a larger buffer's title-VA interval. */
static void update_buffer_ends(unsigned first) {
    uint64_t end = first ? ranges[first - 1].buffer_end : 0;
    for (unsigned i = first; i < nranges; ++i) {
        range_ent *r = &ranges[i];
        if (r->buffer) {
            uint64_t limit = r->size > UINT64_MAX - r->va ? UINT64_MAX : r->va + r->size;
            if (limit > end) end = limit;
        }
        r->buffer_end = end;
    }
}

/* Pages currently mapped under the 64 KiB pages of [va, va+size) when that
 * is xmem physical memory (NULL otherwise, e.g. committed memory). */
static uint32_t *physical_pages(uint64_t va, uint64_t size, uint32_t *npages) {
    void *rb = NULL;
    uint64_t rl = 0;
    uint64_t p0 = va & ~(PG - 1), n = (va + size + PG - 1 - p0) / PG;
    if (!pages_of || !size || !n || n > (1u << 20) || !(mapped_run && mapped_run((const void *)(uintptr_t)va, &rb, &rl)))
        return NULL;
    uint32_t *pf = HeapAlloc(GetProcessHeap(), 0, n * sizeof *pf);
    if (pf && !pages_of((const void *)(uintptr_t)p0, n, pf)) {
        HeapFree(GetProcessHeap(), 0, pf);
        pf = NULL;
    }
    *npages = pf ? (uint32_t)n : 0;
    return pf;
}

static volatile LONG64 ranges_gen, texture_gen;

/* Caller holds lock. */
static int add_range_kind(uint64_t va, uint64_t size, uint64_t gpu, ID3D12Resource *res, int buffer, int kind,
                          int writable) {
    if (nranges >= MAX_RANGES) return 0;
    uint32_t np = 0, *pf = (kind == RK_PLACED || kind == RK_IMPLICIT) ? physical_pages(va, size, &np) : NULL;
    if (pf && gpu_ref) gpu_ref(pf, np, +1);
    unsigned i = nranges;
    while (i > 0 && ranges[i - 1].va > va) { ranges[i] = ranges[i - 1]; i--; }
    ranges[i] = (range_ent){.va = va, .size = size, .gpu = gpu, .res = res, .buffer = buffer, .pfns = pf,
                            .npages = np, .kind = (uint8_t)kind, .writable = (uint8_t)writable};
    nranges++;
    update_buffer_ends(i);
    if (kind == RK_TEXTURE) InterlockedIncrement64(&texture_gen);
    InterlockedIncrement64(&ranges_gen);
    return 1;
}
static int add_range(uint64_t va, uint64_t size, uint64_t gpu, ID3D12Resource *res, int buffer) {
    return add_range_kind(va, size, gpu, res, buffer, buffer ? RK_TITLE_VA : RK_TEXTURE, 0);
}

/* Caller holds lock. */
static void drop_range(unsigned j) {
    if (ranges[j].pfns) {
        if (gpu_ref) gpu_ref(ranges[j].pfns, ranges[j].npages, -1);
        HeapFree(GetProcessHeap(), 0, ranges[j].pfns);
    }
    const BOOL texture = ranges[j].kind == RK_TEXTURE;
    --nranges;
    memmove(ranges + j, ranges + j + 1, (nranges - j) * sizeof(*ranges));
    update_buffer_ends(j);
    if (texture) InterlockedIncrement64(&texture_gen);
    InterlockedIncrement64(&ranges_gen);
}

static SRWLOCK cbuf_lock = SRWLOCK_INIT;
static mem_gpu_range *cbufs;
static unsigned ncbufs, cap_cbufs;

static void cbuf_add(uint64_t lo, uint64_t hi) {
    if (!lo || hi <= lo) return;
    AcquireSRWLockExclusive(&cbuf_lock);
    if (ncbufs == cap_cbufs) {
        unsigned nc = cap_cbufs ? cap_cbufs * 2 : 256;
        mem_gpu_range *p = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nc * sizeof *p);
        if (p) {
            if (cbufs) {
                memcpy(p, cbufs, (SIZE_T)ncbufs * sizeof *p);
                HeapFree(GetProcessHeap(), 0, cbufs);
            }
            cbufs = p;
            cap_cbufs = nc;
        }
    }
    if (ncbufs < cap_cbufs) {
        cbufs[ncbufs++] = (mem_gpu_range){lo, hi};
        InterlockedIncrement64(&ranges_gen);
    }
    ReleaseSRWLockExclusive(&cbuf_lock);
}

static void cbuf_remove(uint64_t lo, uint64_t hi) {
    if (!lo || hi <= lo) return;
    AcquireSRWLockExclusive(&cbuf_lock);
    for (unsigned i = 0; i < ncbufs; i++) {
        if (cbufs[i].lo == lo && cbufs[i].hi == hi) {
            cbufs[i] = cbufs[--ncbufs];
            InterlockedIncrement64(&ranges_gen);
            break;
        }
    }
    ReleaseSRWLockExclusive(&cbuf_lock);
}

uint64_t mem_texture_generation(void) {
    return (uint64_t)InterlockedAdd64(&texture_gen, 0);
}

uint64_t mem_ranges_generation(void) {
    return (uint64_t)InterlockedAdd64(&ranges_gen, 0);
}

size_t mem_snapshot_gpu_ranges(mem_gpu_range *out, size_t cap, uint64_t *gen_out) {
    uint64_t g = (uint64_t)InterlockedAdd64(&ranges_gen, 0);
    size_t n = 0;
    AcquireSRWLockShared(&lock);
    for (unsigned i = 0; i < nranges && n < cap; i++) {
        uint64_t lo = ranges[i].gpu, sz = ranges[i].size;
        if (!lo || !sz || lo + sz < lo) continue;
        out[n].lo = lo;
        out[n].hi = lo + sz;
        n++;
    }
    ReleaseSRWLockShared(&lock);
    AcquireSRWLockShared(&cbuf_lock);
    for (unsigned i = 0; i < ncbufs && n < cap; i++) out[n++] = cbufs[i];
    ReleaseSRWLockShared(&cbuf_lock);
    if (gen_out) *gen_out = g;
    return n;
}

/* Caller holds lock. */
static const range_ent *range_at_or_before(uint64_t va) {
    unsigned lo = 0, hi = nranges;
    while (lo < hi) { /* last range with start <= va */
        unsigned mid = (lo + hi) / 2;
        if (ranges[mid].va <= va) lo = mid + 1; else hi = mid;
    }
    return lo ? &ranges[lo - 1] : NULL;
}

/* Caller holds lock. */
static const range_ent *buffer_range_for(uint64_t va, uint64_t size) {
    const range_ent *r = range_at_or_before(va);
    while (r && va <= r->buffer_end && size <= r->buffer_end - va) {
        if (r->buffer && size <= r->size && va - r->va <= r->size - size)
            return r;
        if (r == ranges) break;
        --r;
    }
    return NULL;
}

/* CPU-committed title memory that has no backend range (its import failed):
 * the GPU would get the CPU address itself. Logged with the call stack
 * (module+offset), rate-limited per 64 KiB region. */
static void note_untranslated(uint64_t va, const char *what) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!va || !VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return;
    static volatile LONG64 seen[64];
    static volatile LONG n;
    uint64_t key = va >> 16;
    for (int i = 0; i < 64; i++)
        if ((uint64_t)seen[i] == key) return;
    LONG k = InterlockedIncrement(&n);
    seen[(k - 1) & 63] = (LONG64)key;
    if (k > 256) return;
    void *fr[8];
    USHORT nf = RtlCaptureStackBackTrace(1, 8, fr, NULL);
    char line[1200];
    int o = snprintf(line, sizeof line, "d3d12_xs: untranslated %s va %#llx (region %p+%#llx) #%ld:", what,
                     (unsigned long long)va, mbi.AllocationBase, (unsigned long long)mbi.RegionSize, k);
    for (USHORT i = 0; i < nf && o < (int)sizeof line - 64; i++) {
        HMODULE m = NULL;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)fr[i], &m) && m) {
            char path[MAX_PATH];
            if (GetModuleFileNameA(m, path, sizeof path)) {
                const char *b = strrchr(path, '\\');
                lstrcpynA(name, b ? b + 1 : path, sizeof name);
            }
        }
        o += snprintf(line + o, sizeof line - o, " %s+%#llx", name,
                      (unsigned long long)((uintptr_t)fr[i] - (uintptr_t)m));
    }
    vs_log("%s", line);
}

static uint64_t translate_buffer_range(uint64_t va, uint64_t size) {
    sync_maps("lookup");
    AcquireSRWLockShared(&lock);
    const range_ent *r = buffer_range_for(va, size);
    if (r) InterlockedIncrement((LONG *)&r->uses);
    uint64_t out = r ? r->gpu + (va - r->va) : va;
    ReleaseSRWLockShared(&lock);
    return out;
}

static ID3D12Resource *implicit_buffer(ID3D12Device *real, uint64_t va, uint64_t size, uint64_t *base);
/* Root descriptors and views name title memory directly. A VA in committed
 * title memory that no earlier call imported has no backend range yet:
 * import it here (as IA views do), never hand the CPU address itself to the
 * GPU. On NVIDIA a shader access to an unmapped device address does not
 * fault cleanly: the context stalls until NVRM reports Xid 109 (CTX SWITCH
 * TIMEOUT) and the device is lost (analysis/story-loading.md section 9).
 * Backend buffers the title created never reach this miss path: their
 * GetGPUVirtualAddress is a title-space VA that is always in the range map
 * (see "Title-space GPU VAs of backend buffers" below). */
uint64_t mem_backing_bytes(uint64_t va) {
    AcquireSRWLockShared(&lock);
    const range_ent *r = buffer_range_for(va, 1);
    uint64_t n = r && va >= r->va && va - r->va < r->size ? r->size - (va - r->va) : 0;
    ReleaseSRWLockShared(&lock);
    return n;
}

uint64_t mem_translate_va(uint64_t va) {
    uint64_t gpu = translate_buffer_range(va, 1);
    if (gpu != va || !va || !mem_device) return gpu;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        /* Not CPU memory: expected to be a backend GPU VA. Diagnostics: log
         * each new 64 KiB page passed through, so a stale or garbage address
         * reaching the GPU (a stall: Xid 109) is visible. */
        static volatile LONG64 seen[256];
        static volatile LONG n;
        uint64_t key = va >> 16;
        int known = 0;
        for (int i = 0; i < 256 && !known; i++) known = (uint64_t)seen[i] == key;
        if (!known) {
            LONG k = InterlockedIncrement(&n);
            seen[(k - 1) & 255] = (LONG64)key;
            if (k <= 512)
                vs_log("d3d12_xs: passthrough va %#llx (state %#lx protect %#lx) caller %p #%ld", (unsigned long long)va,
                       (unsigned long)mbi.State, (unsigned long)mbi.Protect, __builtin_return_address(0), (long)k);
        }
        return gpu;
    }
    uint64_t base;
    ID3D12Resource *res = implicit_buffer(mem_device, va, 1, &base);
    if (res) return ID3D12Resource_GetGPUVirtualAddress(res) + (va - base);
    note_untranslated(va, "root/view");
    return gpu;
}

/* ---- Xbox placed textures --------------------------------------------------
 * The title owns the CPU-visible placement even when the desktop image lives
 * in a separate Vulkan allocation. Keep that placement with the COM object so
 * a recycled backend pointer cannot inherit an old title VA. */
static const GUID texture_placement_id = {0xc5d27df6, 0xa0b7, 0x47ca, {0xa1, 0xf5, 0x75, 0xd7, 0xd3, 0x0d, 0xc0, 0x18}};
typedef struct { uint64_t va; uint64_t cpu_map; } texture_placement;
typedef uint64_t(WINAPI *PFN_GpuVa)(void *);
typedef HRESULT(WINAPI *PFN_Map)(void *, UINT, const D3D12_RANGE *, void **);
typedef void(WINAPI *PFN_Unmap)(void *, UINT, const D3D12_RANGE *);
typedef ULONG(WINAPI *PFN_ReleaseResource)(void *);
static struct {
    void **vtbl;
    PFN_Map map;
    PFN_Unmap unmap;
    PFN_GpuVa gpu_va;
    PFN_ReleaseResource release;
} texture_hooks[4];
static volatile LONG ntexture_hooks;

static texture_placement get_texture_placement(ID3D12Resource *res) {
    texture_placement placement = {0};
    UINT size = sizeof placement;
    if (FAILED(ID3D12Resource_GetPrivateData(res, &texture_placement_id, &size, &placement)))
        return (texture_placement){0};
    return placement;
}

static LONG texture_hook_index(void *res) {
    void **vt = *(void ***)res;
    for (LONG i = 0; i < ntexture_hooks; i++)
        if (texture_hooks[i].vtbl == vt) return i;
    return -1;
}

/* ---- Stale placements -------------------------------------------------------
 * On the console the GPU reaches title memory through its page tables: when
 * the title maps other physical pages at a VA (XMemMapPhysicalPages[Scatter],
 * unmapping, the queue page-mapping update), every buffer, root argument and
 * view at that VA follows. Here a backend buffer addresses the physical pages
 * it was created over (a chunk-view offset, or host pages pinned by a VA
 * import), and the range map translated the VA to it for as long as the range
 * lived (implicit lookups: forever). GPU writes through such a stale range
 * land in pages the title may meanwhile use for other data
 * (analysis/story-loading.md section 11, candidate 3).
 *
 * Placed and implicit buffer ranges and VA-import heaps over physical memory
 * record their pages. Before every lookup, placement and submission the xmem
 * map-change log is drained; a range over a changed VA whose pages differ is
 * logged and dropped, so the next lookup places over the pages mapped now
 * (implicit ranges, root arguments, raw V#s), and resource-relative uses of a
 * title placed buffer (copies, ExecuteIndirect, views of the resource) get a
 * buffer re-placed over the current pages (mem_buffer_backing). A remapped
 * VA-import heap is never reused for new lookups. Views created before the
 * remap keep the old placement (counted as lookups in the log).
 * VISPOT_STALE_PLACEMENTS=0 only detects and logs. */
static int stale_fix(void) {
    static int v = -1;
    if (v < 0) {
        char e[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_STALE_PLACEMENTS", e, sizeof e);
        v = !(n == 1 && e[0] == '0');
    }
    return v;
}

/* Title placed buffers by resource (open addressing; caller holds lock). */
#define PLACED_TOMB ((ID3D12Resource *)(uintptr_t)1)
typedef struct {
    ID3D12Resource *res;       /* the title's buffer (key) */
    ID3D12Resource *cur;       /* backend buffer over the pages mapped at va now (res until re-placed) */
    uint64_t va, width, delta; /* cur starts `delta` bytes before va (64 KiB placement alignment) */
    D3D12_RESOURCE_DESC desc;  /* backend description, unwidened */
    int stale;                 /* range dropped after a remap: re-place before the next resource use */
} placed_ent;
static placed_ent *ptab;
static uint32_t pcap, pused; /* pused: live entries + tombstones */
static LONG plive;
static uint32_t phash(const void *res, uint32_t cap) {
    return (uint32_t)(((uint64_t)(uintptr_t)res >> 4) * 0x9e3779b97f4a7c15ull >> 32) & (cap - 1);
}
static placed_ent *placed_find(const void *res) {
    if (!pcap || !res || res == PLACED_TOMB) return NULL;
    for (uint32_t i = phash(res, pcap), n = 0; n < pcap; n++, i = (i + 1) & (pcap - 1)) {
        if (!ptab[i].res) return NULL;
        if (ptab[i].res == res) return &ptab[i];
    }
    return NULL;
}
static placed_ent *placed_insert(const placed_ent *e) {
    placed_ent *old = placed_find(e->res); /* a recycled resource pointer */
    if (old) {
        *old = *e;
        return old;
    }
    if ((pused + 1) * 4 >= pcap * 3) {
        uint32_t cap = pcap ? pcap : 1024;
        while ((uint32_t)(plive + 1) * 2 >= cap) cap *= 2;
        placed_ent *t = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof *t);
        if (!t) return NULL;
        for (uint32_t i = 0; i < pcap; i++) {
            if (!ptab[i].res || ptab[i].res == PLACED_TOMB) continue;
            uint32_t j = phash(ptab[i].res, cap);
            while (t[j].res) j = (j + 1) & (cap - 1);
            t[j] = ptab[i];
        }
        if (ptab) HeapFree(GetProcessHeap(), 0, ptab);
        ptab = t;
        pcap = cap;
        pused = (uint32_t)plive;
    }
    uint32_t j = phash(e->res, pcap);
    while (ptab[j].res && ptab[j].res != PLACED_TOMB) j = (j + 1) & (pcap - 1);
    if (!ptab[j].res) pused++;
    ptab[j] = *e;
    plive++;
    return &ptab[j];
}

/* Re-placements the title no longer uses are released 256 retirements later
 * (GPU work recorded before may still reference them). Caller holds lock. */
static void retire_locked(ID3D12Resource *r) {
    static ID3D12Resource *ring[256];
    static unsigned n;
    ID3D12Resource **slot = &ring[n++ % 256];
    if (*slot) {
        LONG i = texture_hook_index(*slot);
        if (i >= 0) texture_hooks[i].release(*slot); /* original Release: `lock` is held */
        else ID3D12Resource_Release(*slot);
    }
    *slot = r;
}

static void placed_forget_locked(void *res) {
    placed_ent *p = placed_find(res);
    if (!p) return;
    const range_ent *r = range_at_or_before(p->va);
    while (r && r->va == p->va) {
        const range_ent *prev = r == ranges ? NULL : r - 1;
        if (r->res == res && r->kind == RK_PLACED) drop_range((unsigned)(r - ranges));
        r = prev;
    }
    if (p->cur && p->cur != p->res) retire_locked(p->cur);
    p->res = PLACED_TOMB;
    p->cur = NULL;
    plive--;
}

/* Builds a backend buffer for title placed buffer p over the pages mapped at
 * its VA now. Caller holds lock (exclusive). */
static int replace_locked(placed_ent *p) {
    static volatile LONG done, fails;
    heap_loc loc;
    ID3D12Resource *res = NULL;
    HRESULT hr = E_FAIL;
    if (mem_device && heap_for((const uint8_t *)(uintptr_t)p->va, p->width, &loc)) {
        D3D12_RESOURCE_DESC d = p->desc;
        uint64_t off = p->va - loc.va_base, delta = off & 0xffff;
        d.Width = p->width + delta;
        hr = ID3D12Device_CreatePlacedResource(mem_device, loc.h->heap, off - delta, &d, D3D12_RESOURCE_STATE_COMMON,
                                               NULL, &IID_ID3D12Resource, (void **)&res);
        if (SUCCEEDED(hr)) {
            add_range_kind(p->va, p->width, ID3D12Resource_GetGPUVirtualAddress(res) + delta, p->res, 1, RK_PLACED,
                           !!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
            if (p->cur && p->cur != p->res) retire_locked(p->cur);
            p->cur = res;
            p->delta = delta;
            p->stale = 0;
            LONG k = InterlockedIncrement(&done);
            if (k <= 32 || vs_should_log(k))
                vs_log("d3d12_xs: re-placed title buffer %p (va %#llx+%#llx) over the pages mapped now: %s heap %p "
                       "offset %#llx #%ld", (void *)p->res, (unsigned long long)p->va, (unsigned long long)p->width,
                       loc.h->chunk ? "chunk" : "VA", (void *)loc.h->heap, (unsigned long long)(off - delta), (long)k);
            return 1;
        }
    }
    LONG k = InterlockedIncrement(&fails);
    if (k <= 16 || vs_should_log(k))
        vs_log("d3d12_xs: cannot re-place title buffer %p (va %#llx+%#llx) after a remap (%s, hr %#lx): its old "
               "placement stays in use #%ld", (void *)p->res, (unsigned long long)p->va, (unsigned long long)p->width,
               heap_why ? heap_why : "?", (unsigned long)hr, (long)k);
    return 0;
}

/* Backend buffer behind title resource `res` for resource-relative use (res
 * itself unless re-placed after a remap) and its backend start shift. */
ID3D12Resource *mem_buffer_backing(void *res, uint64_t *delta, uint64_t *width) {
    if (delta) *delta = 0;
    if (!res || !pcap) return res;
    sync_maps("resource use");
    AcquireSRWLockShared(&lock);
    int excl = 0;
    placed_ent *p = placed_find(res);
    if (p && p->stale) {
        ReleaseSRWLockShared(&lock);
        AcquireSRWLockExclusive(&lock);
        excl = 1;
        p = placed_find(res);
        if (p && p->stale) replace_locked(p);
    }
    ID3D12Resource *cur = res;
    if (p) {
        cur = p->cur ? p->cur : (ID3D12Resource *)res;
        if (delta) *delta = p->delta; /* of p->cur */
        if (width) *width = p->width;
    }
    if (excl) ReleaseSRWLockExclusive(&lock);
    else ReleaseSRWLockShared(&lock);
    return cur;
}

/* ---- map-change sync ---- */
static uint64_t seen_gen, change_seq;
static volatile LONG stale_events;
static LONG64 stale_kind[4], stale_bytes, stale_writable, stale_old_free, stale_heaps;
static const char *const kind_name[] = {"texture", "placed buffer", "implicit VA lookup", "title-VA buffer"};

typedef struct { uintptr_t lo, hi; } va_span;
static int span_cmp(const void *a, const void *b) {
    uintptr_t x = ((const va_span *)a)->lo, y = ((const va_span *)b)->lo;
    return x < y ? -1 : x > y;
}
/* sp sorted by lo; hmax[k] = max hi of sp[0..k]. */
static int spans_overlap(const va_span *sp, const uintptr_t *hmax, size_t n, uintptr_t lo, uintptr_t hi) {
    size_t a = 0, b = n; /* first span with sp.lo >= hi */
    while (a < b) {
        size_t m = (a + b) / 2;
        if (sp[m].lo < hi) a = m + 1; else b = m;
    }
    return a && hmax[a - 1] > lo;
}

/* Pages of [p0, p0 + n pages) now vs `was`: changed count and first index. */
static uint32_t pages_changed(uintptr_t p0, uint32_t n, const uint32_t *was, uint32_t *first, uint32_t *now_first) {
    uint32_t stack[64], *now = n <= 64 ? stack : HeapAlloc(GetProcessHeap(), 0, n * sizeof *now);
    if (!now) return 0;
    pages_of((const void *)p0, n, now);
    uint32_t changed = 0;
    for (uint32_t k = 0; k < n; k++)
        if (now[k] != was[k] && !changed++) {
            *first = k;
            *now_first = now[k];
        }
    if (now != stack) HeapFree(GetProcessHeap(), 0, now);
    return changed;
}

/* Caller holds lock (exclusive). Returns 1 when range j was dropped. */
static int check_range(unsigned j, const char *where) {
    range_ent *r = &ranges[j];
    uint32_t first = 0, now = 0, changed = pages_changed(r->va & ~(PG - 1), r->npages, r->pfns, &first, &now);
    if (!changed) return 0;
    uint32_t old = r->pfns[first], st = page_state && old != UINT32_MAX ? page_state(old) : 0;
    int fix = stale_fix();
    stale_kind[r->kind]++;
    stale_bytes += r->size;
    stale_writable += r->writable;
    stale_old_free += old != UINT32_MAX && !(st & 1);
    LONG k = InterlockedIncrement(&stale_events);
    if (k <= 64 || vs_should_log(k))
        vs_log("d3d12_xs: stale %s %#llx+%#llx (%s, res %p): %u of %u pages remapped since placement (page +%u: "
               "%#x -> %#x; old page %s, %u VA mapping(s), %u live GPU placement(s)), %ld lookups through it, found "
               "at %s: %s [#%ld: placed %lld, implicit %lld, %lld MiB, %lld GPU-writable, %lld with the old page "
               "already free, %lld VA-import heaps]",
               kind_name[r->kind], (unsigned long long)r->va, (unsigned long long)r->size,
               r->kind == RK_PLACED ? (r->writable ? "UAV, GPU-writable" : "no UAV flag") : "UAV-capable",
               (void *)r->res, changed, r->npages, first, old, now,
               old == UINT32_MAX ? "was unmapped" : (st & 1) ? ((st & 2) ? "freed while mapped" : "allocated") : "FREE",
               (st >> 8) & 0xffff, st >> 24, (long)r->uses, where,
               fix ? "dropped (next use follows the current mapping)" : "kept (VISPOT_STALE_PLACEMENTS=0)", (long)k,
               (long long)stale_kind[RK_PLACED], (long long)stale_kind[RK_IMPLICIT], (long long)(stale_bytes >> 20),
               (long long)stale_writable, (long long)stale_old_free, (long long)stale_heaps);
    if (!fix) {
        r->stale_logged = 1;
        return 0;
    }
    if (r->kind == RK_PLACED) {
        placed_ent *p = placed_find(r->res);
        if (p) p->stale = 1;
    }
    drop_range(j);
    return 1;
}

static void check_heap(heap_ent *h, const char *where) {
    uint32_t first = 0, now = 0, changed = pages_changed((uintptr_t)h->base, h->npages, h->pfns, &first, &now);
    if (!changed) return;
    h->stale = 1;
    stale_heaps++;
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 32 || vs_should_log(k))
        vs_log("d3d12_xs: VA-import heap %p+%#llx: %u of %u pages remapped since import (page +%u: %#x -> %#x), "
               "found at %s: %s #%ld (%u heaps)", (void *)h->base, (unsigned long long)h->size, changed, h->npages,
               first, h->pfns[first], now, where,
               stale_fix() ? "not reused for lookups over remapped pages" : "kept (detect only)", (long)k, nheaps);
}

/* Caller holds lock (exclusive). */
static void sync_maps_locked(const char *where) {
    uint64_t g = map_generation();
    if (g == seen_gen) return;
    seen_gen = g;
    enum { CAP = 512 };
    static uintptr_t cva[CAP], hmax[CAP];
    static uint64_t clen[CAP];
    static va_span sp[CAP];
    for (;;) {
        SIZE_T n = map_changes(&change_seq, cva, clen, CAP);
        int all = n == (SIZE_T)-1;
        if (!all && !n) break;
        size_t m = 0;
        if (!all) {
            for (SIZE_T k = 0; k < n; k++) sp[m++] = (va_span){cva[k], cva[k] + (uintptr_t)clen[k]};
            qsort(sp, m, sizeof *sp, span_cmp);
            for (size_t k = 0; k < m; k++) hmax[k] = k && hmax[k - 1] > sp[k].hi ? hmax[k - 1] : sp[k].hi;
        }
        for (unsigned i = 0; i < nheaps; i++) {
            heap_ent *h = &heaps[i];
            if (!h->pfns || h->stale) continue;
            if (all || spans_overlap(sp, hmax, m, (uintptr_t)h->base, (uintptr_t)h->base + (uintptr_t)h->npages * PG))
                check_heap(h, where);
        }
        for (unsigned j = 0; j < nranges;) {
            const range_ent *r = &ranges[j];
            uintptr_t lo = (uintptr_t)(r->va & ~(PG - 1));
            if (r->pfns && !r->stale_logged && (all || spans_overlap(sp, hmax, m, lo, lo + (uintptr_t)r->npages * PG)) &&
                check_range(j, where))
                continue; /* dropped: j is the next range now */
            j++;
        }
        if (!all && n < CAP) break;
    }
}

static void sync_maps(const char *where) {
    if (!map_generation || !map_changes || !pages_of || map_generation() == seen_gen) return;
    AcquireSRWLockExclusive(&lock);
    sync_maps_locked(where);
    ReleaseSRWLockExclusive(&lock);
}

/* Keep the ranges that extend the furthest in start order. An enclosed
 * alias cannot cover any span the outer range cannot already serve. Remaining
 * starts and ends both increase, so a shader can search for a single backing
 * that covers the entire access even when two title placements overlap. */
BOOL mem_snapshot_title_va(mem_va_snapshot *snapshot) {
    *snapshot = (mem_va_snapshot){0};
    HANDLE heap = GetProcessHeap();
    AcquireSRWLockExclusive(&lock);
    if (map_generation && map_changes && pages_of) sync_maps_locked("shader VA snapshot");
    for (uint32_t i = 0; i < pcap; ++i)
        if (ptab[i].res && ptab[i].res != PLACED_TOMB && ptab[i].stale)
            replace_locked(&ptab[i]);
    if (!nranges) {
        ReleaseSRWLockExclusive(&lock);
        return TRUE;
    }
    snapshot->ranges = HeapAlloc(heap, 0, nranges * sizeof *snapshot->ranges);
    snapshot->refs = HeapAlloc(heap, 0, nranges * sizeof *snapshot->refs);
    if (!snapshot->ranges || !snapshot->refs) {
        ReleaseSRWLockExclusive(&lock);
        mem_release_title_va(snapshot);
        *snapshot = (mem_va_snapshot){0};
        return FALSE;
    }
    uint64_t last_end = 0;
    for (unsigned i = 0; i < nranges;) {
        /* Within an equal-start group, prefer the longest range, then
         * the newest (as in the CPU interval map's predecessor search). */
        const range_ent *best = NULL;
        const uint64_t lo = ranges[i].va;
        do {
            const range_ent *r = &ranges[i++];
            if (r->buffer && r->res && lo && r->gpu && r->size &&
                r->size <= UINT64_MAX - lo && r->size <= UINT64_MAX - r->gpu &&
                (!best || r->size >= best->size))
                best = r;
        } while (i < nranges && ranges[i].va == lo);
        if (!best || lo + best->size <= last_end) continue;
        last_end = lo + best->size;
        snapshot->ranges[snapshot->count++] = (mem_va_range){lo, last_end, best->gpu};
        placed_ent *placed = best->kind == RK_PLACED ? placed_find(best->res) : NULL;
        /* The application owns ordinary resource lifetimes. Keep shim-owned
         * replacements alive across later submissions that re-place them. */
        if (placed && placed->cur != placed->res) {
            ID3D12Resource_AddRef(placed->cur);
            snapshot->refs[snapshot->nrefs++] = placed->cur;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return TRUE;
}

void mem_release_title_va(mem_va_snapshot *snapshot) {
    for (size_t i = 0; i < snapshot->nrefs; ++i)
        ID3D12Resource_Release(snapshot->refs[i]);
    if (snapshot->refs) HeapFree(GetProcessHeap(), 0, snapshot->refs);
    if (snapshot->ranges) HeapFree(GetProcessHeap(), 0, snapshot->ranges);
}

/* Before every submission (d3d12_xs.c queue_execute). */
void mem_sync_placements(void) { sync_maps("submission"); }

static uint64_t title_buffer_va(void *res, LONG hook, uint64_t backend);
static int backend_caller(const void *ret, LONG hook);
static uint64_t WINAPI res_gpu_va(void *res) {
    LONG i = texture_hook_index(res);
    uint64_t va = i >= 0 ? texture_hooks[i].gpu_va(res) : 0;
    if (va) /* a buffer */
        return backend_caller(__builtin_return_address(0), i) ? va : title_buffer_va(res, i, va);
    va = get_texture_placement(res).va;
    if (!va) { /* a texture with no title memory: Xbox callers treat this as a CPU address */
        static volatile LONG n;
        LONG k = InterlockedIncrement(&n);
        if (vs_should_log(k)) {
            D3D12_RESOURCE_DESC d;
            ((ID3D12Resource *)res)->lpVtbl->GetDesc((ID3D12Resource *)res, &d);
            vs_log("d3d12_xs: GetGPUVirtualAddress of texture %p (%llux%u fmt %u) without title memory -> 0 #%ld caller=%p",
                   res, (unsigned long long)d.Width, d.Height, d.Format, k, __builtin_return_address(0));
        }
    }
    return va;
}

/* Xbox Map(0) of a placed texture returns its base VA whatever the layout:
 * the title computes subresource and tile offsets itself (XG layouts; story
 * loading writes a tiled lookup texture this way), and texture_upload.c
 * detiles title-memory writes into the backend image. VISPOT_TEX_MAP_TILED=0
 * limits this to linear single-subresource placements. */
static int map_any_placed(void) {
    static int v = -1;
    if (v < 0) {
        char e[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_TEX_MAP_TILED", e, sizeof e);
        v = !(n == 1 && e[0] == '0');
    }
    return v;
}
static HRESULT WINAPI res_map(void *res, UINT subresource, const D3D12_RANGE *read, void **data) {
    texture_placement placement = get_texture_placement(res);
    if (subresource == 0 && (placement.cpu_map || (placement.va && map_any_placed()))) {
        void *ptr = (void *)(uintptr_t)placement.va;
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(ptr, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            static volatile LONG n;
            LONG k = InterlockedIncrement(&n);
            if (vs_should_log(k))
                vs_log("d3d12_xs: Map of placed texture %p at %p: memory not committed (state %#lx prot %#lx) #%ld caller=%p",
                       res, ptr, (unsigned long)mbi.State, (unsigned long)mbi.Protect, k, __builtin_return_address(0));
            return E_INVALIDARG;
        }
        if (data) *data = ptr;
        tex_watch_mapped(res);
        if (GetEnvironmentVariableA("VISPOT_TEXTURE_MAP_TRACE", NULL, 0))
            vs_log("d3d12_xs: Map linear placed texture %p -> title memory %p", res, ptr);
        return S_OK;
    }
    LONG i = texture_hook_index(res);
    HRESULT hr = i >= 0 ? texture_hooks[i].map(res, subresource, read, data) : E_FAIL;
    if (FAILED(hr) || (data && !*data)) {
        static volatile LONG n;
        LONG k = InterlockedIncrement(&n);
        if (vs_should_log(k)) {
            D3D12_RESOURCE_DESC d;
            ((ID3D12Resource *)res)->lpVtbl->GetDesc((ID3D12Resource *)res, &d);
            vs_log("d3d12_xs: unmappable texture %p: dim %d %llux%ux%u mips %u fmt %d layout %#x flags %#x, title VA %#llx",
                   res, d.Dimension, (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.Format,
                   (unsigned)d.Layout, (unsigned)d.Flags, (unsigned long long)placement.va);
        }
        if (vs_should_log(k))
            vs_log("d3d12_xs: Map of texture %p sub %u failed %#lx #%ld caller=%p", res, subresource,
                   (unsigned long)hr, k, __builtin_return_address(0));
    }
    return hr;
}

static void WINAPI res_unmap(void *res, UINT subresource, const D3D12_RANGE *written) {
    /* Title memory persists across Map/Unmap. Upload to the backend image is a
     * separate operation from CPU mapping. */
    texture_placement placement = get_texture_placement(res);
    if (subresource == 0 && (placement.cpu_map || (placement.va && map_any_placed()))) return;
    LONG i = texture_hook_index(res);
    if (i >= 0) texture_hooks[i].unmap(res, subresource, written);
}

static ULONG release_texture_resource(void *res, BOOL staging) {
    LONG i = texture_hook_index(res);
    if (i < 0) return 0;
    if (!get_texture_placement(res).va) {
        /* A buffer the title placed at a VA: its range, table entry and any
         * re-placement go with it (the range used to outlive the buffer, so
         * later lookups at that VA handed out the destroyed resource). */
        int placed = 0;
        /* Lock order is `lock` then the texture lock: a thread that holds the
         * texture lock (texture_upload.c releasing its own staging buffers,
         * never title-placed) must not take `lock` here. Taking it deadlocked
         * against CreatePlacedResourceX (holds `lock`, wants the texture
         * lock) during story loading (run all13, stall watchdog). */
        if (pcap && !tex_lock_is_held()) {
            AcquireSRWLockShared(&lock);
            placed = placed_find(res) != NULL;
            ReleaseSRWLockShared(&lock);
        }
        if (!placed) return texture_hooks[i].release(res);
        AcquireSRWLockExclusive(&lock);
        ULONG refs = texture_hooks[i].release(res);
        if (!refs) placed_forget_locked(res);
        ReleaseSRWLockExclusive(&lock);
        return refs;
    }
    AcquireSRWLockExclusive(&lock);
    tex_lock();
    ULONG refs = texture_hooks[i].release(res);
    if (tex_release_placement(res, refs, staging)) {
        for (unsigned j = 0; j < nranges; ++j) {
            if (ranges[j].res != res) continue;
            drop_range(j);
            break;
        }
    }
    tex_unlock();
    ReleaseSRWLockExclusive(&lock);
    return refs;
}

static ULONG WINAPI res_release(void *res) {
    return release_texture_resource(res, FALSE);
}

void mem_release_staged_texture(ID3D12Resource *res) {
    release_texture_resource(res, TRUE);
}

/* Installs the Map/Unmap/GetGPUVirtualAddress/Release hooks on the backend
 * vtable of `res` (shared by all of the backend's resources). Returns the hook
 * index or -1. */
static LONG hook_resource_vtbl(void *res) {
    static SRWLOCK hook_lock = SRWLOCK_INIT;
    LONG i = texture_hook_index(res);
    if (i >= 0) return i;
    AcquireSRWLockExclusive(&hook_lock);
    i = texture_hook_index(res);
    if (i < 0 && ntexture_hooks < (LONG)ARRAYSIZE(texture_hooks)) {
        void **vt = *(void ***)res;
        DWORD old;
        if (VirtualProtect(&vt[2], 10 * sizeof(void *), PAGE_READWRITE, &old)) {
            i = ntexture_hooks;
            texture_hooks[i].vtbl = vt;
            texture_hooks[i].map = (PFN_Map)vt[8];
            texture_hooks[i].unmap = (PFN_Unmap)vt[9];
            texture_hooks[i].gpu_va = (PFN_GpuVa)vt[11];
            texture_hooks[i].release = (PFN_ReleaseResource)vt[2];
            InterlockedIncrement(&ntexture_hooks);
            InterlockedExchangePointer(&vt[8], (void *)res_map);
            InterlockedExchangePointer(&vt[9], (void *)res_unmap);
            InterlockedExchangePointer(&vt[11], (void *)res_gpu_va);
            InterlockedExchangePointer(&vt[2], (void *)res_release);
            VirtualProtect(&vt[2], 10 * sizeof(void *), old, &old);
        }
    }
    ReleaseSRWLockExclusive(&hook_lock);
    return i;
}

/* Caller holds lock. */
static BOOL record_tex_va(ID3D12Resource *res, uint64_t va, const D3D12_RESOURCE_DESC *desc) {
    /* Only expose the base of single-subresource linear placements. Other
     * layouts need subresource addressing and, for tiled images, detiling. */
    const UINT xbox_linear = 0x100; /* XG_LAYOUT_SWIZZLED | ADDR_SW_LINEAR */
    texture_placement placement = {va,
        (desc->Layout == xbox_linear || desc->Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR) &&
        desc->MipLevels == 1 && desc->DepthOrArraySize == 1 &&
        !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)};
    if (hook_resource_vtbl(res) < 0) return FALSE;
    return SUCCEEDED(ID3D12Resource_SetPrivateData(res, &texture_placement_id, sizeof placement, &placement));
}

/* Texture already placed at `va` (caller holds `lock`). */
static ID3D12Resource *texture_at_locked(uint64_t va) {
    const range_ent *r = range_at_or_before(va);
    while (r && r->va == va) {
        if (!r->buffer) return r->res;
        if (r == ranges) break;
        --r;
    }
    return NULL;
}
/* ---- Title-space GPU VAs of backend buffers -------------------------------
 * Buffers the title or its middleware create through the backend (committed
 * slots 27/127/CreateCommittedResourceX, reserved, desktop-placed) have
 * Vulkan buffer device addresses. On NVIDIA these lie in the same low numeric
 * range as the title's committed memory (0x00cf0000-0x65af0000 and up), so a
 * device address handed to the title is indistinguishable from a title VA
 * once the title passes it back (root CBV/SRV/UAV, views, BOP writes):
 * mem_translate_va saw "committed title memory", imported it and the GPU read
 * unrelated title pages (FidelityFX's constant ring: FSR pass 57a131cef0ee524b
 * looped forever on a zero stride, Xid 109; analysis/story-loading.md
 * section 10). No test on the number itself can be exact, because the same
 * value is a valid title VA too.
 *
 * So, as on Xbox (one address space; Map == GetGPUVirtualAddress), the title
 * never sees a device address. Its GetGPUVirtualAddress of a buffer returns
 * an address in the title's own process address space that no title
 * allocation can occupy, registered in the range map like title memory:
 *  - CPU-visible buffers (UPLOAD, READBACK, CPU-visible CUSTOM): the backend's
 *    persistent Map pointer, i.e. exactly what Map returns (the driver owns
 *    that mapping, so it is never title memory);
 *  - other buffers: a PAGE_NOACCESS reservation of the buffer's size, held
 *    until the buffer is destroyed (nothing else can be mapped there).
 * Buffers placed at a title VA (CreatePlacedResourceX) return that VA.
 * Every title VA that reaches the shim therefore has one meaning; a genuine
 * title VA numerically inside some backend buffer's device range is still
 * title memory (it is not in the range map, so the miss import applies).
 * The shim's own calls (and the backend's) keep the device address. */
static const GUID title_va_id = {0x3c7b9e41, 0x5d2a, 0x4f8e, {0x9b, 0x07, 0x61, 0xa4, 0xe2, 0x3f, 0x8c, 0x15}};
static const GUID title_va_token_id = {0x3c7b9e42, 0x5d2a, 0x4f8e, {0x9b, 0x07, 0x61, 0xa4, 0xe2, 0x3f, 0x8c, 0x15}};
static SRWLOCK title_va_lock = SRWLOCK_INIT;
static volatile LONG title_vas[2]; /* live: mapped, reserved */

static void image_range(const void *addr, uintptr_t *lo, uintptr_t *hi) {
    HMODULE m = NULL;
    *lo = *hi = 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)addr, &m) || !m)
        return;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)m;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const uint8_t *)m + dos->e_lfanew);
    *lo = (uintptr_t)m;
    *hi = *lo + nt->OptionalHeader.SizeOfImage;
}
/* Calls from this DLL or from the backend module that owns the hooked vtable. */
static int backend_caller(const void *ret, LONG hook) {
    static uintptr_t self_lo, self_hi, be_lo[ARRAYSIZE(texture_hooks)], be_hi[ARRAYSIZE(texture_hooks)];
    if (!self_hi) image_range((const void *)backend_caller, &self_lo, &self_hi);
    uintptr_t r = (uintptr_t)ret;
    if (r >= self_lo && r < self_hi) return 1;
    if (hook < 0 || hook >= (LONG)ARRAYSIZE(texture_hooks)) return 0;
    if (!be_hi[hook]) image_range((const void *)texture_hooks[hook].gpu_va, &be_lo[hook], &be_hi[hook]);
    return r >= be_lo[hook] && r < be_hi[hook];
}

typedef struct { IUnknownVtbl *vt; LONG refs; uint64_t va; int reserved; } title_va_token;
static HRESULT WINAPI tv_qi(IUnknown *u, REFIID iid, void **out) {
    if (IsEqualGUID(iid, &IID_IUnknown)) { *out = u; u->lpVtbl->AddRef(u); return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI tv_addref(IUnknown *u) { return InterlockedIncrement(&((title_va_token *)u)->refs); }
/* The backend releases the token when the buffer is destroyed: drop its range
 * before the address can be reused (by the driver or, for reservations, by
 * anyone). */
static ULONG WINAPI tv_release(IUnknown *u) {
    title_va_token *t = (title_va_token *)u;
    LONG r = InterlockedDecrement(&t->refs);
    if (r) return r;
    AcquireSRWLockExclusive(&lock);
    for (unsigned j = 0; j < nranges; ++j)
        if (ranges[j].va == t->va && ranges[j].buffer) {
            drop_range(j);
            break;
        }
    ReleaseSRWLockExclusive(&lock);
    if (t->reserved) VirtualFree((void *)(uintptr_t)t->va, 0, MEM_RELEASE);
    InterlockedDecrement(&title_vas[t->reserved]);
    HeapFree(GetProcessHeap(), 0, t);
    return 0;
}
static IUnknownVtbl tv_vtbl = {tv_qi, tv_addref, tv_release};

static uint64_t stored_title_va(void *res) {
    uint64_t va = 0;
    UINT n = sizeof va;
    if (FAILED(ID3D12Resource_GetPrivateData((ID3D12Resource *)res, &title_va_id, &n, &va)) || n != sizeof va) return 0;
    return va;
}

static uint64_t title_buffer_va(void *res, LONG hook, uint64_t backend) {
    uint64_t va = stored_title_va(res);
    if (va) {
        static volatile LONG calls;
        LONG k = InterlockedIncrement(&calls);
        if (k <= 8 || vs_should_log(k))
            vs_log("d3d12_xs: title GetGPUVirtualAddress of buffer %p -> %#llx (device %#llx) #%ld", res,
                   (unsigned long long)va, (unsigned long long)backend, (long)k);
        return va;
    }
    AcquireSRWLockExclusive(&title_va_lock);
    va = stored_title_va(res);
    if (va) goto done;
    va = backend;
    D3D12_RESOURCE_DESC d;
    void **vt = *(void ***)res;
    void *fn = abi_original(vt, 10);
    ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(res, &d);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !d.Width) goto done;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_HEAP_FLAGS hf;
    int cpu = SUCCEEDED(ID3D12Resource_GetHeapProperties((ID3D12Resource *)res, &hp, &hf)) &&
              (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_READBACK ||
               (hp.Type == D3D12_HEAP_TYPE_CUSTOM && hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
                hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN));
    void *p = NULL;
    const D3D12_RANGE none = {0, 0};
    if (cpu && FAILED(texture_hooks[hook].map(res, 0, &none, &p))) p = NULL;
    int reserved = !p;
    if (reserved) p = VirtualAlloc(NULL, (SIZE_T)((d.Width + 0xffff) & ~(uint64_t)0xffff), MEM_RESERVE, PAGE_NOACCESS);
    title_va_token *t = p ? HeapAlloc(GetProcessHeap(), 0, sizeof *t) : NULL;
    if (!t) {
        if (p && reserved) VirtualFree(p, 0, MEM_RELEASE);
        static volatile LONG fails;
        LONG k = InterlockedIncrement(&fails);
        if (vs_should_log(k))
            vs_log("d3d12_xs: no title-space GPU VA for buffer %p (%#llx B): the title gets device address %#llx #%ld",
                   res, (unsigned long long)d.Width, (unsigned long long)backend, (long)k);
        goto done;
    }
    AcquireSRWLockExclusive(&lock);
    int added = add_range((uint64_t)(uintptr_t)p, d.Width, backend, (ID3D12Resource *)res, 1);
    ReleaseSRWLockExclusive(&lock);
    if (!added) {
        HeapFree(GetProcessHeap(), 0, t);
        if (reserved) VirtualFree(p, 0, MEM_RELEASE);
        vs_log("d3d12_xs: range map full: buffer %p keeps device address %#llx", res, (unsigned long long)backend);
        goto done;
    }
    va = (uint64_t)(uintptr_t)p;
    *t = (title_va_token){&tv_vtbl, 1, va, reserved};
    InterlockedIncrement(&title_vas[reserved]);
    ID3D12Resource_SetPrivateData((ID3D12Resource *)res, &title_va_id, sizeof va, &va);
    ((ID3D12Object *)res)->lpVtbl->SetPrivateDataInterface((ID3D12Object *)res, &title_va_token_id, (const IUnknown *)t);
    tv_release((IUnknown *)t); /* the buffer holds it now */
    static volatile LONG made;
    LONG k = InterlockedIncrement(&made);
    if (k <= 8 || vs_should_log(k))
        vs_log("d3d12_xs: buffer %p (%#llx B, heap type %d) title GPU VA %#llx (%s) -> device %#llx #%ld [live %ld mapped, "
               "%ld reserved]", res, (unsigned long long)d.Width, cpu ? (int)hp.Type : 0, (unsigned long long)va,
               reserved ? "reserved" : "= Map pointer", (unsigned long long)backend, (long)k, (long)title_vas[0],
               (long)title_vas[1]);
done:
    ReleaseSRWLockExclusive(&title_va_lock);
    return va;
}

/* Diagnostics: a CPU pointer to `n` bytes at title VA `va`. A backend
 * buffer's title VA reads through the backend mapping (the Map pointer of a
 * CPU-visible buffer is a host mapping Wine's VirtualQuery does not report);
 * other title VAs read as is when committed. NULL when not CPU-readable. */
const void *mem_cpu_view(uint64_t va, size_t n) {
    sync_maps("lookup");
    AcquireSRWLockShared(&lock);
    const range_ent *r = buffer_range_for(va, n);
    ID3D12Resource *res = r ? r->res : NULL;
    uint64_t base = r ? r->va : 0;
    ReleaseSRWLockShared(&lock);
    if (res && stored_title_va(res) == base) {
        LONG i = texture_hook_index(res);
        void *p = NULL;
        const D3D12_RANGE none = {0, 0};
        if (i >= 0 && SUCCEEDED(texture_hooks[i].map(res, 0, &none, &p)) && p) return (uint8_t *)p + (va - base);
        return NULL;
    }
    MEMORY_BASIC_INFORMATION mbi;
    for (const uint8_t *a = (const uint8_t *)(uintptr_t)va, *end = a + n; a < end;
         a = (const uint8_t *)mbi.BaseAddress + mbi.RegionSize)
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return NULL;
    return (const void *)(uintptr_t)va;
}

static volatile LONG materialized_views; /* VA-only SRV textures created by mem_materialize_texture */

/* Device +0x428 (slot 133). */
HRESULT WINAPI dev_create_placed_resource_x(void *obj, uint64_t va, const D3D12_RESOURCE_DESC *desc,
                                            UINT state, const D3D12_CLEAR_VALUE *clear,
                                            const GUID *iid, void **out) {
    static volatile LONG logged;
    ID3D12Device *real = xobj_real(obj);
    if (!out || !desc) return E_INVALIDARG;
    *out = NULL;
    D3D12_RESOURCE_DESC d = *desc;
    if (InterlockedIncrement(&logged) <= 8 || d.Layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
        vs_log("d3d12_xs: CreatePlacedResourceX(va=%#llx dim=%d w=%llu h=%u d=%u mips=%u fmt=%d "
               "layout=%d flags=%#x state=%#x)", (unsigned long long)va, d.Dimension,
               (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.Format,
               d.Layout, d.Flags, state);
    mem_desc_to_desktop(&d);
    ID3D12Resource *res = NULL;
    HRESULT hr;
    title_hold_begin(); /* driver allocations can stall under host-memory pressure */
    sync_maps("placement");
    AcquireSRWLockExclusive(&lock);
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        heap_loc loc;
        if (!heap_for((const uint8_t *)va, d.Width, &loc)) {
            hr = E_OUTOFMEMORY;
            static volatile LONG fails;
            LONG k = InterlockedIncrement(&fails);
            if (k <= 32 || vs_should_log(k))
                vs_log("d3d12_xs: CreatePlacedResourceX buffer va=%#llx size=%#llx FAILED #%ld: %s (alias range %#llx..%#llx)",
                       (unsigned long long)va, (unsigned long long)d.Width, (long)k, heap_why,
                       (unsigned long long)page_view_lo, (unsigned long long)page_view_hi);
            goto out;
        }
        heap_ent *h = loc.h;
        d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        uint64_t off = va - loc.va_base, delta = off & 0xffff, width = d.Width;
        d.Width += delta;
        hr = ID3D12Device_CreatePlacedResource(real, h->heap, off - delta, &d,
                                               D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                                               (void **)&res);
        d.Width = width;
        if (SUCCEEDED(hr)) {
            uint64_t gpu = ID3D12Resource_GetGPUVirtualAddress(res) + delta;
            int uav = !!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            add_range_kind(va, width, gpu, res, 1, RK_PLACED, uav);
            /* GetGPUVirtualAddress returns the title VA, as on Xbox. */
            if (hook_resource_vtbl(res) >= 0) ID3D12Resource_SetPrivateData(res, &title_va_id, sizeof va, &va);
            if (h->chunk) verify_alias(res, delta, (const uint8_t *)(uintptr_t)va, width, "chunk placed buffer");
            placed_ent e = {.res = res, .cur = res, .va = va, .width = width, .delta = delta, .desc = d};
            if (!placed_insert(&e)) vs_log("d3d12_xs: placed-buffer table: out of memory for %p", (void *)res);
            goto out;
        }
    } else {
        ID3D12Resource *prev = texture_at_locked(va);
        if (prev) {
            /* Two backend images at one title VA do not alias: writes to one never
             * reach the other (black-UI investigation). */
            D3D12_RESOURCE_DESC pd;
            void **pvt = *(void ***)prev;
            void *fn = abi_original(pvt, 10);
            ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : pvt[10]))(prev, &pd);
            static volatile LONG dups;
            LONG k = InterlockedIncrement(&dups);
            if (vs_should_log(k))
                vs_log("d3d12_xs: texture placed over an existing texture #%ld at va %#llx: new %llux%u fmt %d flags %#x, "
                       "existing %p %llux%u fmt %d flags %#x (materialized views so far %ld)", k,
                       (unsigned long long)va, (unsigned long long)desc->Width, desc->Height, desc->Format, desc->Flags,
                       (void *)prev, (unsigned long long)pd.Width, pd.Height, pd.Format, pd.Flags,
                       (long)materialized_views);
        }
        D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Alignment = 0;
        /* CPU-sourced 2D textures: a reserved image that texture_upload.c backs
         * while shaders can reach it (residency). Everything else, video planes
         * (tex_video_plane_desc) and any texture the backend cannot reserve get
         * a committed image. */
        BOOL reserved = FALSE;
        if (tex_residency_on() && !tex_video_plane_desc(desc) && d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            d.SampleDesc.Count == 1 &&
            !(d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) &&
            va) {
            VispotXGComputer *computer = NULL;
            D3D12_RESOURCE_ALLOCATION_INFO info;
            real->lpVtbl->GetResourceAllocationInfo(real, &info, 0, 1, &d);
            if (info.SizeInBytes != UINT64_MAX && info.SizeInBytes >= tex_reserved_min() &&
                SUCCEEDED(xg_texture_computer(desc, &computer)) && computer) {
                ((ULONG (WINAPI *)(void *))(*(void ***)computer)[1])(computer); /* Release */
                D3D12_RESOURCE_DESC rd = d;
                rd.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
                reserved = SUCCEEDED(ID3D12Device_CreateReservedResource(real, &rd, D3D12_RESOURCE_STATE_COMMON, NULL,
                                                                         &IID_ID3D12Resource, (void **)&res));
                if (!reserved) {
                    static volatile LONG nres;
                    VS_LOG_ONCE_PER_POW2(nres, "d3d12_xs: reserved texture %llux%u mips %u fmt %d unavailable: committed",
                                         (unsigned long long)d.Width, d.Height, d.MipLevels, d.Format);
                }
            }
        }
        hr = reserved ? S_OK : ID3D12Device_CreateCommittedResource(real, &hp, D3D12_HEAP_FLAG_NONE, &d,
                                                  D3D12_RESOURCE_STATE_COMMON, clear,
                                                  &IID_ID3D12Resource, (void **)&res);
        /* Xbox allows usage combinations some desktop format/GPU pairs reject (e.g.
         * B5G5R5A1 with RT+UAV): retry without UAV, then without RT. */
        static const D3D12_RESOURCE_FLAGS drop[] = {D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        for (unsigned k = 0; FAILED(hr) && hr != E_OUTOFMEMORY && k < 2; k++) {
            if (!(d.Flags & drop[k])) continue;
            D3D12_RESOURCE_FLAGS was = d.Flags;
            d.Flags &= ~drop[k];
            hr = ID3D12Device_CreateCommittedResource(real, &hp, D3D12_HEAP_FLAG_NONE, &d,
                                                      D3D12_RESOURCE_STATE_COMMON,
                                                      (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) ? clear : NULL,
                                                      &IID_ID3D12Resource, (void **)&res);
            static volatile LONG nlog;
            if (InterlockedIncrement(&nlog) <= 16)
                vs_log("d3d12_xs: texture fmt %d %llux%u: flags %#x unsupported by backend, retried with %#x -> %#lx",
                       d.Format, (unsigned long long)d.Width, d.Height, was, d.Flags, (unsigned long)hr);
        }
        if (SUCCEEDED(hr) && record_tex_va(res, va, desc) && !tex_register(real, res, va, desc, reserved) &&
            reserved) {
            /* Untracked: nothing would ever back it. Replace it with a committed
             * image (original Release: `lock` is held). */
            LONG hi = texture_hook_index(res);
            if (hi >= 0) texture_hooks[hi].release(res);
            res = NULL;
            hr = ID3D12Device_CreateCommittedResource(real, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                      clear, &IID_ID3D12Resource, (void **)&res);
            if (SUCCEEDED(hr) && record_tex_va(res, va, desc)) tex_register(real, res, va, desc, FALSE);
            reserved = FALSE;
        }
        if (SUCCEEDED(hr) && res)
            mem_ledger_add(res, reserved ? MEM_RESERVED_TEX : mem_texture_kind(&d),
                           reserved ? 0 : mem_resource_bytes(real, res));
    }
    if (SUCCEEDED(hr)) {
        uint64_t size = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? d.Width : 0;
        uint64_t gpu = size ? ID3D12Resource_GetGPUVirtualAddress(res) : 0;
        add_range(va, size, gpu, res, d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    } else {
        vs_log("d3d12_xs: CreatePlacedResourceX(va=%#llx dim=%d %llux%ux%u fmt=%d flags=%#x) backend failed %#lx",
               (unsigned long long)va, d.Dimension, (unsigned long long)d.Width, d.Height, d.DepthOrArraySize,
               d.Format, d.Flags, (unsigned long)hr);
    }
out:
    ReleaseSRWLockExclusive(&lock);
    title_hold_end();
    if (SUCCEEDED(hr)) {
        if (iid && !IsEqualGUID(iid, &IID_ID3D12Resource)) {
            void *q = NULL;
            if (SUCCEEDED(ID3D12Resource_QueryInterface(res, iid, &q))) {
                ID3D12Resource_Release(res);
                *out = q;
                return S_OK;
            }
        }
        *out = res;
    }
    return hr;
}

/* Xbox lets titles view any GPU-visible VA without creating a resource. On a
 * buffer lookup miss, import the containing allocation/run. */
static ID3D12Resource *implicit_buffer(ID3D12Device *real, uint64_t va, uint64_t size, uint64_t *base);

/* Texture placed exactly at title VA `va` (a T# base), or NULL. */
ID3D12Resource *mem_texture_at(uint64_t va) {
    ID3D12Resource *r0 = NULL;
    AcquireSRWLockShared(&lock);
    const range_ent *r = range_at_or_before(va);
    while (r && r->va == va) {
        if (!r->buffer) { r0 = r->res; break; }
        if (r == ranges) break;
        --r;
    }
    ReleaseSRWLockShared(&lock);
    return r0;
}

ID3D12Resource *mem_materialize_texture(void *device, uint64_t va, const D3D12_RESOURCE_DESC *desc) {
    MEMORY_BASIC_INFORMATION mbi;
    D3D12_RESOURCE_DESC d;
    if (!va || !desc || !ReadProcessMemory(GetCurrentProcess(), desc, &d, sizeof d, NULL) ||
        d.Dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D || d.Dimension > D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        !d.Width || !d.Height || !d.DepthOrArraySize || d.Format == DXGI_FORMAT_UNKNOWN ||
        d.SampleDesc.Count != 1 || !VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return NULL;

    static SRWLOCK view_lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&view_lock);
    ID3D12Resource *res = mem_texture_at(va);
    if (!res) {
        /* VA-only SRVs have no title resource object. Keep the placement's
         * creation reference because the title can copy its descriptor bytes. */
        void *resource = NULL;
        if (SUCCEEDED(dev_create_placed_resource_x(device, va, &d, D3D12_RESOURCE_STATE_COMMON,
                                                  NULL, &IID_ID3D12Resource, &resource))) {
            res = resource;
            LONG k = InterlockedIncrement(&materialized_views);
            if (vs_should_log(k))
                vs_log("d3d12_xs: VA-only view materialized texture #%ld at va %#llx: %llux%u fmt %d", k,
                       (unsigned long long)va, (unsigned long long)d.Width, d.Height, d.Format);
        }
    }
    ReleaseSRWLockExclusive(&view_lock);
    return res;
}

ID3D12Resource *mem_resource_at(uint64_t va, uint64_t *base) {
    ID3D12Resource *r0 = NULL;
    sync_maps("lookup");
    AcquireSRWLockShared(&lock);
    const range_ent *r = buffer_range_for(va, 1);
    if (r) {
        InterlockedIncrement((LONG *)&r->uses);
        r0 = r->res;
        *base = r->va;
    }
    ReleaseSRWLockShared(&lock);
    if (r0) return r0;
    ID3D12Resource *res = mem_device ? implicit_buffer(mem_device, va, 1, base) : NULL;
    if (!res) note_untranslated(va, "resource lookup");
    return res;
}

static ID3D12Resource *implicit_buffer(ID3D12Device *real, uint64_t va, uint64_t size, uint64_t *base) {
    sync_maps("lookup");
    AcquireSRWLockExclusive(&lock);
    ID3D12Resource *res = NULL;
    heap_loc loc;
    heap_ent *h = heap_for((const uint8_t *)va, size, &loc) ? loc.h : NULL;
    if (h) {
        *base = loc.va_base;
        res = h->implicit;
        /* A chunk heap serves many VA runs: map this one (each lookup only
         * comes here when no range covers va yet). */
        if (res && h->chunk) {
            add_range_kind(loc.run_va, loc.run_len,
                           ID3D12Resource_GetGPUVirtualAddress(res) + (loc.run_va - loc.va_base), res, 1, RK_IMPLICIT, 1);
            uint64_t n = loc.run_va + loc.run_len - va;
            verify_alias(res, va - loc.va_base, (const uint8_t *)(uintptr_t)va, n, "chunk VA lookup");
        }
    }
    if (h && !res) {
        D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = h->size, .Height = 1,
                                 .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                 .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 .Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        HRESULT hr = ID3D12Device_CreatePlacedResource(real, h->heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, NULL,
                                                       &IID_ID3D12Resource, (void **)&res);
        if (SUCCEEDED(hr)) {
            h->implicit = res;
            add_range_kind(loc.run_va, loc.run_len,
                           ID3D12Resource_GetGPUVirtualAddress(res) + (loc.run_va - loc.va_base), res, 1, RK_IMPLICIT, 1);
            if (h->chunk)
                verify_alias(res, va - loc.va_base, (const uint8_t *)(uintptr_t)va, loc.run_va + loc.run_len - va,
                             "chunk VA lookup");
            VS_INFO("d3d12_xs: implicit buffer over title memory %p+%#llx for va %#llx", (void *)h->base,
                    (unsigned long long)h->size, (unsigned long long)va);
        } else {
            vs_log("d3d12_xs: implicit buffer %p+%#llx failed %#lx", (void *)h->base, (unsigned long long)h->size,
                   (unsigned long)hr);
            res = NULL;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return res;
}

uint64_t mem_translate_vertex_va(uint64_t va, UINT size) {
    if (!va || !size || va > UINT64_MAX - size) return va;
    uint64_t gpu = translate_buffer_range(va, size);
    if (gpu != va || !mem_device) return gpu;

    /* Xbox allows IA views directly over committed CPU memory. Real backend
     * GPU VAs that have no CPU mapping pass through to the backend. */
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return va;
    uint64_t base;
    ID3D12Resource *res = implicit_buffer(mem_device, va, size, &base);
    if (!res) note_untranslated(va, "vertex/index");
    return res ? ID3D12Resource_GetGPUVirtualAddress(res) + (va - base) : gpu;
}


/* ---- Xbox -> desktop resource descriptions -----------------------------
 * Xbox descs carry XG swizzle modes in Layout (e.g. 0x116) and Xbox-only flag
 * bits (e.g. 0x100000/0x200000). The backend rejects both, and the title sizes
 * its texture allocations from GetResourceAllocationInfo, so every desc that
 * reaches the backend is converted here. Texture placement in title memory is
 * VIspot's business (xg_xs computes the Xbox layout), so tiled layouts become
 * UNKNOWN (driver-optimal). */
/* Xbox-only DXGI formats -> closest desktop equivalents (backend only; title-side
 * layouts come from xg_xs). 118 D16_UNORM_S8_UINT, 119 R16_UNORM_X8_TYPELESS and
 * 120 X16_TYPELESS_G8_UINT have no desktop 16-bit depth+stencil format: use D24S8. */
DXGI_FORMAT mem_format_to_desktop(DXGI_FORMAT f) {
    switch ((unsigned)f) {
    case 118: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case 119: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 120: return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    default: return f;
    }
}

void mem_desc_to_desktop(D3D12_RESOURCE_DESC *d) {
    if ((unsigned)d->Format >= 118 && (unsigned)d->Format <= 120) /* typeless resource so 119/120 views stay valid */
        d->Format = DXGI_FORMAT_R24G8_TYPELESS;
    if ((unsigned)d->Layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        d->Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d->Alignment = 0;
    }
    d->Flags &= 0x1ff;
    /* Xbox allows UAV access on depth targets; desktop D3D12 rejects the combination. */
    if (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) d->Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) d->Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
}

/* Xbox texture size/alignment from xg_xs (Mesa AddrLib Gfx10 layouts): the
 * title places textures in its own pools sized for Xbox layouts, which are far
 * smaller than desktop requirements (e.g. 4 MiB MSAA alignment). */
static int xg_texture_info(const D3D12_RESOURCE_DESC *d, D3D12_RESOURCE_ALLOCATION_INFO *out) {
    VispotXGComputer *c = NULL;
    if (d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || FAILED(xg_texture_computer(d, &c))) return 0;
    void **vt = *(void ***)c;
    out->SizeInBytes = ((uint64_t(WINAPI *)(void *))vt[3])(c);
    out->Alignment = ((uint64_t(WINAPI *)(void *))vt[4])(c);
    ((ULONG(WINAPI *)(void *))vt[1])(c);
    if (out->Alignment < 0x100) out->Alignment = 0x100;
    return out->SizeInBytes != 0;
}

/* Device slot 25. Title ABI: ret = f(ret*, this, mask, n, descs). */
D3D12_RESOURCE_ALLOCATION_INFO *WINAPI dev_get_alloc_info(D3D12_RESOURCE_ALLOCATION_INFO *ret, void *obj, UINT mask,
                                                         UINT n, const D3D12_RESOURCE_DESC *descs) {
    typedef D3D12_RESOURCE_ALLOCATION_INFO *(STDMETHODCALLTYPE *fn_t)(void *, D3D12_RESOURCE_ALLOCATION_INFO *, UINT,
                                                                       UINT, const D3D12_RESOURCE_DESC *);
    void *real = xobj_real(obj);
    D3D12_RESOURCE_DESC stack[16], *d = n <= 16 ? stack : HeapAlloc(GetProcessHeap(), 0, sizeof(*d) * n);
    if (!d) { ret->SizeInBytes = UINT64_MAX; ret->Alignment = 0; return ret; }
    for (UINT i = 0; i < n; i++) { d[i] = descs[i]; mem_desc_to_desktop(&d[i]); }
    if (!(n == 1 && xg_texture_info(&descs[0], ret)))
        ((fn_t)(*(void ***)real)[25])(real, ret, 0, n, d);
    /* Xbox placement alignment is at most 64 KiB (desktop MSAA asks 4 MiB, which
     * the title's allocator rejects). Textures are backed by committed backend
     * resources, so the title's placement only reserves address space. */
    if (ret->SizeInBytes != UINT64_MAX && ret->Alignment > 0x10000) {
        ret->Alignment = 0x10000;
        ret->SizeInBytes = (ret->SizeInBytes + 0xffff) & ~(UINT64)0xffff;
    }
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 64 || ret->SizeInBytes == UINT64_MAX)
        vs_log("d3d12_xs: GetResourceAllocationInfo(n=%u dim=%d %llux%ux%u mips=%u fmt=%d samples=%u/%u align=%#llx "
               "layout=%#x flags=%#x) -> size %#llx align %#llx caller=%p",
               n, n ? (int)descs[0].Dimension : -1, n ? (unsigned long long)descs[0].Width : 0ull, n ? descs[0].Height : 0,
               n ? descs[0].DepthOrArraySize : 0, n ? descs[0].MipLevels : 0, n ? (int)descs[0].Format : 0,
               n ? descs[0].SampleDesc.Count : 0, n ? descs[0].SampleDesc.Quality : 0,
               n ? (unsigned long long)descs[0].Alignment : 0ull, n ? (unsigned)descs[0].Layout : 0u,
               n ? (unsigned)descs[0].Flags : 0u, (unsigned long long)ret->SizeInBytes,
               (unsigned long long)ret->Alignment, __builtin_return_address(0));
    if (d != stack) HeapFree(GetProcessHeap(), 0, d);
    return ret;
}

/* Device slot 27: CreateCommittedResource. */
HRESULT WINAPI dev_create_committed_resource(void *obj, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS flags,
                                             const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
                                             const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out) {
    ID3D12Device *real = xobj_real(obj);
    if (!hp || !desc) return E_INVALIDARG;
    D3D12_HEAP_PROPERTIES h = *hp;
    h.CreationNodeMask = h.VisibleNodeMask = 0;
    D3D12_RESOURCE_DESC d = *desc;
    mem_desc_to_desktop(&d);
    title_hold_begin();
    HRESULT hr = ID3D12Device_CreateCommittedResource(real, &h, flags & 0xffff, &d, state, clear, iid, out);
    title_hold_end();
    if (SUCCEEDED(hr) && out) mem_ledger_committed(obj, &h, *out);
    if (FAILED(hr))
        vs_log("d3d12_xs: CreateCommittedResource(dim=%d %llux%u fmt=%d layout=%#x flags=%#x) -> %#lx", desc->Dimension,
               (unsigned long long)desc->Width, desc->Height, desc->Format, (unsigned)desc->Layout,
               (unsigned)desc->Flags, (unsigned long)hr);
    return hr;
}

/* Device slot 38: GetCopyableFootprints. */
void WINAPI dev_get_copyable_footprints(void *obj, const D3D12_RESOURCE_DESC *desc, UINT first, UINT num, UINT64 base,
                                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows, UINT64 *row_sizes,
                                        UINT64 *total) {
    ID3D12Device *real = xobj_real(obj);
    D3D12_RESOURCE_DESC d = *desc;
    mem_desc_to_desktop(&d);
    ID3D12Device_GetCopyableFootprints(real, &d, first, num, base, layouts, rows, row_sizes, total);
}

/* Device +0x360 (slot 108): GetResourceAllocationInfo1. Title ABI:
 * ret = f(ret*, this, mask, n, descs, infos1). The title sizes every pooled
 * texture with it (and retries with Alignment 0x1000 for small textures). */
D3D12_RESOURCE_ALLOCATION_INFO *WINAPI dev_get_alloc_info1(D3D12_RESOURCE_ALLOCATION_INFO *ret, void *obj, UINT mask,
                                                          UINT n, const D3D12_RESOURCE_DESC *descs,
                                                          D3D12_RESOURCE_ALLOCATION_INFO1 *infos) {
    uint64_t offset = 0, align = 0;
    for (UINT i = 0; i < n; i++) {
        D3D12_RESOURCE_ALLOCATION_INFO one;
        dev_get_alloc_info(&one, obj, mask, 1, &descs[i]);
        if (one.SizeInBytes == UINT64_MAX) { ret->SizeInBytes = UINT64_MAX; ret->Alignment = 0; return ret; }
        offset = (offset + one.Alignment - 1) & ~(one.Alignment - 1);
        if (infos) { infos[i].Offset = offset; infos[i].Alignment = one.Alignment; infos[i].SizeInBytes = one.SizeInBytes; }
        offset += one.SizeInBytes;
        if (one.Alignment > align) align = one.Alignment;
    }
    ret->SizeInBytes = offset;
    ret->Alignment = align;
    return ret;
}


/* ---- Device-memory ledger ------------------------------------------------
 * Live backend allocations by kind, for the periodic stats. Each resource or
 * heap carries a token (SetPrivateDataInterface) that vkd3d-proton releases
 * when the object is destroyed, so the counts are exact without release hooks.
 * Bytes are GetResourceAllocationInfo sizes (64 KiB-aligned for textures; this
 * overstates small committed images that vkd3d-proton suballocates). */
static const GUID ledger_id = {0x6b1f3d2a, 0x77c4, 0x4e0b, {0x9a, 0x51, 0x2d, 0x8e, 0x13, 0x6c, 0x40, 0xf7}};
static volatile LONG64 ledger_bytes[MEM_KINDS], ledger_count[MEM_KINDS];
static const char *const ledger_name[MEM_KINDS] = {
    "RT", "DS", "UAV", "CPU tex", "reserved tex", "title committed", "title upload/readback", "tile pools",
    "staging", "shim internal"};
typedef struct { IUnknownVtbl *vt; LONG refs; int kind; uint64_t bytes; uint64_t gpu_lo, gpu_hi; } ledger_token;
static HRESULT WINAPI lt_qi(IUnknown *u, REFIID iid, void **out) {
    if (IsEqualGUID(iid, &IID_IUnknown)) { *out = u; u->lpVtbl->AddRef(u); return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI lt_addref(IUnknown *u) { return InterlockedIncrement(&((ledger_token *)u)->refs); }
static ULONG WINAPI lt_release(IUnknown *u) {
    ledger_token *t = (ledger_token *)u;
    LONG r = InterlockedDecrement(&t->refs);
    if (!r) {
        if (t->gpu_hi > t->gpu_lo) cbuf_remove(t->gpu_lo, t->gpu_hi);
        InterlockedAdd64(&ledger_bytes[t->kind], -(LONG64)t->bytes);
        InterlockedDecrement64(&ledger_count[t->kind]);
        HeapFree(GetProcessHeap(), 0, t);
    }
    return r;
}
static IUnknownVtbl lt_vtbl = {lt_qi, lt_addref, lt_release};
static void mem_ledger_add_range(void *object, int kind, uint64_t bytes, uint64_t gpu_lo, uint64_t gpu_hi) {
    if (!object || kind < 0 || kind >= MEM_KINDS) return;
    ledger_token *t = HeapAlloc(GetProcessHeap(), 0, sizeof *t);
    if (!t) return;
    *t = (ledger_token){&lt_vtbl, 1, kind, bytes, gpu_lo, gpu_hi};
    if (gpu_hi > gpu_lo) cbuf_add(gpu_lo, gpu_hi);
    InterlockedAdd64(&ledger_bytes[kind], (LONG64)bytes);
    InterlockedIncrement64(&ledger_count[kind]);
    /* ID3D12Object::SetPrivateDataInterface is slot 6 on resources and heaps. */
    ((ID3D12Object *)object)->lpVtbl->SetPrivateDataInterface((ID3D12Object *)object, &ledger_id,
                                                              (const IUnknown *)t);
    lt_release((IUnknown *)t); /* the object holds it now (or it is uncounted again) */
}
void mem_ledger_add(void *object, int kind, uint64_t bytes) { mem_ledger_add_range(object, kind, bytes, 0, 0); }
uint64_t mem_resource_bytes(ID3D12Device *dev, ID3D12Resource *res) {
    D3D12_RESOURCE_DESC d;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    res->lpVtbl->GetDesc(res, &d);
    dev->lpVtbl->GetResourceAllocationInfo(dev, &info, 0, 1, &d);
    return info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes;
}
int mem_texture_kind(const D3D12_RESOURCE_DESC *d) {
    if (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) return MEM_DS;
    if (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) return MEM_RT;
    if (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) return MEM_UAV;
    return MEM_CPU_TEX;
}
/* Committed resource the title created (slots 27/127, CreateCommittedResourceX). */
void mem_ledger_committed(void *obj_or_null, const D3D12_HEAP_PROPERTIES *hp, void *out) {
    if (!out || !mem_device) return;
    ID3D12Resource *res = NULL;
    if (FAILED(IUnknown_QueryInterface((IUnknown *)out, &IID_ID3D12Resource, (void **)&res))) return;
    (void)obj_or_null;
    int kind = hp && (hp->Type == D3D12_HEAP_TYPE_UPLOAD || hp->Type == D3D12_HEAP_TYPE_READBACK ||
                      hp->Type == D3D12_HEAP_TYPE_CUSTOM) ? MEM_TITLE_HOST : MEM_TITLE_COMMITTED;
    uint64_t gpu_lo = 0, gpu_hi = 0;
    D3D12_RESOURCE_DESC d;
    res->lpVtbl->GetDesc(res, &d);
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && d.Width) {
        gpu_lo = ID3D12Resource_GetGPUVirtualAddress(res);
        if (gpu_lo && gpu_lo + d.Width > gpu_lo) gpu_hi = gpu_lo + d.Width;
    }
    mem_ledger_add_range(res, kind, mem_resource_bytes(mem_device, res), gpu_lo, gpu_hi);
    hook_resource_vtbl(res); /* its GetGPUVirtualAddress is a title-space VA */
    ID3D12Resource_Release(res);
}
/* Device-local demand: VRAM in use plus device allocations the driver placed
 * in system memory (system use minus host imports and host-visible heaps).
 * Returns 0 if the budget is unavailable. */
static IDXGIAdapter3 *budget_adapter(void);
int mem_device_demand(uint64_t *demand, uint64_t *budget) {
    IDXGIAdapter3 *adapter = budget_adapter();
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {0}, nonlocal = {0};
    if (!adapter || FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
        FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal)) ||
        !local.Budget)
        return 0;
    /* Callers can hold upload_lock, which ranks below the memory lock. */
    uint64_t pinned = (uint64_t)InterlockedCompareExchange64(&imported_bytes, 0, 0);
    uint64_t host = (uint64_t)ledger_bytes[MEM_TITLE_HOST] + (uint64_t)ledger_bytes[MEM_STAGING];
    uint64_t spill = nonlocal.CurrentUsage > pinned + host ? nonlocal.CurrentUsage - pinned - host : 0;
    *demand = local.CurrentUsage + spill;
    *budget = local.Budget;
    return 1;
}
static void log_ledger(uint64_t vram, uint64_t sys, uint64_t imports) {
    char line[1024];
    int at = 0;
    uint64_t device = 0, host = 0;
    for (int k = 0; k < MEM_KINDS; k++) {
        LONG64 b = ledger_bytes[k], c = ledger_count[k];
        if (k == MEM_TITLE_HOST || k == MEM_STAGING) host += b;
        else device += b;
        if (at < (int)sizeof line - 64)
            at += snprintf(line + at, sizeof line - at, "%s%s %lld = %.0f", k ? ", " : "", ledger_name[k],
                           (long long)c, b / 1048576.0);
    }
    /* "system" counts host imports and host-visible heaps; the rest of it is
     * device-local demand the driver placed in system memory. */
    double spill = ((double)sys - (double)imports - (double)host) / 1048576.0;
    vs_log("d3d12_xs: device memory by kind (MiB): %s; device-local known %.0f, VRAM+spill %.0f, spill ~%.0f, "
           "unattributed ~%.0f", line, device / 1048576.0, (vram + (spill > 0 ? spill * 1048576.0 : 0)) / 1048576.0,
           spill, (vram + (spill > 0 ? spill * 1048576.0 : 0) - (double)device) / 1048576.0);
}

/* Video/system memory use against the driver budget (DXVK dxgi reports
 * VK_EXT_memory_budget), plus pinned host imports, for the periodic stats. */
static IDXGIAdapter3 *budget_adapter(void) {
    static IDXGIAdapter3 *adapter;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending = FALSE;
    if (!InitOnceBeginInitialize(&once, 0, &pending, NULL) || !pending) return adapter;
    {
        HMODULE dxgi = LoadLibraryA("dxgi.dll");
        HRESULT(WINAPI *create)(REFIID, void **) =
            dxgi ? (void *)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
        IDXGIFactory4 *f = NULL;
        if (create && SUCCEEDED(create(&IID_IDXGIFactory4, (void **)&f)) && mem_device) {
            LUID luid;
            mem_device->lpVtbl->GetAdapterLuid(mem_device, &luid);
            IDXGIFactory4_EnumAdapterByLuid(f, luid, &IID_IDXGIAdapter3, (void **)&adapter);
            IDXGIFactory4_Release(f);
        }
    }
    InitOnceComplete(&once, 0, NULL);
    return adapter;
}
/* Local (VRAM) usage and budget; 0 if unavailable. */
int mem_vram(uint64_t *usage, uint64_t *budget) {
    IDXGIAdapter3 *adapter = budget_adapter();
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {0};
    if (!adapter || FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
        return 0;
    *usage = local.CurrentUsage;
    *budget = local.Budget;
    return 1;
}

void mem_log_budget(void) {
    IDXGIAdapter3 *adapter = budget_adapter();
    AcquireSRWLockShared(&lock);
    uint64_t pinned = (uint64_t)InterlockedCompareExchange64(&imported_bytes, 0, 0);
    unsigned n = nheaps;
    ReleaseSRWLockShared(&lock);
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {0}, nonlocal = {0};
    if (adapter) {
        IDXGIAdapter3_QueryVideoMemoryInfo(adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        IDXGIAdapter3_QueryVideoMemoryInfo(adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal);
    }
    static uint64_t peak_local, peak_nonlocal;
    if (local.CurrentUsage > peak_local) peak_local = local.CurrentUsage;
    if (nonlocal.CurrentUsage > peak_nonlocal) peak_nonlocal = nonlocal.CurrentUsage;
    vs_log("d3d12_xs: memory: VRAM %.0f/%.0f MiB (peak %.0f), system %.0f/%.0f MiB (peak %.0f), host imports %u = %.0f MiB",
           local.CurrentUsage / 1048576.0, local.Budget / 1048576.0, peak_local / 1048576.0,
           nonlocal.CurrentUsage / 1048576.0, nonlocal.Budget / 1048576.0, peak_nonlocal / 1048576.0, n,
           pinned / 1048576.0);
    if (xmem_stats) {
        uint64_t used = 0, total = 0, pending = 0;
        xmem_stats(&used, &total, &pending);
        vs_log("d3d12_xs: xmem physical: %.0f/%.0f MiB used (%llu/%llu pages, %llu deferred frees)",
               used / 16.0, total / 16.0, (unsigned long long)used, (unsigned long long)total,
               (unsigned long long)pending);
    }
    uint64_t resident;
    if (xmem_resident_bytes && xmem_resident_bytes(&resident))
        vs_log("d3d12_xs: xmem backing resident: %.1f MiB", resident / 1048576.0);
    if (GetEnvironmentVariableA("VISPOT_SMAPS_OWNERS", NULL, 0)) {
        HMODULE ux = GetModuleHandleA("vispot_unix.dll");
        BOOL (WINAPI *heap_stats)(vispot_unix_heap_stats *) =
            ux ? (void *)GetProcAddress(ux, "VispotUnixHeapStats") : NULL;
        vispot_unix_heap_stats heap;
        if (heap_stats && heap_stats(&heap))
            vs_log("d3d12_xs: native malloc (MiB): arena used %.1f, arena free %.1f, direct mmap %.1f, top free %.1f",
                   heap.arena_used / 1048576.0, heap.arena_free / 1048576.0,
                   heap.direct_mappings / 1048576.0, heap.top_free / 1048576.0);
    }
    log_ledger(local.CurrentUsage, nonlocal.CurrentUsage, pinned);
    vkx_log_compute_pipelines();
}


/* Diagnostics/tests: the backend device address of a buffer (what the title's
 * GetGPUVirtualAddress returned before title-space VAs). */
__declspec(dllexport) uint64_t WINAPI VispotD3D12DeviceAddress(void *res) {
    LONG i = res ? texture_hook_index(res) : -1;
    return i >= 0 ? texture_hooks[i].gpu_va(res) : res ? ID3D12Resource_GetGPUVirtualAddress((ID3D12Resource *)res) : 0;
}

/* Diagnostics/tests: the address the GPU gets for title VA `va` right now
 * (as for a root argument). */
__declspec(dllexport) uint64_t WINAPI VispotD3D12TranslateVA(uint64_t va) { return mem_translate_va(va); }

/* Test shutdown after the caller drains its queues and releases its objects.
 * Release the host imports while Wine and the Vulkan device are still live. */
__declspec(dllexport) BOOL WINAPI VispotD3D12ReleaseTestImports(void) {
    AcquireSRWLockExclusive(&lock);
    BOOL idle = nranges == 0 && plive == 0;
    for (unsigned i = 0; idle && i < nheaps; ++i)
        idle = heaps[i].implicit == NULL;
    if (idle) {
        for (unsigned i = 0; i < nheaps; ++i) {
            ID3D12Heap_Release(heaps[i].heap);
            if (heaps[i].pfns) HeapFree(GetProcessHeap(), 0, heaps[i].pfns);
        }
        if (heaps) HeapFree(GetProcessHeap(), 0, heaps);
        heaps = NULL;
        nheaps = 0;
        heap_capacity = 0;
        InterlockedExchange64(&imported_bytes, 0);
    }
    ReleaseSRWLockExclusive(&lock);
    return idle;
}
