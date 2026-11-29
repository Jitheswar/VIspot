/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Record-only probe on the title's GPU memory allocator (analysis/rhi-map.md
 * §0.1, hook candidate 1). VISPOT_ALLOC_PROBE=1 turns it on; off by default.
 *
 * The allocator (title RVA 0x2474690) takes four register arguments: flags
 * (bit 0 rounds the size to 128), heap kind (low byte: 0/1 garlic heap 2,
 * 2/3 onion heap 0), size and alignment, and returns the CPU address or 0.
 * It has exactly three callers: the buffer creator (call at +0x6dce2) and
 * the texture creator (+0x193df37, +0x193e243).
 *
 * Only those three `call rel32` instructions are redirected, in memory (the
 * game files are never touched), through a jump stub placed within 2 GiB of
 * the image, to a wrapper that calls the original unchanged and records
 * (caller, kind, flags, size, alignment, result). Every patched byte is
 * checked first; any mismatch leaves the title untouched. Installed from the
 * DLL's constructor, before the title's entry point runs, so no title thread
 * can be inside a patched call. Cost: one indirect jump per allocation, and
 * allocations happen only when resources are created. */
#include "vispot_shim.h"
#include <stdint.h>
#include <string.h>

#define ALLOC_RVA 0x2474690u
static const uint8_t alloc_prologue[] = {0x4d, 0x85, 0xc0, 0x74, 0x2d, 0xf6, 0xc1, 0x01};

static const struct { uint32_t rva; const char *who; } sites[] = {
    {0x006dce2u, "buffer"},
    {0x193df37u, "texture"},
    {0x193e243u, "texture2"},
};
#define NSITES (sizeof sites / sizeof sites[0])

typedef void *(*alloc_fn)(uint64_t flags, uint64_t kind, uint64_t size, uint64_t align);
static alloc_fn real_alloc;
static uintptr_t image;

/* Per (site, kind) totals. */
static volatile LONG64 calls[NSITES][4], bytes[NSITES][4], failures[NSITES];

static int site_of(uintptr_t ret) {
    for (unsigned i = 0; i < NSITES; i++)
        if (ret == image + sites[i].rva + 5) return (int)i;
    return -1;
}

static void summary(const char *why) {
    for (unsigned s = 0; s < NSITES; s++) {
        LONG64 n = calls[s][0] + calls[s][1] + calls[s][2] + calls[s][3];
        if (!n) continue;
        vs_log("d3d12_xs: alloc probe (%s) %s: kind0 %lld/%lld MiB, kind1 %lld/%lld MiB, kind2 %lld/%lld MiB, "
               "kind3 %lld/%lld MiB, failures %lld", why, sites[s].who,
               calls[s][0], bytes[s][0] >> 20, calls[s][1], bytes[s][1] >> 20, calls[s][2], bytes[s][2] >> 20,
               calls[s][3], bytes[s][3] >> 20, failures[s]);
    }
}

static void *probe_alloc(uint64_t flags, uint64_t kind, uint64_t size, uint64_t align) {
    void *ret = real_alloc(flags, kind, size, align);
    int s = site_of((uintptr_t)__builtin_return_address(0));
    unsigned k = (unsigned)(kind & 0xff) & 3;
    if (s < 0) return ret;
    LONG64 n = InterlockedIncrement64(&calls[s][k]);
    InterlockedAdd64(&bytes[s][k], (LONG64)size);
    if (!ret) InterlockedIncrement64(&failures[s]);
    static volatile LONG total;
    LONG t = InterlockedIncrement(&total);
    if (t <= 64 || !ret)
        vs_log("d3d12_xs: alloc probe %s kind=%u flags=%#llx size=%#llx align=%#llx -> %p", sites[s].who,
               (unsigned)(kind & 0xff), (unsigned long long)(flags & 0xff), (unsigned long long)size,
               (unsigned long long)align, ret);
    if ((n & (n - 1)) == 0 && n >= 1024) summary("running");
    return ret;
}

/* A page within +-2 GiB of the image holding `jmp [rip+0]; .quad target`. */
static void *near_stub(void *target) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t step = 1; step < 0x7000; step++) {
        for (int dir = -1; dir <= 1; dir += 2) {
            uintptr_t a = (image & ~(gran - 1)) + (uintptr_t)((intptr_t)dir * (intptr_t)(step * gran));
            uint8_t *p = VirtualAlloc((void *)a, si.dwPageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!p) continue;
            intptr_t dist = (intptr_t)p - (intptr_t)image;
            if (dist < -0x70000000LL || dist > 0x70000000LL) { VirtualFree(p, 0, MEM_RELEASE); continue; }
            static const uint8_t jmp[] = {0xff, 0x25, 0, 0, 0, 0};
            memcpy(p, jmp, sizeof jmp);
            memcpy(p + sizeof jmp, &target, sizeof target);
            DWORD old;
            VirtualProtect(p, si.dwPageSize, PAGE_EXECUTE_READ, &old);
            FlushInstructionCache(GetCurrentProcess(), p, 16);
            return p;
        }
    }
    return NULL;
}

__attribute__((constructor)) static void alloc_probe_install(void) {
    char v[4];
    DWORD n = GetEnvironmentVariableA("VISPOT_ALLOC_PROBE", v, sizeof v);
    if (!(n == 1 && v[0] == '1')) return;
    image = (uintptr_t)GetModuleHandleA(NULL);
    uint8_t *target = (uint8_t *)(image + ALLOC_RVA);
    if (memcmp(target, alloc_prologue, sizeof alloc_prologue)) {
        vs_log("d3d12_xs: alloc probe: allocator bytes differ at %p; not installed", (void *)target);
        return;
    }
    for (unsigned i = 0; i < NSITES; i++) {
        uint8_t *c = (uint8_t *)(image + sites[i].rva);
        int32_t rel;
        memcpy(&rel, c + 1, 4);
        if (c[0] != 0xe8 || c + 5 + rel != target) {
            vs_log("d3d12_xs: alloc probe: call site %s at %p differs; not installed", sites[i].who, (void *)c);
            return;
        }
    }
    void *stub = near_stub((void *)probe_alloc);
    if (!stub) { vs_log("d3d12_xs: alloc probe: no stub page within 2 GiB; not installed"); return; }
    real_alloc = (alloc_fn)target;
    for (unsigned i = 0; i < NSITES; i++) {
        uint8_t *c = (uint8_t *)(image + sites[i].rva);
        int32_t rel = (int32_t)((intptr_t)stub - (intptr_t)(c + 5));
        DWORD old;
        VirtualProtect(c + 1, 4, PAGE_EXECUTE_READWRITE, &old);
        memcpy(c + 1, &rel, 4);
        VirtualProtect(c + 1, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), c, 5);
    }
    vs_log("d3d12_xs: alloc probe installed on %u call sites of the title GPU allocator", (unsigned)NSITES);
}

__attribute__((destructor)) static void alloc_probe_report(void) {
    if (real_alloc) summary("exit");
}
