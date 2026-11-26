/* Wine capability probe (MIT OR Apache-2.0): VirtualAlloc2 placeholders +
 * MapViewOfFile3(MEM_REPLACE_PLACEHOLDER) + aliasing, the mechanism behind
 * xmem's PhysicalMemoryBackend. Prints PASS/FAIL per step. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef PVOID(WINAPI *PFN_VA2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef PVOID(WINAPI *PFN_MV3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef BOOL(WINAPI *PFN_UV2)(HANDLE, PVOID, ULONG);

#define PG (64u * 1024u)
#define STEP(ok, what) do { DWORD e_ = GetLastError(); int ok_ = (ok); printf("%s %s\n", ok_ ? "PASS" : "FAIL", what); fflush(stdout); if (!ok_) { printf("  err=%lu\n", e_); return 1; } } while (0)

int main(void) {
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    PFN_VA2 va2 = (PFN_VA2)(void *)GetProcAddress(kb, "VirtualAlloc2");
    PFN_MV3 mv3 = (PFN_MV3)(void *)GetProcAddress(kb, "MapViewOfFile3");
    PFN_UV2 uv2 = (PFN_UV2)(void *)GetProcAddress(kb, "UnmapViewOfFile2");
    STEP(va2 && mv3 && uv2, "exports VirtualAlloc2/MapViewOfFile3/UnmapViewOfFile2");
    const SIZE_T region = (SIZE_T)24 << 30; /* like the title's MEM_PHYSICAL reservation */
    char *base = va2(NULL, NULL, region, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
    STEP(base != NULL, "reserve 24 GiB placeholder");
    HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT, 0, 64 * PG, NULL);
    STEP(sec != NULL, "pagefile-backed section (4 MiB)");
    /* split placeholder at [base+PG, base+3PG) and map pages 5..6 there */
    STEP(VirtualFree(base + PG, 2 * PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), "split placeholder");
    char *v1 = mv3(sec, GetCurrentProcess(), base + PG, 5 * PG, 2 * PG, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    printf("  base=%p v1=%p\n", (void *)base, (void *)v1);
    STEP(v1 == base + PG, "MapViewOfFile3 replace placeholder");
    memset(v1, 0x5a, 2 * PG);
    /* alias page 5 at a second VA far away */
    char *a = base + ((SIZE_T)20 << 30);
    STEP(VirtualFree(a, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), "split far placeholder");
    char *v2 = mv3(sec, GetCurrentProcess(), a, 5 * PG, PG, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    STEP(v2 == a, "map alias view");
    v2[123] = 0x11;
    STEP(v1[123] == 0x11 && v2[PG - 1] == 0x5a, "aliasing coherent");
    STEP(uv2(GetCurrentProcess(), v1, MEM_PRESERVE_PLACEHOLDER), "unmap preserving placeholder");
    char *v3 = mv3(sec, GetCurrentProcess(), base + PG, 7 * PG, 2 * PG, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    STEP(v3 == base + PG && v3[0] == 0, "remap different pages into same slot");
    printf("PASS placeholder probe\n");
    return 0;
}
