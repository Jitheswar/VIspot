/* xmem physical-page regression test (MIT OR Apache-2.0).
 * Exercises xmem.dll exports: MEM_PHYSICAL reserve, allocate, map, alias via
 * scatter, remap, unmap, free, reuse zeroing, and MEM_PHYSICAL|MEM_COMMIT. */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef void *(*PFN_VA)(void *, uint64_t, uint32_t, uint64_t, uint32_t);
typedef BOOL (*PFN_ALLOC)(uint64_t, uint64_t *, uint64_t *);
typedef BOOL (*PFN_MAP)(void *, uint64_t, const uint64_t *);
typedef BOOL (*PFN_SCAT)(void *const *, uint64_t, const uint64_t *);
#define PG 65536
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s (line %d)\n", m, __LINE__); return 1; } } while (0)

int main(void) {
    HMODULE x = LoadLibraryA("xmem.dll");
    CHECK(x, "load xmem");
    PFN_VA va = (PFN_VA)(void *)GetProcAddress(x, "XMemVirtualAlloc");
    PFN_ALLOC al = (PFN_ALLOC)(void *)GetProcAddress(x, "XMemAllocatePhysicalPages");
    PFN_ALLOC fr = (PFN_ALLOC)(void *)GetProcAddress(x, "XMemFreePhysicalPages");
    PFN_MAP map = (PFN_MAP)(void *)GetProcAddress(x, "XMemMapPhysicalPages");
    PFN_SCAT sc = (PFN_SCAT)(void *)GetProcAddress(x, "XMemMapPhysicalPagesScatter");
    CHECK(va && al && fr && map && sc, "exports");
    char *r = va(NULL, (uint64_t)24 << 30, 0x20402000, 0x21, 4);
    CHECK(r, "24 GiB MEM_PHYSICAL reserve");
    uint64_t n = 8, p[8];
    CHECK(al(0x280, &n, p) && n == 8, "allocate 8 pages");
    CHECK(map(r, 8, p), "map 8 pages");
    for (int i = 0; i < 8 * PG; i += 4096) CHECK(r[i] == 0, "fresh pages zeroed");
    memset(r, 0x42, 8 * PG);
    void *alias = r + ((uint64_t)16 << 30);
    CHECK(sc(&alias, 1, &p[3]), "scatter alias page 3");
    CHECK(((char *)alias)[100] == 0x42, "alias sees data");
    ((char *)alias)[100] = 7;
    CHECK(r[3 * PG + 100] == 7, "alias coherent");
    uint64_t swap[2] = {p[1], p[0]};
    CHECK(map(r, 2, swap), "remap swapped pages");
    r[0] = 1; CHECK(r[PG] == 0x42 && r[0] == 1, "remap took effect");
    CHECK(map(r, 8, NULL), "unmap 8 pages");
    CHECK(sc(&alias, 1, NULL), "unmap alias");
    CHECK(fr(0x280, &n, p), "free pages");
    uint64_t m = 8, q[8];
    CHECK(al(0x280, &m, q) && m == 8, "reallocate");
    CHECK(map(r, 8, q), "map reused pages");
    for (int i = 0; i < 8 * PG; i += 512) CHECK(r[i] == 0, "reused pages zeroed");
    char *c = va(NULL, 320 * (uint64_t)PG, 0x20403000, 0x181, 4);
    CHECK(c, "MEM_PHYSICAL|MEM_COMMIT 320 pages");
    c[0] = 1; c[320 * PG - 1] = 2;
    printf("PASS xmem physical pages\n");
    return 0;
}
