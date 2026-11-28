/* xmem fast paths for AMD-only instructions (MIT OR Apache-2.0).
 *
 * The title zeroes memory with CLZERO loops and waits on memory with
 * MONITORX/MWAITX spins. Intel CPUs raise #UD for all three, and every trap
 * costs microseconds under Wine: a 5-minute boot took about 8.4 million CLZERO
 * and 8.4 million MWAITX traps (about 28,000/s each), which showed up as intro
 * lag. These fast paths give exactly the same memory and register results
 * with far fewer traps:
 *
 *  - CLZERO loop: the title's loops are
 *        clzero; add rax,0x40; cmp rax,<reg>; jb <clzero>
 *    On the first trap the whole remaining block is zeroed at once and
 *    execution resumes after the loop with rax and the flags exactly as the
 *    loop leaves them (one trap per block instead of one per 64-byte line).
 *  - MWAITX: wait inside a single trap until the line armed by the last
 *    MONITORX on this thread changes, or AMD_MWAIT_MAX_US elapses. MWAITX may
 *    legally return early, so this keeps the semantics while folding many spin
 *    iterations (each previously two traps) into one.
 */
#include "vispot_shim.h"
#include <stdint.h>
#include <string.h>

#define AMD_MWAIT_MAX_US 200      /* bound on one wait: the condition may depend on other memory */
#define CLZERO_MAX_LINES (1u << 20) /* 64 MiB: anything larger falls back to per-line emulation */

/* VISPOT_AMD_FAST=1 enables both fast paths (off by default until the A/B
 * measurement in analysis/benchmarks.md is in). */
int amd_fast_enabled(void) {
    static int on = -1;
    if (on < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_AMD_FAST", v, sizeof v);
        on = n == 1 && v[0] == '1';
    }
    return on;
}

static _Thread_local const volatile uint64_t *monitored;
static _Thread_local uint64_t monitored_line[8];

static int writable(void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    uint8_t *a = p, *end = a + n;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
            !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ||
            (mbi.Protect & PAGE_GUARD))
            return 0;
        a = (uint8_t *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

/* Arithmetic flags of `cmp rax, end` (rax - end), merged into EFlags. */
static DWORD cmp_flags(DWORD eflags, uint64_t rax, uint64_t end) {
    uint64_t fl;
    __asm__ volatile("cmpq %2, %1\n\tpushfq\n\tpopq %0" : "=r"(fl) : "r"(rax), "r"(end) : "cc");
    const DWORD arith = 0x8d5; /* CF PF AF ZF SF OF */
    return (eflags & ~arith) | ((DWORD)fl & arith);
}

/* Returns 1 when the CLZERO at c->Rip heads a recognised loop and the whole
 * loop was performed; 0 to fall back to single-line emulation. */
int amd_fast_clzero(CONTEXT *c) {
    const uint8_t *ip = (const uint8_t *)c->Rip;
    /* clzero (0f 01 fc); add rax,0x40 (48 83 c0 40); cmp rax,reg (48|4c 39 /r
     * with mod=3, rm=rax); jb back to the clzero (72 f4). */
    if (!(ip[3] == 0x48 && ip[4] == 0x83 && ip[5] == 0xc0 && ip[6] == 0x40)) return 0;
    if (!((ip[7] == 0x48 || ip[7] == 0x4c) && ip[8] == 0x39 && (ip[9] & 0xc7) == 0xc0)) return 0;
    if (!(ip[10] == 0x72 && (int8_t)ip[11] == -12)) return 0;
    unsigned reg = ((ip[9] >> 3) & 7) | ((ip[7] & 4) << 1);
    if (reg == 0 || reg == 4) return 0; /* cmp rax,rax / rsp: not a loop bound */
    const uint64_t end = (&c->Rax)[reg];
    const uint64_t rax0 = c->Rax;
    uint64_t lines = end > rax0 ? (end - rax0 + 63) / 64 : 1;
    if (lines > CLZERO_MAX_LINES) return 0;
    uint8_t *base = (uint8_t *)(uintptr_t)(rax0 & ~(uint64_t)63);
    if (!writable(base, (size_t)lines * 64)) return 0;
    memset(base, 0, (size_t)lines * 64);
    c->Rax = rax0 + lines * 64;
    c->EFlags = cmp_flags(c->EFlags, c->Rax, end);
    c->Rip += 12;
    return 1;
}

/* MONITORX (arm == 1): remember the line at rax. MWAITX (arm == 0): wait for it
 * to change, bounded. Returns 1 if handled. */
int amd_fast_monitor(CONTEXT *c, int arm) {
    if (arm) {
        const volatile uint64_t *line = (const volatile uint64_t *)(uintptr_t)(c->Rax & ~(uint64_t)63);
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((const void *)line, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
            !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            monitored = line;
            for (int i = 0; i < 8; i++) monitored_line[i] = line[i];
        } else {
            monitored = NULL;
        }
        c->Rip += 3;
        return 1;
    }
    if (!monitored) {
        SwitchToThread();
        c->Rip += 3;
        return 1;
    }
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    const LONGLONG limit = f.QuadPart * AMD_MWAIT_MAX_US / 1000000;
    for (unsigned spin = 0;; spin++) {
        for (int i = 0; i < 8; i++)
            if (monitored[i] != monitored_line[i]) goto changed;
        __builtin_ia32_pause();
        if ((spin & 255) == 255) {
            QueryPerformanceCounter(&t);
            if (t.QuadPart - t0.QuadPart >= limit) break;
            SwitchToThread();
        }
    }
changed:
    monitored = NULL; /* MWAITX consumes the arming, as on hardware */
    c->Rip += 3;
    return 1;
}
