/* xmem.dll shim (MIT OR Apache-2.0), clean-room.
 *
 * Phase 0: general allocations are backed by VirtualAlloc (64 KiB granular,
 * page aligned, zeroed) for large blocks and an aligned CRT heap for small
 * ones. Every distinct attribute value is logged once so the real
 * XALLOC_ATTRIBUTES encoding can be confirmed empirically from the title.
 * Physical-page APIs are traced stubs until the boot trace shows their use.
 */
#include "vispot_shim.h"
#include <ctype.h>
#include <malloc.h>
#include <tlhelp32.h>
#include <psapi.h>
#include "physmem.h"

#define MEM_PHYSICAL_ 0x00400000u

#define SMALL_LIMIT (64u * 1024u)
#define SMALL_ALIGN 256u /* conservative over-alignment until encoding is confirmed */

/* Small blocks carry a header so XMemFree can tell heap from VirtualAlloc. */
#define TAG_HEAP 0x50414548u /* 'HEAP' */

typedef struct {
    uint32_t tag;
    uint32_t pad;
    uint64_t size;
} small_hdr;

static SRWLOCK attr_lock = SRWLOCK_INIT;
static uint64_t seen_attrs[64];
static unsigned seen_count;

static void note_attrs(const char *fn, uint64_t size, uint64_t attrs) {
    AcquireSRWLockExclusive(&attr_lock);
    int found = 0;
    for (unsigned i = 0; i < seen_count; i++)
        if (seen_attrs[i] == attrs) { found = 1; break; }
    if (!found && seen_count < 64) seen_attrs[seen_count++] = attrs;
    ReleaseSRWLockExclusive(&attr_lock);
    if (!found) VS_INFO("xmem: %s new attrs=%#llx (size=%llu)", fn,
                        (unsigned long long)attrs, (unsigned long long)size);
}

static void *xmem_alloc(uint64_t size, uint64_t attrs, const char *fn) {
    note_attrs(fn, size, attrs);
    if (size == 0) size = 1;
    if (size >= SMALL_LIMIT) {
        void *p = VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) vs_log("xmem: %s VirtualAlloc(%llu) failed err=%lu", fn,
                       (unsigned long long)size, GetLastError());
        return p;
    }
    uint8_t *raw = _aligned_malloc((size_t)size + SMALL_ALIGN, SMALL_ALIGN);
    if (!raw) return NULL;
    small_hdr *h = (small_hdr *)(raw + SMALL_ALIGN - sizeof(small_hdr));
    h->tag = TAG_HEAP;
    h->size = size;
    memset(raw + SMALL_ALIGN, 0, (size_t)size);
    return raw + SMALL_ALIGN;
}

static void xmem_free(void *p) {
    if (!p) return;
    /* VirtualAlloc blocks are 64 KiB aligned; heap blocks never are at +SMALL_ALIGN. */
    if (((uintptr_t)p & 0xffff) == 0) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(p, &mbi, sizeof mbi) && mbi.AllocationBase == p) {
            VirtualFree(p, 0, MEM_RELEASE);
            return;
        }
    }
    small_hdr *h = (small_hdr *)((uint8_t *)p - sizeof(small_hdr));
    if (h->tag != TAG_HEAP) {
        vs_log("xmem: XMemFree(%p) of unknown block ignored", p);
        return;
    }
    h->tag = 0;
    _aligned_free((uint8_t *)p - SMALL_ALIGN);
}

/* GDK allocation hooks: the title exe exports `__XMemAllocationHooks__`, a
 * table whose first two entries replace XMemAlloc/XMemFree for every caller
 * (system components included). The title's hook dispatches on the allocator
 * id in attrs bits 16..23 (D3D = 128) to per-thread handlers, e.g. to place
 * descriptor heaps at title-chosen addresses, and falls back to
 * XMemAllocDefault/XMemFreeDefault. */
typedef void *(WINAPI *xmem_alloc_fn)(uint64_t, uint64_t);
typedef void(WINAPI *xmem_free_fn)(void *, uint64_t);
static struct { xmem_alloc_fn alloc; xmem_free_fn free; } *hooks;
static INIT_ONCE hooks_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK resolve_hooks(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    char v[4];
    if (GetEnvironmentVariableA("VISPOT_XMEM_HOOKS", v, sizeof v) == 1 && v[0] == '0') return TRUE;
    hooks = (void *)GetProcAddress(GetModuleHandleW(NULL), "__XMemAllocationHooks__");
    if (hooks) vs_log("xmem: title allocation hooks %p (alloc %p, free %p)", (void *)hooks,
                      (void *)(uintptr_t)hooks->alloc, (void *)(uintptr_t)hooks->free);
    return TRUE;
}

__declspec(dllexport) void *XMemAlloc(uint64_t size, uint64_t attrs) {
    InitOnceExecuteOnce(&hooks_once, resolve_hooks, NULL, NULL);
    if (hooks && hooks->alloc) return hooks->alloc(size, attrs);
    return xmem_alloc(size, attrs, "XMemAlloc");
}
__declspec(dllexport) void XMemFree(void *p, uint64_t attrs) {
    InitOnceExecuteOnce(&hooks_once, resolve_hooks, NULL, NULL);
    if (hooks && hooks->free) { hooks->free(p, attrs); return; }
    xmem_free(p);
}
__declspec(dllexport) void *XMemAllocDefault(uint64_t size, uint64_t attrs) {
    return xmem_alloc(size, attrs, "XMemAllocDefault");
}
__declspec(dllexport) void XMemFreeDefault(void *p, uint64_t attrs) { (void)attrs; xmem_free(p); }

/* Xbox protection values can combine several base bits (e.g. 0x21) and add
 * title/GPU-only high bits. Win32 needs exactly one base constant: keep the
 * most permissive base bit plus the guard/nocache/writecombine modifiers. */
static uint32_t sanitize_protect(uint32_t protect) {
    uint32_t base = protect & 0xffu, mods = protect & 0x700u;
    if (!base) return PAGE_READWRITE;
    uint32_t top = 1u << (31 - __builtin_clz(base));
    return top | (top == PAGE_NOACCESS ? 0 : mods);
}

/* Observed ABI (call sites in the title): (addr, size, allocType, attributes,
 * protect) where protect carries PAGE_GRAPHICS_* bits above 0x7ff, e.g.
 * 0x22004 = PAGE_READWRITE | GRAPHICS_READWRITE(0x2000) | GRAPHICS_COHERENT(0x20000). */
static void watch_alloc(void *p);

/* Memory class of every XMemVirtualAlloc range (protection incl.
 * PAGE_GRAPHICS_* bits, attributes), for d3d12_xs's import policy: GPU
 * imports only of graphics memory (analysis/production-optimization.md).
 * Newest record wins for reused addresses. */
#define MAX_CLASSES 8192
static struct { uintptr_t base, end; uint32_t prot; uint64_t attrs; } classes[MAX_CLASSES];
static LONG nclasses;
static SRWLOCK class_lock = SRWLOCK_INIT;
static void record_class(void *p, uint64_t size, uint32_t prot, uint64_t attrs) {
    if (!p || !size) return;
    AcquireSRWLockExclusive(&class_lock);
    if (nclasses < MAX_CLASSES) {
        classes[nclasses] = (typeof(classes[0])){(uintptr_t)p, (uintptr_t)p + (uintptr_t)size, prot, attrs};
        nclasses++;
    }
    ReleaseSRWLockExclusive(&class_lock);
}

/* VIspot-internal export for d3d12_xs: protection and attributes of the
 * XMemVirtualAlloc range holding va (FALSE when va is not in one). */
__declspec(dllexport) BOOL VispotXMemClassOf(const void *va, uint32_t *prot, uint64_t *attrs) {
    BOOL found = FALSE;
    AcquireSRWLockShared(&class_lock);
    for (LONG i = nclasses - 1; i >= 0; i--)
        if ((uintptr_t)va >= classes[i].base && (uintptr_t)va < classes[i].end) {
            if (prot) *prot = classes[i].prot;
            if (attrs) *attrs = classes[i].attrs;
            found = TRUE;
            break;
        }
    ReleaseSRWLockShared(&class_lock);
    return found;
}

__declspec(dllexport) void *XMemVirtualAlloc(void *addr, uint64_t size, uint32_t type,
                                             uint64_t attrs, uint32_t protect) {
    static volatile LONG calls;
    /* MEM_PHYSICAL (0x400000) / MEM_LARGE_PAGES / Xbox-only bits: plain reservation
     * for now; physical pages are mapped into it by XMemMapPhysicalPages. */
    /* MEM_PHYSICAL ranges and explicit placeholder reservations (the title then
     * splits them itself and maps physical pages in) both become placeholders. */
    if (type & (MEM_PHYSICAL_ | MEM_RESERVE_PLACEHOLDER)) {
        void *p = phys_reserve(addr, size);
        /* MEM_PHYSICAL | MEM_COMMIT: the title writes immediately, so back the
         * whole range with freshly allocated (zeroed) pages. */
        if (p && (type & MEM_COMMIT)) {
            uint64_t n = (size + 0xffff) >> 16, got = n;
            uint64_t *pfns = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(n * sizeof(uint64_t)));
            if (!pfns || !phys_alloc_pages(&got, pfns) || !phys_map(p, n, pfns)) {
                vs_log("xmem: committing MEM_PHYSICAL range %p (%llu pages) failed", p,
                       (unsigned long long)n);
                p = NULL;
            }
            if (pfns) HeapFree(GetProcessHeap(), 0, pfns);
        }
        VS_INFO("xmem: XMemVirtualAlloc(%p, %#llx, type=%#x, attrs=%#llx, prot=%#x) -> %p "
                "(placeholder)", addr, (unsigned long long)size, type,
                (unsigned long long)attrs, protect, p);
        watch_alloc(p);
        record_class(p, size, protect, attrs);
        return p;
    }
    uint32_t t = type & (MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN);
    if (!(t & (MEM_COMMIT | MEM_RESERVE))) t |= MEM_RESERVE;
    uint32_t pr = (t & MEM_COMMIT) ? sanitize_protect(protect) : PAGE_NOACCESS;
    /* Watch ordinary graphics allocations for CPU writes to placed textures.
     * File-backed physical-page views do not support MEM_WRITE_WATCH. */
    uint32_t watch = (t & MEM_RESERVE) && (protect & 0x7800u) ? MEM_WRITE_WATCH : 0;
    void *p = VirtualAlloc(addr, (SIZE_T)size, t | watch, pr);
    if (!p && watch) p = VirtualAlloc(addr, (SIZE_T)size, t, pr);
    (void)calls; VS_INFO("xmem: XMemVirtualAlloc(%p, %#llx, type=%#x, attrs=%#llx, prot=%#x) -> %p (err=%lu)",
                         addr, (unsigned long long)size, type, (unsigned long long)attrs, protect, p, p ? 0ul : GetLastError());
    watch_alloc(p);
    record_class(p, size, protect, attrs);
    return p;
}

__declspec(dllexport) SIZE_T XMemVirtualQuery(const void *addr, MEMORY_BASIC_INFORMATION *mbi,
                                              SIZE_T len) {
    return VirtualQuery(addr, mbi, len);
}

/* Physical pages (64 KiB). Observed call (title @0x145eb2780):
 *   XMemAllocatePhysicalPages(0x280, &pageCount, pageArray) == TRUE and
 *   pageCount unchanged -> success. Shape mirrors Win32 AWE
 *   AllocateUserPhysicalPages(handle, PULONG_PTR count, PULONG_PTR array) with
 *   an attributes value in place of the process handle. Free/Map/MapScatter
 *   mirror FreeUserPhysicalPages / MapUserPhysicalPages(Scatter); their first
 *   calls are logged with arguments until confirmed at their call sites. */
#define LOG_FIRST(name, ...) do { static volatile LONG n_; \
    if (InterlockedIncrement(&n_) <= 4) vs_log("xmem: " name __VA_ARGS__); } while (0)

/* Xbox page numbers are 4 KiB frame numbers: a 64 KiB page is the frame of
 * its first 4 KiB, a multiple of 16. The title depends on it. The scatter mapper
 * at 0x140f2c470 keeps 21-bit indices (number >> 4) and passes index << 4 back.
 * Consecutive integers would fold 16 distinct pages into one and alias them.
 * physmem keeps 64 KiB page indices internally, so only the exports convert. */
#define FRAMES_PER_PAGE_SHIFT 4

/* Converts title frame numbers to internal page indices (NULL stays NULL). */
static uint64_t *to_pages(const uint64_t *frames, uint64_t count, uint64_t *local, size_t nlocal) {
    if (!frames) return NULL;
    uint64_t *pages = count <= nlocal ? local : HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(count * sizeof *pages));
    if (!pages) return NULL;
    static volatile LONG unaligned;
    for (uint64_t k = 0; k < count; k++) {
        if ((frames[k] & ((1u << FRAMES_PER_PAGE_SHIFT) - 1)) && InterlockedIncrement(&unaligned) <= 4)
            vs_log("xmem: frame %#llx is not 64 KiB aligned (using its page)", (unsigned long long)frames[k]);
        pages[k] = frames[k] >> FRAMES_PER_PAGE_SHIFT;
    }
    return pages;
}

static void free_pages_copy(uint64_t *pages, const uint64_t *local) {
    if (pages && pages != local) HeapFree(GetProcessHeap(), 0, pages);
}

__declspec(dllexport) BOOL XMemAllocatePhysicalPages(uint64_t attrs, uint64_t *count, uint64_t *pfns) {
    uint64_t want = count ? *count : 0;
    BOOL ok = phys_alloc_pages(count, pfns);
    if (count && pfns)
        for (uint64_t k = 0; k < *count; k++) pfns[k] <<= FRAMES_PER_PAGE_SHIFT;
    LOG_FIRST("XMemAllocatePhysicalPages", "(attrs=%#llx, count=%llu) -> %d (got %llu, in use %llu)",
              (unsigned long long)attrs, (unsigned long long)want, ok,
              (unsigned long long)(count ? *count : 0), (unsigned long long)phys_pages_in_use());
    return ok;
}

/* Observed (title @0x142473133): XMemFreePhysicalPages(numberOfPages, pageArray). */
__declspec(dllexport) BOOL XMemFreePhysicalPages(uint64_t count, const uint64_t *pfns) {
    uint64_t local[64], n = count;
    uint64_t *pages = to_pages(pfns, count, local, 64);
    BOOL ok = pages && phys_free_pages(&n, pages);
    free_pages_copy(pages, local);
    LOG_FIRST("XMemFreePhysicalPages", "(count=%llu, pfns=%p) -> %d (freed %llu) caller=%p",
              (unsigned long long)count, (const void *)pfns, ok, (unsigned long long)n,
              __builtin_return_address(0));
    return ok;
}

__declspec(dllexport) BOOL XMemMapPhysicalPages(void *va, uint64_t count, const uint64_t *pfns) {
    uint64_t local[64];
    uint64_t *pages = to_pages(pfns, count, local, 64);
    BOOL ok = (!pfns || pages) && phys_map(va, count, pages);
    free_pages_copy(pages, local);
    LOG_FIRST("XMemMapPhysicalPages", "(%p, %llu, %p) -> %d caller=%p", va, (unsigned long long)count,
              (const void *)pfns, ok, __builtin_return_address(0));
    return ok;
}

__declspec(dllexport) BOOL XMemMapPhysicalPagesScatter(void *const *vas, uint64_t count,
                                                       const uint64_t *pfns) {
    uint64_t local[64];
    uint64_t *pages = to_pages(pfns, count, local, 64);
    BOOL ok = (!pfns || pages) && phys_map_scatter(vas, count, pages);
    free_pages_copy(pages, local);
    LOG_FIRST("XMemMapPhysicalPagesScatter", "(%p, %llu, %p) -> %d caller=%p", (const void *)vas,
              (unsigned long long)count, (const void *)pfns, ok, __builtin_return_address(0));
    return ok;
}
VS_STUB("xmem.dll", XMemTransferMemory, VS_E_NOTIMPL)
/* XMEM_WORKING_SET_STATISTICS (GDKX xmem reference). */
typedef struct {
    SIZE_T game_limit, game_used, tools_limit, tools_used;
    UINT32 stack_used, game_physical_pages;
    SIZE_T gpu_optimal_limit, gpu_optimal_used, tools_gpu_optimal_limit, tools_gpu_optimal_used;
    UINT32 kernel_pool_used, kernel_pool_limit, direct_storage_used, frame_preserve_size;
    SIZE_T game_used_peak;
    UINT32 gpu_page_table_size, cpu_page_table_size;
    SIZE_T reserved1[2];
} xmem_working_set_statistics;
_Static_assert(sizeof(xmem_working_set_statistics) == 0x78, "XMEM_WORKING_SET_STATISTICS size");

/* Host-derived figures: the limit is the host's physical memory (no fixed
 * console constant), usage is this process's private commit plus the
 * physical pages handed out through XMemAllocatePhysicalPages. */
__declspec(dllexport) BOOL XMemGetWorkingSetStatistics(DWORD flags, xmem_working_set_statistics *stats) {
    if (!stats) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(stats, 0, sizeof *stats);
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    PROCESS_MEMORY_COUNTERS_EX pmc = {.cb = sizeof pmc};
    GlobalMemoryStatusEx(&ms);
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof pmc);
    const uint64_t pages = phys_pages_in_use();
    stats->game_limit = stats->gpu_optimal_limit = (SIZE_T)ms.ullTotalPhys;
    stats->game_used = stats->gpu_optimal_used = pmc.PrivateUsage + (SIZE_T)(pages << 16);
    stats->game_used_peak = pmc.PeakPagefileUsage + (SIZE_T)(pages << 16);
    stats->game_physical_pages = pages > UINT32_MAX ? UINT32_MAX : (UINT32)pages;
    LOG_FIRST("XMemGetWorkingSetStatistics", "(flags=%#lx) -> limit %llu MiB, used %llu MiB, %llu physical pages",
              (unsigned long)flags, (unsigned long long)(stats->game_limit >> 20),
              (unsigned long long)(stats->game_used >> 20), (unsigned long long)pages);
    return TRUE;
}
VS_STUB("xmem.dll", XMemIsToolsMemAvailable, 0)

/* VIspot-internal export for d3d12_xs: point `count` 64 KiB pages at dst at the
 * physical pages mapped at src (src NULL unmaps). */
__declspec(dllexport) BOOL VispotXMemAliasPages(void *dst, const void *src, uint64_t count) {
    return phys_alias(dst, src, count);
}

__declspec(dllexport) uint64_t WINAPI VispotXMemBackingSpan(const void *va, BOOL *mapped) {
    return mapped ? phys_backing_span(va, mapped) : 0;
}

/* VIspot-internal export for d3d12_xs: contiguous mapped physical run at va. */
__declspec(dllexport) BOOL VispotXMemMappedRun(const void *va, void **base, uint64_t *size) {
    return phys_mapped_run(va, base, size);
}

/* VIspot-internal export for d3d12_xs: backing chunk view of va and the run of
 * VA pages around it mapped to consecutive pages of that chunk. */
__declspec(dllexport) BOOL VispotXMemContigRun(const void *va, void **chunk_view, uint64_t *chunk_bytes, void **run_va,
                                               uint64_t *run_len, uint64_t *run_chunk_off) {
    return phys_contig_run(va, chunk_view, chunk_bytes, run_va, run_len, run_chunk_off);
}

__declspec(dllexport) HRESULT WINAPI VispotXMemImport(const void *base, uint64_t size,
                                                     vispot_xmem_import_callback import, void *context) {
    return phys_import(base, size, import, context);
}

/* VIspot-internal exports for d3d12_xs stale-placement tracking: a counter
 * that changes with every page-mapping change, the pages currently mapped
 * under a VA range, per-page live GPU placement counts (logged when such a
 * page is freed or handed out again) and a page's state (diagnostics). */
__declspec(dllexport) uint64_t WINAPI VispotXMemMapGeneration(void) { return phys_map_generation(); }
__declspec(dllexport) uint64_t WINAPI VispotXMemPagesOf(const void *va, uint64_t pages, uint32_t *pfns) {
    return pfns ? phys_pages_of(va, pages, pfns) : 0;
}
__declspec(dllexport) void WINAPI VispotXMemGpuRef(const uint32_t *pfns, uint64_t n, int delta) {
    if (pfns) phys_gpu_ref(pfns, n, delta);
}
__declspec(dllexport) uint32_t WINAPI VispotXMemPageState(uint64_t pfn) { return phys_page_state(pfn); }
__declspec(dllexport) void WINAPI VispotXMemStats(uint64_t *used_pages, uint64_t *total_pages,
                                                  uint64_t *pending_free_pages) {
    phys_stats(used_pages, total_pages, pending_free_pages);
}

__declspec(dllexport) BOOL WINAPI VispotXMemResidentBytes(uint64_t *bytes) {
    return bytes && phys_resident_bytes(bytes);
}

/* VIspot-internal export for d3d12_xs: every page of the range mapped, no
 * physical page twice. */
__declspec(dllexport) BOOL VispotXMemPagesUnaliased(const void *va, uint64_t size) {
    return phys_pages_unaliased(va, size);
}

/* VIspot-internal exports for d3d12_xs title-memory reclaim (physmem.c,
 * "Reclaim guards"). va/pages are 64 KiB title pages; pfns are internal page
 * indices (not title frame numbers) and only round-trip through these calls. */
__declspec(dllexport) BOOL WINAPI VispotXMemGuardAvailable(void) { return phys_guard_available(); }
__declspec(dllexport) SIZE_T WINAPI VispotXMemMapChanges(uint64_t *seq, uintptr_t *va, uint64_t *len, SIZE_T cap) {
    return phys_map_changes(seq, va, len, cap);
}
__declspec(dllexport) void WINAPI VispotXMemSetGuardHook(vispot_xmem_guard_hook hook) { phys_set_guard_hook(hook); }
__declspec(dllexport) HRESULT WINAPI VispotXMemGuard(void *va, uint64_t pages, uint32_t owner, uint64_t *pfns,
                                                    void **views) {
    return phys_guard(va, pages, owner, pfns, views);
}
__declspec(dllexport) HRESULT WINAPI VispotXMemGuardDiscard(const uint64_t *pfns, uint64_t n) {
    return phys_guard_discard(pfns, n);
}
__declspec(dllexport) uint64_t WINAPI VispotXMemDistinctPages(const void *const *vas, const uint64_t *sizes, SIZE_T n,
                                                             uint64_t *stats) {
    return phys_distinct_pages(vas, sizes, n, stats);
}
__declspec(dllexport) SIZE_T WINAPI VispotXMemGuardOwners(const void *va, uint64_t len, uint32_t *owners, SIZE_T cap) {
    return phys_guard_owners(va, len, owners, cap);
}
__declspec(dllexport) HRESULT WINAPI VispotXMemGuardRelease(const uint64_t *pfns, uint64_t n, const uint8_t *data) {
    return phys_guard_release(pfns, n, data);
}

/* VIspot-internal export for physical DirectStorage destinations. */
__declspec(dllexport) HRESULT WINAPI VispotXMemAccessPages(const uint64_t *frames, size_t count,
                                                         vispot_xmem_page_callback callback, void *context) {
    if (!frames || !count || count > SIZE_MAX / sizeof(*frames) || !callback) return E_INVALIDARG;
    for (size_t i = 0; i < count; ++i)
        if (frames[i] & ((1u << FRAMES_PER_PAGE_SHIFT) - 1)) return E_INVALIDARG;
    uint64_t local[8];
    uint64_t *pages = to_pages(frames, count, local, ARRAYSIZE(local));
    if (!pages) return E_OUTOFMEMORY;
    HRESULT hr = phys_access_pages(pages, count, callback, context);
    free_pages_copy(pages, local);
    return hr;
}

/* ---- Soft-assert handling -------------------------------------------------
 * The profile-build title raises `int3` on failed HRESULT checks and then
 * continues (int3; jmp next). Under Wine an unhandled breakpoint terminates the
 * process, so a vectored handler logs each site once and resumes after the
 * int3. Disable with VISPOT_SKIP_INT3=0. xmem.dll hosts this because it is the
 * first VIspot module the loader maps. */
static void log_backtrace(const char *tag, CONTEXT c, int depth);
static LONG CALLBACK skip_int3(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *rip = (uint8_t *)ep->ContextRecord->Rip;
    if (*rip != 0xcc) return EXCEPTION_CONTINUE_SEARCH;
    static uintptr_t seen[256];
    static volatile LONG nseen;
    int found = 0;
    LONG n = nseen;
    for (LONG i = 0; i < n && i < 256; i++) if (seen[i] == (uintptr_t)rip) { found = 1; break; }
    if (!found) {
        LONG i = InterlockedIncrement(&nseen) - 1;
        if (i < 256) seen[i] = (uintptr_t)rip;
        CONTEXT *x = ep->ContextRecord;
        vs_log("soft-assert int3 at %p skipped (rcx=%#llx rax=%#llx rdx=%#llx r8=%#llx rbx=%#llx rsi=%#llx rdi=%#llx "
               "rbp=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx)", rip, (unsigned long long)x->Rcx,
               (unsigned long long)x->Rax, (unsigned long long)x->Rdx, (unsigned long long)x->R8,
               (unsigned long long)x->Rbx, (unsigned long long)x->Rsi, (unsigned long long)x->Rdi,
               (unsigned long long)x->Rbp, (unsigned long long)x->R12, (unsigned long long)x->R13,
               (unsigned long long)x->R14, (unsigned long long)x->R15);
        log_backtrace("soft-assert", *ep->ContextRecord, 6);
    }
    ep->ContextRecord->Rip += 1;
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* ---- AMD-only instructions -----------------------------------------------------
 * The title targets Zen 2 and uses CLZERO (0F 01 FC: zero the 64-byte line at
 * [rAX]) and MONITORX/MWAITX, which Intel CPUs lack (#UD). Emulated here; hit counts are logged at
 * powers of two so hot sites can be found. Disable with VISPOT_EMULATE_AMD=0. */
/* SSE4a EXTRQ / INSERTQ (AMD only; Intel raises #UD). Register forms only, as
 * the ISA defines them:
 *   66 [REX] 0F 78 /0 ib ib  EXTRQ   xmm, len, idx
 *   66 [REX] 0F 79 /r        EXTRQ   xmm, xmm   (len = src[5:0], idx = src[13:8])
 *   F2 [REX] 0F 78 /r ib ib  INSERTQ xmm, xmm, len, idx
 *   F2 [REX] 0F 79 /r        INSERTQ xmm, xmm   (len = src[69:64], idx = src[77:72])
 * len 0 means 64. Only the low quadword of the destination is defined. */
static M128A *xmm_reg(CONTEXT *c, unsigned n) { return &c->FltSave.XmmRegisters[n & 15]; }
static uint64_t field_mask(unsigned len) { return len >= 64 ? ~0ull : ((1ull << len) - 1); }
static int emulate_sse4a(CONTEXT *c, const uint8_t *ip) {
    unsigned k = 0, rex = 0;
    uint8_t pfx = ip[k];
    if (pfx != 0x66 && pfx != 0xf2) return 0;
    k++;
    if ((ip[k] & 0xf0) == 0x40) rex = ip[k++];
    if (ip[k] != 0x0f || (ip[k + 1] != 0x78 && ip[k + 1] != 0x79)) return 0;
    int imm = ip[k + 1] == 0x78;
    uint8_t modrm = ip[k + 2];
    if ((modrm >> 6) != 3) return 0;
    unsigned reg = ((modrm >> 3) & 7) | ((rex & 4) << 1), rm = (modrm & 7) | ((rex & 1) << 3);
    unsigned len = 0, idx = 0, size = k + 3;
    if (imm) { len = ip[k + 3] & 63; idx = ip[k + 4] & 63; size += 2; }
    if (pfx == 0x66) { /* EXTRQ: operand is rm */
        if (imm && ((modrm >> 3) & 7) != 0) return 0;
        M128A *d = xmm_reg(c, imm ? rm : reg);
        if (!imm) { uint64_t src = xmm_reg(c, rm)->Low; len = src & 63; idx = (src >> 8) & 63; }
        unsigned l = len ? len : 64;
        d->Low = (idx >= 64 ? 0 : d->Low >> idx) & field_mask(l);
    } else { /* INSERTQ xmm(reg) <- xmm(rm) */
        M128A *d = xmm_reg(c, reg), *sr = xmm_reg(c, rm);
        if (!imm) { len = sr->High & 63; idx = (sr->High >> 8) & 63; }
        unsigned l = len ? len : 64;
        uint64_t m = field_mask(l);
        uint64_t field = (uint64_t)sr->Low & m;
        d->Low = (d->Low & ~(idx >= 64 ? 0 : m << idx)) | (idx >= 64 ? 0 : field << idx);
    }
    c->Rip += size;
    return 1;
}

int amd_fast_enabled(void);
int amd_fast_clzero(CONTEXT *c);
int amd_fast_monitor(CONTEXT *c, int arm);

static LONG CALLBACK emulate_amd(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = ep->ContextRecord;
    const uint8_t *ip = (const uint8_t *)c->Rip;
    if (ip[0] == 0x0f && ip[1] == 0x01 && ip[2] == 0xfc && amd_fast_enabled() && amd_fast_clzero(c)) { /* whole CLZERO loop (amd_fast.c) */
        static volatile LONG loops;
        LONG n = InterlockedIncrement(&loops);
        if ((n & (n - 1)) == 0) vs_log("xmem: CLZERO loop fast path x%ld (last at %p)", n, (const void *)ip);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ip[0] == 0x0f && ip[1] == 0x01 && ip[2] == 0xfc) { /* CLZERO */
        uint64_t *line = (uint64_t *)(uintptr_t)(c->Rax & ~(uint64_t)63);
        for (int i = 0; i < 8; i++) line[i] = 0;
        c->Rip += 3;
        static volatile LONG hits;
        LONG n = InterlockedIncrement(&hits);
        if ((n & (n - 1)) == 0) vs_log("xmem: emulated CLZERO x%ld (last at %p)", n, (const void *)ip);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ip[0] == 0x0f && ip[1] == 0x01 && (ip[2] == 0xfa || ip[2] == 0xfb)) {
        /* Fast path (amd_fast.c): MONITORX (FA) arms the line at rax and MWAITX
         * (FB) waits for it to change, bounded. Otherwise MONITORX arms nothing
         * and MWAITX yields: the title re-reads the monitored value right after. */
        if (amd_fast_enabled()) amd_fast_monitor(c, ip[2] == 0xfa);
        else {
            if (ip[2] == 0xfb) SwitchToThread();
            c->Rip += 3;
        }
        static volatile LONG mw;
        LONG n = InterlockedIncrement(&mw);
        if ((n & (n - 1)) == 0 && n >= 1024)
            vs_log("xmem: emulated MONITORX/MWAITX x%ld (last at %p) rsi=%#llx rbx=%#llx rdi=%#llx r12=%#llx r13=%#llx "
                   "r14=%#llx r15=%#llx rax=%#llx", n, (const void *)ip, (unsigned long long)c->Rsi,
                   (unsigned long long)c->Rbx, (unsigned long long)c->Rdi, (unsigned long long)c->R12,
                   (unsigned long long)c->R13, (unsigned long long)c->R14, (unsigned long long)c->R15,
                   (unsigned long long)c->Rax);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (emulate_sse4a(c, ip)) {
        static volatile LONG sa;
        LONG n = InterlockedIncrement(&sa);
        if ((n & (n - 1)) == 0) vs_log("xmem: emulated SSE4a EXTRQ/INSERTQ x%ld (last at %p)", n, (const void *)ip);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    static volatile LONG unknown;
    if (InterlockedIncrement(&unknown) <= 8)
        vs_log("xmem: illegal instruction at %p: %02x %02x %02x %02x %02x %02x", (const void *)ip, ip[0], ip[1], ip[2],
               ip[3], ip[4], ip[5]);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- Fault reporter ---------------------------------------------------------
 * First-chance logger for access violations: registers, fault address and an
 * unwound backtrace with module+offset. Logs the first VISPOT_FAULT_LOG (8)
 * faults only; never handles the exception. */
static void frame_name(DWORD64 pc, char *out, size_t n) {
    if (pc < 0x10000) {
        snprintf(out, n, pc ? "(low)" : "(null)");
        return;
    }
    HMODULE m = NULL;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)pc, &m) && m) {
        GetModuleFileNameA(m, path, sizeof path);
        const char *b = strrchr(path, '\\');
        snprintf(out, n, "%s+%#llx", b ? b + 1 : path, (unsigned long long)(pc - (DWORD64)(uintptr_t)m));
    } else {
        snprintf(out, n, "?");
    }
}

static int readable_qword(uint64_t a) {
    MEMORY_BASIC_INFORMATION mbi;
    return a >= 0x10000 && VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

static void fault_dump_ptr(const char *reg, uint64_t a) {
    MEMORY_BASIC_INFORMATION mbi = {0};
    if (a < 0x10000 || !VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return;
    vs_log("fault:   %s=%#llx (alloc %p type %#lx prot %#lx)", reg, (unsigned long long)a,
           mbi.AllocationBase, (unsigned long)mbi.Type, (unsigned long)mbi.Protect);
}

static LONG CALLBACK fault_report(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    int cxx = er->ExceptionCode == 0xe06d7363u; /* MSVC C++ throw */
    /* Also report other error-severity exceptions (stack overflow, illegal
     * instructions we do not emulate, ...); the emulated ones are handled by
     * earlier handlers and never reach this one. */
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && !cxx && (er->ExceptionCode >> 30) != 3)
        return EXCEPTION_CONTINUE_SEARCH;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && !cxx)
        vs_log("fault: exception %#lx at %p", (unsigned long)er->ExceptionCode, er->ExceptionAddress);
    static volatile LONG reported;
    if (InterlockedIncrement(&reported) > 8) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT c = *ep->ContextRecord;
    char name[160];
    frame_name(c.Rip, name, sizeof name);
    if (cxx) {
        vs_log("fault: C++ exception thrown (object %#llx, throwinfo rva %#llx, image %#llx)",
               (unsigned long long)er->ExceptionInformation[1], (unsigned long long)er->ExceptionInformation[2],
               (unsigned long long)er->ExceptionInformation[3]);
    } else
    vs_log("fault: AV %s %#llx at %p (%s) rax=%#llx rbx=%#llx rcx=%#llx rdx=%#llx rsi=%#llx "
           "rdi=%#llx r8=%#llx r9=%#llx rsp=%#llx",
           er->ExceptionInformation[0] ? "write" : "read",
           (unsigned long long)er->ExceptionInformation[1], er->ExceptionAddress, name,
           c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.R8, c.R9, c.Rsp);
    {
        char ra[160], rc[160];
        frame_name(c.Rax, ra, sizeof ra);
        frame_name(c.Rcx, rc, sizeof rc);
        vs_log("fault:   rax in %s, rcx in %s", ra, rc);
        if (!cxx) {
            fault_dump_ptr("rax", c.Rax);
            fault_dump_ptr("rcx", c.Rcx);
        }
    }
    log_backtrace("fault", c, 24);
    /* Diagnostics: VISPOT_FAULT_PEEK=addr[,addr...] (hex) logs the qword at each.
     * A chain addr>off[>off...] follows pointers: a = [a] + off at each step. */
    char peek[512];
    DWORD pn = GetEnvironmentVariableA("VISPOT_FAULT_PEEK", peek, sizeof peek);
    if (pn && pn < sizeof peek) {
        for (char *t = strtok(peek, ","); t; t = strtok(NULL, ",")) {
            char *end;
            uint64_t a = strtoull(t, &end, 16);
            int ok = 1;
            while (ok && *end == '>') {
                uint64_t off = strtoull(end + 1, &end, 16);
                ok = readable_qword(a);
                if (ok) a = *(volatile uint64_t *)(uintptr_t)a + off;
            }
            if (ok && readable_qword(a))
                vs_log("fault:   peek %s [%#llx] = %#llx", t, (unsigned long long)a,
                       (unsigned long long)*(volatile uint64_t *)(uintptr_t)a);
            else
                vs_log("fault:   peek %s [%#llx] unreadable", t, (unsigned long long)a);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void log_backtrace(const char *tag, CONTEXT c, int depth) {
    char name[160];
    for (int i = 0; i < depth && (c.Rip || i == 0); i++) { /* Rip 0: call through NULL */
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = c.Rip ? RtlLookupFunctionEntry(c.Rip, &base, NULL) : NULL;
        if (!fn) { /* leaf function: return address at [rsp] */
            c.Rip = *(DWORD64 *)(uintptr_t)c.Rsp;
            c.Rsp += 8;
        } else {
            void *hd; DWORD64 ef;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &hd, &ef, NULL);
        }
        if (!c.Rip) break;
        frame_name(c.Rip, name, sizeof name);
        vs_log("%s:   #%d %p %s", tag, i + 1, (void *)(uintptr_t)c.Rip, name);
    }
}

/* ---- Stall monitor ---------------------------------------------------------
 * d3d12_xs calls VispotXMemHeartbeat at every present. When none arrives for
 * VISPOT_STALL_DUMP_S (default 8) seconds, every other thread's stack is
 * logged once ("stall:" lines), and again at 20 s, before the title's own
 * 30 s watchdog stops the process: what the render/main threads are blocked
 * on. Each thread is suspended only to read its context and resumed before
 * unwinding, so no lock is held while this thread logs. 0 disables. */
static volatile LONG64 heartbeat_ms;

/* Another thread's stack, copied while that thread is suspended, so its
 * frames can be unwound after it is resumed. Unwinding the live stack faulted
 * (run xdsp3: the stack changed under RtlVirtualUnwind and an unchecked
 * [rsp] read hit 0x1a). Unwinding while it stays suspended could deadlock on a
 * lock it holds. Only the stall monitor thread uses this buffer. The slack
 * past the copy stays zero, so a frame that reads beyond the copy sees zeros,
 * never another allocation. */
#define STALL_STACK_MAX (256u << 10)
#define STALL_STACK_SLACK (64u << 10)
static uint8_t stall_stack[STALL_STACK_MAX + STALL_STACK_SLACK];
static uint64_t stall_stack_va; /* address of stall_stack[0] in the thread */

/* Copy the committed stack from rsp upwards (the thread's frames), capped.
 * Only memory operations; returns the bytes copied (0: rsp not readable). */
static size_t snapshot_stack(uint64_t rsp) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!rsp || !VirtualQuery((void *)(uintptr_t)rsp, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return 0;
    uint64_t end = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    size_t n = end - rsp > STALL_STACK_MAX ? STALL_STACK_MAX : (size_t)(end - rsp);
    memcpy(stall_stack, (const void *)(uintptr_t)rsp, n);
    memset(stall_stack + n, 0, sizeof stall_stack - n);
    stall_stack_va = rsp;
    return n;
}

/* log_backtrace over the snapshot: rsp and stack-relative rbp are rebased into
 * the copy, and the walk stops when rsp leaves it, so a corrupt or changing
 * stack can never fault the monitor. */
static void log_snapshot_backtrace(const char *tag, CONTEXT c, size_t copied, int depth) {
    if (copied < 8) return;
    uint64_t lo = (uint64_t)(uintptr_t)stall_stack, delta = lo - stall_stack_va;
    char name[160];
    c.Rsp += delta;
    for (int i = 0; i < depth && c.Rip; i++) {
        if (c.Rbp >= stall_stack_va && c.Rbp < stall_stack_va + copied) c.Rbp += delta;
        if (c.Rsp < lo || c.Rsp + 8 > lo + copied) break;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        if (!fn) { /* leaf function: return address at [rsp] */
            c.Rip = *(DWORD64 *)(uintptr_t)c.Rsp;
            c.Rsp += 8;
        } else {
            /* A frame-pointer function unwinds from its frame register, not
             * rsp (UNWIND_INFO byte 3, low nibble; x64 numbering matches the
             * CONTEXT Rax..R15 order). Run h5e: a vispot_rdna2 frame had that
             * register holding a non-stack value (~0x30) and RtlVirtualUnwind
             * read 0x68, killing the title from inside the stall dump. Rebase
             * it into the copy like rbp, or stop the walk when it is not a
             * stack address. */
            const uint8_t *ui = (const uint8_t *)(uintptr_t)(base + fn->UnwindData);
            unsigned fr = ui[3] & 15u;
            if (fr) {
                DWORD64 *reg = &c.Rax + fr;
                if (fr != 5 && *reg >= stall_stack_va && *reg < stall_stack_va + copied) *reg += delta;
                if (*reg < lo || *reg >= lo + copied) break;
            }
            void *hd;
            DWORD64 ef;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &hd, &ef, NULL);
        }
        if (!c.Rip) break;
        frame_name(c.Rip, name, sizeof name);
        vs_log("%s:   #%d %p %s", tag, i + 1, (void *)(uintptr_t)c.Rip, name);
    }
}

static DWORD WINAPI stall_monitor(void *arg) {
    (void)arg;
    char e[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_STALL_DUMP_S", e, sizeof e);
    int first = n && n < sizeof e ? atoi(e) : 8;
    if (first <= 0) return 0;
    int dumped = 0;
    for (;;) {
        Sleep(500);
        uint64_t now = GetTickCount64(), last = (uint64_t)heartbeat_ms;
        uint64_t quiet = now > last ? now - last : 0;
        if (quiet < (uint64_t)first * 1000) { dumped = 0; continue; }
        if (dumped >= 2 || (dumped == 1 && quiet < 20000)) continue;
        dumped++;
        vs_log("stall: no present for %.1f s: thread stacks (dump %d)", quiet / 1000.0, dumped);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        THREADENTRY32 te = {.dwSize = sizeof te};
        DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                  te.th32ThreadID);
            if (!h) continue;
            CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
            size_t copied = 0;
            BOOL suspended = SuspendThread(h) != (DWORD)-1;
            BOOL got = suspended && GetThreadContext(h, &c);
            if (got) copied = snapshot_stack(c.Rsp); /* memory copy only: no locks while suspended */
            if (suspended) ResumeThread(h);
            CloseHandle(h);
            if (!got) continue;
            char name[160];
            frame_name(c.Rip, name, sizeof name);
            char tag[32];
            snprintf(tag, sizeof tag, "stall %04lx", (unsigned long)te.th32ThreadID);
            vs_log("%s: rip %p %s", tag, (void *)(uintptr_t)c.Rip, name);
            log_snapshot_backtrace(tag, c, copied, 16);
        }
        CloseHandle(snap);
    }
    return 0;
}
__declspec(dllexport) void WINAPI VispotXMemHeartbeat(void) {
    static volatile LONG started;
    heartbeat_ms = (LONG64)GetTickCount64();
    if (!started && !InterlockedExchange(&started, 1)) {
        HANDLE t = CreateThread(NULL, 0, stall_monitor, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}

/* Opt-in per-thread x64 hardware breakpoints. VISPOT_WATCH accepts up to four
 * comma-separated hex addresses. The suffix is a write width (1, 2, 4, 8,
 * default 8), r for an 8-byte read/write watch, or x for execution. An address
 * vN+off is relative to the Nth (0-based) XMemVirtualAlloc result and re-arms
 * all threads once resolved. Exec hits also dump qwords behind rcx/rdx/r8/rbx/r15.
 * VISPOT_WATCH_BT=N sets how many hits per watch log a backtrace (default 8).
 * Off unless VISPOT_WATCH is set. No title instructions are patched. */
static struct {
    DWORD64 address;
    unsigned width;
    int access;        /* 1: read/write watch (DR7 RW=11) instead of write-only */
    int alloc;         /* vN+off: resolve against the Nth XMemVirtualAlloc result (1-based; 0 = absolute) */
    DWORD64 offset;
    volatile LONG64 last;
    volatile LONG hits;
} watches[4];
static unsigned watch_count;
static LONG watch_backtraces = 8; /* VISPOT_WATCH_BT: hits per watch that log a backtrace */
/* VISPOT_WATCH_PEEK="rcx+30>0,rdx" (hex offsets): at an exec watch hit, start
 * at register+off, follow each '>off' as a = [a] + off, then log 8 qwords. */
static void watch_peek(const CONTEXT *c) {
    char spec[256];
    DWORD n = GetEnvironmentVariableA("VISPOT_WATCH_PEEK", spec, sizeof spec);
    if (!n || n >= sizeof spec) return;
    static const char names[][4] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    const DWORD64 vals[] = {c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsp, c->Rbp, c->Rsi, c->Rdi, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
    char *save = NULL;
    for (char *t = strtok_s(spec, ",", &save); t; t = strtok_s(NULL, ",", &save)) {
        int r = -1;
        for (int k = 0; k < 16; k++) {
            size_t l = strlen(names[k]);
            if (!strncmp(t, names[k], l) && (t[l] == '+' || t[l] == '>' || !t[l]) ) { r = k; break; }
        }
        if (r < 0) continue;
        char *e = t + strlen(names[r]);
        uint64_t a = vals[r];
        if (*e == '+') a += strtoull(e + 1, &e, 16);
        int ok = 1;
        while (ok && *e == '>') {
            uint64_t off = strtoull(e + 1, &e, 16);
            ok = readable_qword(a);
            if (ok) a = *(volatile uint64_t *)(uintptr_t)a + off;
        }
        if (!ok || !readable_qword(a) || !readable_qword(a + 56)) { vs_log("watch:   peek %s [%#llx] unreadable", t, (unsigned long long)a); continue; }
        const uint64_t *q = (const uint64_t *)(uintptr_t)a;
        vs_log("watch:   peek %s [%#llx] %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx", t, (unsigned long long)a,
               q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
    }
}

static DWORD64 watch_control;

static LONG CALLBACK report_watch(EXCEPTION_POINTERS *ep) {
    CONTEXT *c = ep->ContextRecord;
    unsigned mask = (1u << watch_count) - 1;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(c->Dr6 & mask))
        return EXCEPTION_CONTINUE_SEARCH;
    for (unsigned i = 0; i < watch_count; i++) {
        if (!(c->Dr6 & (1u << i))) continue;
        if (!watches[i].width) c->EFlags |= 0x10000; /* RF: resume at the watched instruction. */
        LONG hits = InterlockedIncrement(&watches[i].hits);
        if (hits > 1024 && !vs_should_log(hits)) continue;
        DWORD64 address = watches[i].address;
        vs_log("watch: %s %#llx #%ld rip=%#llx rax=%#llx rbx=%#llx rcx=%#llx rdx=%#llx rdi=%#llx rsi=%#llx "
               "r8=%#llx r9=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx",
               !watches[i].width ? "exec" : watches[i].access ? "access" : "write", address, hits, c->Rip, c->Rax, c->Rbx,
               c->Rcx, c->Rdx, c->Rdi, c->Rsi, c->R8, c->R9, c->R12, c->R13, c->R14, c->R15);
        if (!watches[i].width) { /* exec: qwords behind the argument registers (6 for rcx, else 2) */
            DWORD64 regs[5] = { c->Rcx, c->Rdx, c->R8, c->Rbx, c->R15 };
            static const char names[5][4] = { "rcx", "rdx", "r8", "rbx", "r15" };
            for (int r = 0; r < 5; r++) {
                int n = r ? 2 : 6;
                DWORD64 q[6];
                if (regs[r] < 0x10000 || !readable_qword(regs[r]) || !readable_qword(regs[r] + 8 * n - 8)) continue;
                memcpy(q, (void *)(uintptr_t)regs[r], 8 * n);
                if (n == 2)
                    vs_log("watch:   [%s] %#llx %#llx", names[r], q[0], q[1]);
                else
                    vs_log("watch:   [%s] %#llx %#llx %#llx %#llx %#llx %#llx", names[r], q[0], q[1], q[2], q[3], q[4], q[5]);
            }
        }
        if (!watches[i].width) watch_peek(c);
        if (watches[i].width) {
            DWORD64 value = 0;
            if (ReadProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)address, &value,
                                  watches[i].width, NULL)) {
                DWORD64 previous = InterlockedExchange64(&watches[i].last, value);
                vs_log("watch:   value %#llx -> %#llx", previous, value);
            }
        }
        if (hits <= watch_backtraces) log_backtrace("watch", *c, 8);
    }
    c->Dr6 &= ~(DWORD64)mask;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static BOOL set_debug_registers(HANDLE thread) {
    CONTEXT c = { .ContextFlags = CONTEXT_DEBUG_REGISTERS, .Dr7 = watch_control };
    c.Dr0 = watches[0].address;
    c.Dr1 = watches[1].address;
    c.Dr2 = watches[2].address;
    c.Dr3 = watches[3].address;
    /* wineserver applies debug registers via ptrace; it can transiently refuse. */
    for (int tries = 0; !SetThreadContext(thread, &c); tries++) {
        if (tries == 20) return FALSE;
        Sleep(5);
    }
    return TRUE;
}

static void arm_watch(void) {
    if (!set_debug_registers(GetCurrentThread()))
        vs_log("watch: SetThreadContext failed (%lu)", GetLastError());
}

/* Applies the current registers to every other thread of the process too. */
static void arm_watch_all(void) {
    arm_watch();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = { .dwSize = sizeof te };
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    unsigned armed = 0, failed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE t = OpenThread(THREAD_SET_CONTEXT | THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE,
                              te.th32ThreadID);
        if (!t) { failed++; continue; }
        if (SuspendThread(t) != (DWORD)-1) {
            if (set_debug_registers(t)) armed++; else failed++;
            ResumeThread(t);
        } else failed++;
        CloseHandle(t);
    }
    CloseHandle(snap);
    vs_log("watch: re-armed %u other threads (%u failed)", armed, failed);
}

static void init_watch(void) {
    char list[128];
    DWORD n = GetEnvironmentVariableA("VISPOT_WATCH", list, sizeof list);
    if (!n) return;
    if (n >= sizeof list) goto invalid;
    char bt[16];
    DWORD btn = GetEnvironmentVariableA("VISPOT_WATCH_BT", bt, sizeof bt);
    if (btn && btn < sizeof bt) watch_backtraces = strtol(bt, NULL, 10);
    const char *p = list;
    do {
        char *end;
        if (watch_count == 4) goto invalid;
        int alloc = 0;
        if (*p == 'v') { /* vN+off: relative to the Nth XMemVirtualAlloc result (0-based) */
            alloc = (int)strtoul(p + 1, &end, 10) + 1;
            if (end == p + 1 || *end != '+') goto invalid;
            p = end + 1;
        }
        if (!isxdigit((unsigned char)*p)) goto invalid;
        DWORD64 address = strtoull(p, &end, 16);
        p = end;
        unsigned width = 8;
        int access = 0;
        if (*p == ':') {
            p++;
            if (*p == 'x') width = 0;
            else if (*p == 'r') access = 1; /* 8-byte read/write */
            else if (*p == '1' || *p == '2' || *p == '4' || *p == '8') width = *p - '0';
            else goto invalid;
            p++;
        }
        if ((!address && !alloc) || (width && address % width) || (*p && *p != ',')) goto invalid;
        unsigned i = watch_count++;
        watches[i].width = width;
        watches[i].access = access;
        DWORD64 kind = width ? (access ? 3 : 1) | ((width == 8 ? 2 : width - 1) << 2) : 0;
        watch_control |= kind << (16 + 4 * i);
        if (alloc) { /* armed by watch_alloc once the allocation exists */
            watches[i].alloc = alloc;
            watches[i].offset = address;
            continue;
        }
        watches[i].address = address;
        watch_control |= 1ull << (2 * i);
        if (width) {
            DWORD64 value = 0;
            ReadProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)address, &value, width, NULL);
            watches[i].last = value;
        }
    } while (*p++ == ',');
    if (AddVectoredExceptionHandler(1, report_watch)) {
        arm_watch();
        vs_log("watch: enabled %u hardware breakpoints", watch_count);
        return;
    }
    vs_log("watch: could not install exception handler");
    watch_count = 0;
    return;

invalid:
    vs_log("watch: invalid VISPOT_WATCH (expected up to four hex addresses with optional :1, :2, :4, :8 or :x)");
    watch_count = 0;
}

/* Resolves vN+off watches. Threads created later arm at DLL_THREAD_ATTACH;
 * already-running threads other than the caller keep the old registers. */
static void watch_alloc(void *p) {
    static volatile LONG allocs;
    if (!watch_count) return;
    LONG n = InterlockedIncrement(&allocs);
    int changed = 0;
    for (unsigned i = 0; i < watch_count; i++) {
        if (watches[i].alloc != n || !p) continue;
        watches[i].address = (DWORD64)(uintptr_t)p + watches[i].offset;
        watch_control |= 1ull << (2 * i);
        changed = 1;
        vs_log("watch: v%ld+%#llx resolved to %#llx", n - 1, (unsigned long long)watches[i].offset,
               (unsigned long long)watches[i].address);
    }
    if (changed) arm_watch_all();
}

void vs_alloc_trace_init(void);

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        vs_alloc_trace_init();
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_SKIP_INT3", v, sizeof v);
        if (!(n == 1 && v[0] == '0')) AddVectoredExceptionHandler(1, skip_int3);
        AddVectoredExceptionHandler(1, fault_report);
        n = GetEnvironmentVariableA("VISPOT_EMULATE_AMD", v, sizeof v);
        if (!(n == 1 && v[0] == '0')) AddVectoredExceptionHandler(1, emulate_amd);
        init_watch();
        if (!watch_count) DisableThreadLibraryCalls(inst);
    } else if (reason == DLL_THREAD_ATTACH && watch_count) {
        arm_watch();
    }
    return TRUE;
}
