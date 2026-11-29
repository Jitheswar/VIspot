/* d3d12_xs constant-ring traffic probe (MIT OR Apache-2.0), clean-room.
 * Opt-in: VISPOT_RING_PROBE=1. Measurement only; it never writes title memory.
 *
 * The title's constant ring is the prot-0x8404 region carved in 0x141e86440
 * (analysis/rhi-map.md §2): CPU base [0x1475df140] == GPU base [0x1475df138],
 * next region at [0x1475df148]. Its pages are xmem physical-page views, which
 * cannot carry MEM_WRITE_WATCH, so CPU writes are measured by sampling: a
 * snapshot taken at present k is compared with the ring at present k+n.
 * Changed 64-byte lines are a lower bound on bytes written (rewrites of equal
 * values are invisible); changed 64 KiB pages are the write-watch-equivalent
 * upper bound. One window per VISPOT_RING_PROBE_PERIOD_S (default 5) seconds,
 * alternating 1-frame and 30-frame windows (ring advance vs wrap).
 */
#include "vispot_shim.h"
#include <d3d12.h>
#include "d3d12_xs_internal.h"

#define RVA_RING_GPU 0x75df138u
#define RVA_RING_CPU 0x75df140u
#define RVA_RING_NEXT 0x75df148u
#define RVA_REGION_BASE 0x75df188u
#define RVA_REGION_SIZE 0x75df190u
#define RVA_RING_RES 0x75df108u
#define LINE 64u
#define PAGE (64u * 1024u)

static uintptr_t image;

static uint64_t rd64(uint32_t rva) { return *(volatile uint64_t *)(image + rva); }

static int committed(const uint8_t *p, uint64_t len) {
    for (uint64_t o = 0; o < len;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(p + o, &mi, sizeof mi) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return 0;
        o = (uint64_t)((uint8_t *)mi.BaseAddress + mi.RegionSize - p);
    }
    return 1;
}

/* Waits for `n` more presents (bounded: 10 s). */
static int wait_presents(LONG64 from, LONG64 n) {
    for (int i = 0; i < 10000 && d3d12_present_count < from + n; i++) Sleep(1);
    return d3d12_present_count >= from + n;
}

static DWORD WINAPI ring_probe_thread(void *arg) {
    (void)arg;
    char v[16];
    DWORD period = 5;
    if (GetEnvironmentVariableA("VISPOT_RING_PROBE_PERIOD_S", v, sizeof v)) period = (DWORD)atoi(v);
    if (!period) period = 5;
    uint64_t cpu = 0, gpu = 0, next = 0;
    for (int i = 0; i < 3600 && !(cpu = rd64(RVA_RING_CPU)); i++) Sleep(1000);
    gpu = rd64(RVA_RING_GPU);
    next = rd64(RVA_RING_NEXT);
    uint64_t size = next > cpu ? next - cpu : 0;
    vs_log("d3d12_xs: ring probe: ring cpu %#llx gpu %#llx next region %#llx (size %llu KiB), 32-bit region %#llx+%#llx, "
           "ring resource %#llx",
           (unsigned long long)cpu, (unsigned long long)gpu, (unsigned long long)next,
           (unsigned long long)(size >> 10), (unsigned long long)rd64(RVA_REGION_BASE),
           (unsigned long long)rd64(RVA_REGION_SIZE), (unsigned long long)rd64(RVA_RING_RES));
    if (!cpu || !size || size > (256ull << 20) || !wait_presents(d3d12_present_count, 1)) return 0;
    uint8_t *ring = (uint8_t *)(uintptr_t)cpu;
    uint8_t *snap = VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    uint32_t npages = (uint32_t)((size + PAGE - 1) / PAGE);
    uint8_t *page_hit = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, npages);
    if (!snap || !page_hit) return 0;
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);
    for (unsigned w = 0;; w++) {
        Sleep(period * 1000);
        if (!committed(ring, size)) {
            vs_log("d3d12_xs: ring probe: ring not fully committed; stopping");
            return 0;
        }
        LONG64 frames = (w & 1) ? 30 : 1;
        LONG64 p0 = d3d12_present_count;
        if (!wait_presents(p0, 1)) continue; /* start right after a present */
        LARGE_INTEGER a, b, c;
        QueryPerformanceCounter(&a);
        memcpy(snap, ring, (size_t)size);
        QueryPerformanceCounter(&b);
        LONG64 p1 = d3d12_present_count;
        if (!wait_presents(p1, frames)) continue;
        LONG64 p2 = d3d12_present_count;
        memset(page_hit, 0, npages);
        uint64_t lines = 0, lo = UINT64_MAX, hi = 0;
        for (uint64_t o = 0; o < size; o += LINE) {
            if (!memcmp(ring + o, snap + o, LINE)) continue;
            lines++;
            page_hit[o / PAGE] = 1;
            if (o < lo) lo = o;
            hi = o + LINE;
        }
        QueryPerformanceCounter(&c);
        uint32_t pages = 0, runs = 0;
        for (uint32_t k = 0; k < npages; k++) {
            pages += page_hit[k];
            runs += page_hit[k] && (!k || !page_hit[k - 1]);
        }
        double nf = (double)(p2 - p1);
        vs_log("d3d12_xs: ring probe: %lld-frame window (presents %lld..%lld): changed %llu KiB in 64 B lines "
               "(%.1f KiB/frame), %u of %u 64 KiB pages (%.0f KiB/frame upper bound) in %u runs, span %#llx..%#llx; "
               "snapshot %.2f ms, compare %.2f ms",
               (long long)(p2 - p1), (long long)p1, (long long)p2, (unsigned long long)(lines * LINE >> 10),
               nf > 0 ? (double)(lines * LINE) / 1024.0 / nf : 0.0, pages, npages,
               nf > 0 ? (double)pages * 64.0 / nf : 0.0, runs, (unsigned long long)(lines ? lo : 0),
               (unsigned long long)hi, (double)(b.QuadPart - a.QuadPart) * 1e3 / (double)qf.QuadPart,
               (double)(c.QuadPart - b.QuadPart) * 1e3 / (double)qf.QuadPart);
    }
    return 0;
}

__attribute__((constructor)) static void ring_probe_install(void) {
    char v[4];
    DWORD n = GetEnvironmentVariableA("VISPOT_RING_PROBE", v, sizeof v);
    if (!(n == 1 && v[0] == '1')) return;
    image = (uintptr_t)GetModuleHandleA(NULL);
    HANDLE t = CreateThread(NULL, 0, ring_probe_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    vs_log("d3d12_xs: ring probe armed (VISPOT_RING_PROBE=1)");
}
