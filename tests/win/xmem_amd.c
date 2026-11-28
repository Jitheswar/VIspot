/* CLZERO loops and MONITORX/MWAITX waits: emulated by xmem.dll's #UD handler
 * on CPUs without them (Intel), native on AMD. Either way the memory, register
 * and flag results must match the ISA. Uses the exact instruction sequences
 * the title runs (see shims/xmem/amd_fast.c). Prints the per-line cost of the
 * CLZERO loop and the number of wait iterations, for the benchmark notes. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CF 0x1
#define ZF 0x40

static int fail;

static void expect(int ok, const char *what) {
    if (!ok) { printf("FAIL %s\n", what); fail = 1; }
}

/* clzero; add rax,0x40; cmp rax,r10; jb <clzero>   (title loop at 0x144e8aa70) */
static uint64_t loop_r10(uint64_t *rax_io, uint64_t end) {
    register uint64_t rax asm("rax") = *rax_io;
    register uint64_t r10 asm("r10") = end;
    uint64_t fl;
    __asm__ volatile(".byte 0x0f,0x01,0xfc, 0x48,0x83,0xc0,0x40, 0x4c,0x39,0xd0, 0x72,0xf4\n\t"
                     "pushfq\n\tpopq %2" : "+r"(rax), "+r"(r10), "=r"(fl) : : "memory", "cc");
    *rax_io = rax;
    return fl;
}

/* clzero; add rax,0x40; cmp rax,rdx; jb <clzero>   (title loop at 0x144e8aaf0) */
static uint64_t loop_rdx(uint64_t *rax_io, uint64_t end) {
    register uint64_t rax asm("rax") = *rax_io;
    register uint64_t rdx asm("rdx") = end;
    uint64_t fl;
    __asm__ volatile(".byte 0x0f,0x01,0xfc, 0x48,0x83,0xc0,0x40, 0x48,0x39,0xd0, 0x72,0xf4\n\t"
                     "pushfq\n\tpopq %2" : "+r"(rax), "+r"(rdx), "=r"(fl) : : "memory", "cc");
    *rax_io = rax;
    return fl;
}

static int all(const uint8_t *p, size_t n, uint8_t v) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != v) return 0;
    return 1;
}

/* Zero [start, end) with the title's loop shape; the reference result is what
 * the loop does on hardware: whole lines from start&~63, at least one line,
 * until rax >= end. */
static void clzero_case(uint8_t *buf, size_t bufsz, size_t off, size_t len, int use_rdx, const char *name) {
    memset(buf, 0xaa, bufsz);
    uint64_t rax0 = (uint64_t)(uintptr_t)(buf + off), end = rax0 + len, rax = rax0;
    uint64_t lines = end > rax0 ? (end - rax0 + 63) / 64 : 1;
    uint64_t fl = use_rdx ? loop_rdx(&rax, end) : loop_r10(&rax, end);
    size_t z0 = (size_t)((rax0 & ~63ull) - (uint64_t)(uintptr_t)buf), zn = (size_t)lines * 64;
    char what[160];
    snprintf(what, sizeof what, "%s: zeroed range", name);
    expect(all(buf + z0, zn, 0), what);
    snprintf(what, sizeof what, "%s: bytes outside the loop untouched", name);
    expect(all(buf, z0, 0xaa) && all(buf + z0 + zn, bufsz - z0 - zn, 0xaa), what);
    snprintf(what, sizeof what, "%s: rax after loop", name);
    expect(rax == rax0 + lines * 64, what);
    snprintf(what, sizeof what, "%s: flags of the final cmp", name);
    expect(!!(fl & CF) == (rax < end) && !!(fl & ZF) == (rax == end), what);
}

static volatile uint64_t word;

static DWORD WINAPI writer(void *p) {
    Sleep((DWORD)(uintptr_t)p);
    word = 1;
    return 0;
}

static void monitorx(const volatile void *a) {
    register const volatile void *rax asm("rax") = a;
    register uint32_t ecx asm("ecx") = 0, edx asm("edx") = 0;
    __asm__ volatile(".byte 0x0f,0x01,0xfa" : : "r"(rax), "r"(ecx), "r"(edx) : "memory");
}

static void mwaitx(uint32_t ticks) { /* ecx bit 1: timer in ebx, as the title does */
    register uint32_t eax asm("eax") = 0, ecx asm("ecx") = 2, ebx asm("ebx") = ticks;
    __asm__ volatile(".byte 0x0f,0x01,0xfb" : : "r"(eax), "r"(ecx), "r"(ebx) : "memory");
}

static double ms_since(LARGE_INTEGER t0) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
}

int main(void) {
    if (!LoadLibraryA("xmem.dll")) { printf("FAIL load xmem.dll\n"); return 1; }
    size_t bufsz = 1 << 20;
    uint8_t *buf = VirtualAlloc(NULL, bufsz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) { printf("FAIL alloc\n"); return 1; }

    clzero_case(buf, 0x4000, 64, 0x1b80, 0, "aligned 0x1b80 block (r10)");
    clzero_case(buf, 0x4000, 128, 0x380, 1, "aligned 0x380 block (rdx)");
    clzero_case(buf, 0x4000, 64 + 5, 200, 0, "unaligned start, partial last line");
    clzero_case(buf, 0x4000, 256, 0, 0, "empty range still clears one line");
    clzero_case(buf, 0x4000, 256, 1, 1, "one byte clears one line");

    /* Cost of the loop: 256 KiB blocks, 64 passes. */
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const int passes = 64;
    const size_t block = 256 << 10;
    for (int i = 0; i < passes; i++) {
        uint64_t rax = (uint64_t)(uintptr_t)buf;
        loop_r10(&rax, rax + block);
    }
    double ms = ms_since(t0);
    double lines = (double)passes * (double)(block / 64);
    printf("clzero loop: %.0f lines in %.1f ms (%.1f ns/line)\n", lines, ms, ms * 1e6 / lines);

    /* MWAITX with nothing armed and nothing changing must return (bounded). */
    QueryPerformanceCounter(&t0);
    for (int i = 0; i < 100; i++) { monitorx(&word); mwaitx(1000); }
    ms = ms_since(t0);
    expect(ms < 5000, "100 unchanged MONITORX/MWAITX waits return");
    printf("idle wait: 100 waits in %.1f ms\n", ms);

    /* A store after MONITORX but before MWAITX must not be missed. */
    word = 0;
    monitorx(&word);
    word = 2;
    QueryPerformanceCounter(&t0);
    mwaitx(1000);
    ms = ms_since(t0);
    expect(ms < 100, "store between MONITORX and MWAITX wakes it");

    /* The title's wait loop: re-arm, check, wait, until another thread stores. */
    word = 0;
    HANDLE h = CreateThread(NULL, 0, writer, (void *)(uintptr_t)30, 0, NULL);
    QueryPerformanceCounter(&t0);
    unsigned iters = 0;
    for (;;) {
        monitorx(&word);
        if (word) break;
        mwaitx(1000);
        iters++;
        if (word) break;
        if (ms_since(t0) > 10000) break;
    }
    ms = ms_since(t0);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    expect(word == 1, "wait loop sees the other thread's store");
    expect(ms < 10000, "wait loop finishes");
    printf("wait loop: woke after %.1f ms, %u MWAITX iterations\n", ms, iters);

    VirtualFree(buf, 0, MEM_RELEASE);
    if (!fail) printf("PASS xmem amd\n");
    return fail;
}
