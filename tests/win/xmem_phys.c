/* xmem physical-page regression test (MIT OR Apache-2.0).
 * Exercises xmem.dll exports: MEM_PHYSICAL reserve, allocate, map, alias via
 * scatter, remap, unmap, free, reuse zeroing, MEM_PHYSICAL|MEM_COMMIT, and the
 * 4 KiB frame numbering the title packs as frame >> 4 (0x140f2c470). */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../shims/xmem/physmem.h"

typedef void *(*PFN_VA)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef BOOL (*PFN_ALLOC)(uint64_t, uint64_t *, uint64_t *);
typedef BOOL (*PFN_MAP)(void *, uint64_t, const uint64_t *);
typedef BOOL (*PFN_SCAT)(void *const *, uint64_t, const uint64_t *);
#define PG 65536
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s (line %d)\n", m, __LINE__); return 1; } } while (0)

static HRESULT WINAPI check_aliases(void *context, void *const *pages,
                                    const vispot_xmem_alias *aliases, size_t count) {
    void *const *expected = context;
    BOOL first = FALSE, second = FALSE;
    if (count != 2) return E_FAIL;
    for (size_t i = 0; i < count; ++i) {
        if (aliases[i].page_index != 0) return E_FAIL;
        first |= aliases[i].address == expected[0];
        second |= aliases[i].address == expected[1];
    }
    if (!first || !second) return E_FAIL;
    ((char *)pages[0])[100] = 7;
    return S_OK;
}

static HRESULT WINAPI test_import(void *context) { return *(HRESULT *)context; }

int main(void) {
    HMODULE x = LoadLibraryA("xmem.dll");
    CHECK(x, "load xmem");
    PFN_VA va = (PFN_VA)(void *)GetProcAddress(x, "XMemVirtualAlloc");
    PFN_ALLOC al = (PFN_ALLOC)(void *)GetProcAddress(x, "XMemAllocatePhysicalPages");
    typedef BOOL (*PFN_FREE)(uint64_t, const uint64_t *);
    PFN_FREE fr = (PFN_FREE)(void *)GetProcAddress(x, "XMemFreePhysicalPages");
    PFN_MAP map = (PFN_MAP)(void *)GetProcAddress(x, "XMemMapPhysicalPages");
    PFN_SCAT sc = (PFN_SCAT)(void *)GetProcAddress(x, "XMemMapPhysicalPagesScatter");
    vispot_xmem_access_pages_fn access_pages =
        (vispot_xmem_access_pages_fn)(void *)GetProcAddress(x, "VispotXMemAccessPages");
    BOOL (WINAPI *resident)(uint64_t *) = (void *)GetProcAddress(x, "VispotXMemResidentBytes");
    vispot_xmem_import_fn import = (void *)GetProcAddress(x, "VispotXMemImport");
    uint64_t (WINAPI *span)(const void *, BOOL *) = (void *)GetProcAddress(x, "VispotXMemBackingSpan");
    BOOL (WINAPI *contig)(const void *, void **, uint64_t *, void **, uint64_t *, uint64_t *) =
        (void *)GetProcAddress(x, "VispotXMemContigRun");
    BOOL (WINAPI *mapped_run)(const void *, void **, uint64_t *) =
        (void *)GetProcAddress(x, "VispotXMemMappedRun");
    CHECK(contig && mapped_run, "import run exports");
    CHECK(va && al && fr && map && sc && access_pages && resident && import && span, "exports");
    uint64_t empty, mapped, aliased;
    CHECK(resident(&empty), "sample empty physical backing");
    char *r = va(NULL, (uint64_t)24 << 30, 0x20402000, 0x21, 4);
    CHECK(r, "24 GiB MEM_PHYSICAL reserve");
    BOOL committed = TRUE;
    CHECK(!span(&committed, &committed), "foreign virtual address uses fallback");
    CHECK(span(r + 1, &committed) == ((uint64_t)24 << 30) - 1 && !committed, "placeholder backing extent");
    uint64_t n = 8, p[8];
    CHECK(al(0x280, &n, p) && n == 8, "allocate 8 pages");
    for (int i = 0; i < 8; i++) CHECK(!(p[i] & 15), "page numbers are 4 KiB frames (multiples of 16)");
    for (int i = 1; i < 8; i++) CHECK((p[i] >> 4) != (p[0] >> 4), "distinct pages keep distinct frame >> 4");
    CHECK(map(r, 8, p), "map 8 pages");
    CHECK(span(r + 1, &committed) > 0 && committed, "mapped backing extent at unaligned address");
    CHECK(span(r + 8 * PG, &committed) > 0 && !committed, "placeholder after mapped pages");
    for (int i = 0; i < 8 * PG; i += 4096) CHECK(r[i] == 0, "fresh pages zeroed");
    memset(r, 0x42, 8 * PG);
    CHECK(resident(&mapped) && mapped == empty + 8 * PG, "count populated physical backing");
    void *alias = r + ((uint64_t)16 << 30);
    CHECK(sc(&alias, 1, &p[3]), "scatter alias page 3");
    CHECK(((char *)alias)[100] == 0x42, "alias sees data");
    CHECK(resident(&aliased) && aliased == mapped, "alias does not double count backing");
    void *expected_aliases[] = {r + 3 * PG, alias};
    CHECK(access_pages(&p[3], 1, check_aliases, expected_aliases) == S_OK, "enumerate both physical aliases");
    CHECK(r[3 * PG + 100] == 7 && ((char *)alias)[100] == 7, "backing write visible through both aliases");
    uint64_t swap[2] = {p[1], p[0]};
    CHECK(map(r, 2, swap), "remap swapped pages");
    r[0] = 1; CHECK(r[PG] == 0x42 && r[0] == 1, "remap took effect");
    CHECK(map(r, 8, NULL), "unmap 8 pages");
    CHECK(span(r + 1, &committed) > 0 && !committed, "unmapped view becomes a placeholder");
    CHECK(sc(&alias, 1, NULL), "unmap alias");
    uint64_t unmapped, freed;
    CHECK(resident(&unmapped) && unmapped == mapped, "unmap keeps owned physical backing");
    CHECK(fr(n, p), "free pages");
    CHECK(resident(&freed) && freed == empty, "free punches unmapped physical backing");
    printf("xmem backing bytes: empty %llu, mapped %llu, aliased %llu, unmapped %llu, freed %llu\n",
           (unsigned long long)empty, (unsigned long long)mapped, (unsigned long long)aliased,
           (unsigned long long)unmapped, (unsigned long long)freed);
    uint64_t m = 8, q[8];
    CHECK(al(0x280, &m, q) && m == 8, "reallocate");
    CHECK(resident(&freed) && freed == empty, "hole reuse stays demand-zero");
    CHECK(map(r, 8, q), "map reused pages");
    for (int i = 0; i < 8 * PG; i += 512) CHECK(r[i] == 0, "reused pages zeroed");
    char *c = va(NULL, 320 * (uint64_t)PG, 0x20403000, 0x181, 4);
    CHECK(c, "MEM_PHYSICAL|MEM_COMMIT 320 pages");
    c[0] = 1; c[320 * PG - 1] = 2;
    /* Mid-view remap: replace page 4 of an 8-page view with a fresh page. */
    uint64_t one = 1, extra;
    CHECK(al(0x280, &one, &extra) && one == 1, "allocate extra page");
    for (int i = 0; i < 8; i++) r[i * PG] = (char)(0x10 + i);
    CHECK(map(r + 4 * PG, 1, &extra), "remap middle page of multi-page view");
    CHECK(r[4 * PG] == 0 && r[3 * PG] == 0x13 && r[5 * PG] == 0x15, "neighbours intact after mid-view remap");
    void *chunk, *start;
    uint64_t chunk_size, length, offset;
    CHECK(contig(r + 3 * PG + 1, &chunk, &chunk_size, &start, &length, &offset)
          && start == r && length == 4 * PG, "import run stops before remapped page");
    CHECK(contig(r + 5 * PG, &chunk, &chunk_size, &start, &length, &offset)
          && start == r + 5 * PG && length == 3 * PG, "import run stops after remapped page");
    CHECK(mapped_run(r + 4 * PG, &start, &length) && start == r && length == 8 * PG,
          "mapped run joins physically disjoint views");
    CHECK(map(r + 4 * PG, 1, &q[4]), "restore contiguous backing across views");
    CHECK(contig(r + 4 * PG, &chunk, &chunk_size, &start, &length, &offset)
          && start == r && length == 8 * PG, "import run joins consecutive views");
    CHECK(!contig(r + 8 * PG, &chunk, &chunk_size, &start, &length, &offset),
          "placeholder cannot be imported");
    /* Unmap singles, then map a fresh run over the leftover placeholders. */
    CHECK(map(r, 8, NULL), "unmap fragmented range");
    CHECK(map(r, 8, q), "remap run over leftover single placeholders");
    CHECK(r[3 * PG] == 0x13, "data follows pages, not addresses");
    /* Free a page with two aliases, then fragment the main view elsewhere.
     * Neither the transient remap nor the first alias removal can punch it. */
    CHECK(sc(&alias, 1, &q[3]), "make a second alias for deferred free");
    CHECK(fr(1, &q[3]), "defer free of twice-mapped page");
    CHECK(map(r + 2 * PG, 1, NULL), "fragment view containing a pending free");
    CHECK(r[3 * PG] == 0x13 && ((char *)alias)[0] == 0x13, "fragmentation preserves pending backing");
    CHECK(sc(&alias, 1, NULL), "remove one alias");
    CHECK(r[3 * PG] == 0x13, "last alias still sees its bytes");
    uint64_t before_last, after_last;
    CHECK(resident(&before_last), "sample before final alias removal");
    CHECK(map(r + 3 * PG, 1, NULL), "remove last alias");
    CHECK(resident(&after_last) && after_last + PG == before_last, "last alias removal punches backing");

    /* Cached host imports can retain backing after their guest aliases go. */
    HRESULT success = S_OK, failure = E_FAIL;
    CHECK(import(r, PG, test_import, &success) == S_OK, "register successful host import");
    CHECK(import(r + PG, PG, test_import, &failure) == E_FAIL, "failed import does not retain backing");
    CHECK(map(r, 2, NULL), "unmap the two import candidates");
    CHECK(resident(&before_last), "sample before freeing import candidates");
    CHECK(fr(2, q), "free import candidates");
    CHECK(resident(&after_last) && after_last + PG == before_last, "punch only the page without an import");
    /* Performance bound: large consecutive maps must not be per-page. */
    static uint64_t big[32768];
    uint64_t nb = 32768;
    CHECK(al(0x380, &nb, big) && nb == 32768, "allocate 2 GiB of pages");
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    CHECK(map(r + ((uint64_t)1 << 30), 32768, big), "map 32768 pages");
    QueryPerformanceCounter(&t1);
    double secs = (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart;
    CHECK(secs < 1.0, "32768-page map under 1 s");
    printf("PASS xmem physical pages (32768-page map %.3f s)\n", secs);
    return 0;
}
