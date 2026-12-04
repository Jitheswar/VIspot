/* d3d12_xs: Xbox WaitOnMemory across queues (MIT OR Apache-2.0).
 *
 * From story frame ~6,450 the title orders passes on different queues with
 * progress counters: one queue's list writes Write64BitValueBottomOfPipeX(va,
 * frame) (list slot 72, flags 0) and another queue's list waits
 * WaitOnMemory64X(va >= frame) (slot 74). It often submits the waiting list
 * first. d3d12_xs used to check the wait on the CPU at submit and release it
 * after 100 ms, so the consumer ran before its producer (analysis/story-
 * loading.md 12.22). The wait now becomes a backend queue Wait on a fence the
 * producer's submission signals. Cases:
 *
 *   cross-queue  consumer list (wait A >= 5, then write B = 1) submitted on
 *                queue 2 before the producer list (write A = 5) is submitted
 *                on queue 1. 300 ms later B must still be 0; after the
 *                producer runs, B = 1.
 *   same-batch   one ExecuteCommandLists [write A2 = 7, wait A2 >= 7, write
 *                B2 = 1] on one queue: the producer is earlier in the batch, so
 *                queue order satisfies the wait and nothing deadlocks.
 *   met          a wait whose value is already in memory does not block.
 *   handshake    queue 2 runs [write B = 1, wait A >= 1, write D = 1], queue 1
 *                [wait B >= 1, write A = 1]. On the console the waits sit
 *                mid-list; a wait placed before queue 2's whole list would
 *                deadlock both queues (run int1b, 12.23). Both must drain in
 *                well under the guard's release time.
 *   guard        a wait whose producer list is recorded but never submitted
 *                is released by the CPU guard (VISPOT_MEMWAIT_GPU_MS, 2 s)
 *                instead of blocking its queue forever.
 *
 * A and B are plain CPU memory, so the writes land when their lists complete
 * (fence.c cpuw_*), as for the title's CPU-polled progress words. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include "vs_xbox_list.h"
#include <stdint.h>
#include <stdio.h>

#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } while (0)
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) FAILF("%s -> %#lx (line %d)", #x, (unsigned long)hr_, __LINE__); } while (0)

typedef HRESULT(WINAPI *PFN_XboxCreate)(void *, const void *, REFIID, void **);
/* Xbox list slots (GDKX table): 72 Write64BitValueBottomOfPipeX, 74 WaitOnMemory64X. */
typedef void(WINAPI *PFN_Write32)(void *, uint64_t, UINT, UINT, UINT);
typedef void(WINAPI *PFN_Write64)(void *, uint64_t, uint64_t, UINT, UINT);
typedef void(WINAPI *PFN_Wait64)(void *, uint64_t, UINT, uint64_t, UINT);
typedef HRESULT(WINAPI *PFN_Signal)(void *, ID3D12Fence *, UINT64);

static ID3D12Device *dev;
static ID3D12Fence *fence;
static UINT64 fence_value;

static void write64(ID3D12GraphicsCommandList *l, volatile uint64_t *va, uint64_t v) {
    ((PFN_Write64)(*(void ***)l)[72])(l, (uint64_t)(uintptr_t)va, v, 0, 0);
}
static void wait64(ID3D12GraphicsCommandList *l, volatile uint64_t *va, uint64_t ref) {
    ((PFN_Wait64)(*(void ***)l)[74])(l, (uint64_t)(uintptr_t)va, 7 /* >= */, ref, 1);
}

static int new_list(ID3D12CommandAllocator **a, ID3D12GraphicsCommandList **l) {
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)a));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, *a, NULL,
                                         &IID_ID3D12GraphicsCommandList, (void **)l));
    return 0;
}

/* Signal the queue and wait (bounded) until everything before it ran. */
static int drain(ID3D12CommandQueue *q, DWORD ms) {
    CHECK(((PFN_Signal)vs_xq_fn(q, 14))(q, fence, ++fence_value));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, ev));
    DWORD w = WaitForSingleObject(ev, ms);
    CloseHandle(ev);
    if (w != WAIT_OBJECT_0) FAILF("queue did not drain in %lu ms", (unsigned long)ms);
    return 0;
}

/* The CPU-memory writes land on a watcher thread shortly after completion. */
static int settle(volatile uint64_t *va, uint64_t want) {
    for (int i = 0; i < 200 && *va != want; i++) Sleep(10);
    return *va == want;
}

int main(void) {
    vs_xbox_list = 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE x = LoadLibraryA("d3d12_xs.dll");
    PFN_XboxCreate create = x ? (PFN_XboxCreate)(void *)GetProcAddress(x, "D3D12XboxCreateDevice") : NULL;
    if (!create) FAILF("load d3d12_xs");
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue *q1 = NULL, *q2 = NULL;
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q1));
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q2));
    volatile uint64_t *mem = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) FAILF("VirtualAlloc");
    volatile uint64_t *a = &mem[0], *b = &mem[8], *a2 = &mem[16], *b2 = &mem[24], *b3 = &mem[32];
    volatile uint64_t *ha = &mem[40], *hb = &mem[48], *hd = &mem[56], *ga = &mem[64], *gb = &mem[72];

    /* cross-queue: the producer is recorded first and submitted last. */
    ID3D12CommandAllocator *pa, *ca;
    ID3D12GraphicsCommandList *p, *c;
    if (new_list(&pa, &p) || new_list(&ca, &c)) return 1;
    write64(p, a, 5);
    CHECK(ID3D12GraphicsCommandList_Close(p));
    wait64(c, a, 5);
    write64(c, b, 1);
    CHECK(ID3D12GraphicsCommandList_Close(c));
    ID3D12CommandQueue_ExecuteCommandLists(q2, 1, (ID3D12CommandList **)&c);
    Sleep(300); /* 3x the old CPU-side timeout */
    uint64_t early = *b;
    if (early) FAILF("cross-queue: consumer ran before its producer was submitted (B = %llu)", (unsigned long long)early);
    ID3D12CommandQueue_ExecuteCommandLists(q1, 1, (ID3D12CommandList **)&p);
    if (drain(q1, 10000) || drain(q2, 10000)) return 1;
    if (!settle(a, 5) || !settle(b, 1))
        FAILF("cross-queue: A = %llu, B = %llu after both queues drained", (unsigned long long)*a, (unsigned long long)*b);
    printf("ok   cross-queue  consumer held until the producer ran (A = 5, B = 1)\n");

    /* same-batch: producer earlier in the same ExecuteCommandLists. */
    ID3D12CommandAllocator *p2a, *c2a;
    ID3D12GraphicsCommandList *p2, *c2;
    if (new_list(&p2a, &p2) || new_list(&c2a, &c2)) return 1;
    write64(p2, a2, 7);
    CHECK(ID3D12GraphicsCommandList_Close(p2));
    wait64(c2, a2, 7);
    write64(c2, b2, 1);
    CHECK(ID3D12GraphicsCommandList_Close(c2));
    ID3D12CommandList *batch[2] = {(ID3D12CommandList *)p2, (ID3D12CommandList *)c2};
    ID3D12CommandQueue_ExecuteCommandLists(q1, 2, batch);
    if (drain(q1, 10000)) return 1;
    if (!settle(a2, 7) || !settle(b2, 1)) FAILF("same-batch: A2 = %llu, B2 = %llu", (unsigned long long)*a2, (unsigned long long)*b2);
    printf("ok   same-batch   no deadlock (A2 = 7, B2 = 1)\n");

    /* met: A is already 5. */
    CHECK(ID3D12CommandAllocator_Reset(ca));
    CHECK(ID3D12GraphicsCommandList_Reset(c, ca, NULL));
    wait64(c, a, 5);
    write64(c, b3, 1);
    CHECK(ID3D12GraphicsCommandList_Close(c));
    ID3D12CommandQueue_ExecuteCommandLists(q2, 1, (ID3D12CommandList **)&c);
    if (drain(q2, 10000)) return 1;
    if (!settle(b3, 1)) FAILF("met: B3 = %llu", (unsigned long long)*b3);
    printf("ok   met          wait already satisfied (B3 = 1)\n");

    /* handshake: each queue waits for a value the other writes earlier in its list. */
    ID3D12CommandAllocator *hca, *hpa;
    ID3D12GraphicsCommandList *hc, *hp;
    if (new_list(&hca, &hc) || new_list(&hpa, &hp)) return 1;
    write64(hc, hb, 1);
    wait64(hc, ha, 1);
    write64(hc, hd, 1);
    CHECK(ID3D12GraphicsCommandList_Close(hc));
    wait64(hp, hb, 1);
    write64(hp, ha, 1);
    CHECK(ID3D12GraphicsCommandList_Close(hp));
    ULONGLONG t0 = GetTickCount64();
    ID3D12CommandQueue_ExecuteCommandLists(q2, 1, (ID3D12CommandList **)&hc);
    ID3D12CommandQueue_ExecuteCommandLists(q1, 1, (ID3D12CommandList **)&hp);
    if (drain(q1, 10000) || drain(q2, 10000)) return 1;
    ULONGLONG hms = GetTickCount64() - t0;
    if (!settle(ha, 1) || !settle(hb, 1) || !settle(hd, 1))
        FAILF("handshake: A = %llu, B = %llu, D = %llu", (unsigned long long)*ha, (unsigned long long)*hb,
              (unsigned long long)*hd);
    if (hms > 1500) FAILF("handshake: queues deadlocked until the guard released them (%llu ms)", hms);
    printf("ok   handshake    both queues drained in %llu ms (no deadlock)\n", hms);

    /* guard: the producer is recorded and never submitted. */
    ID3D12CommandAllocator *gpa, *gca;
    ID3D12GraphicsCommandList *gp, *gc;
    if (new_list(&gpa, &gp) || new_list(&gca, &gc)) return 1;
    write64(gp, ga, 9);
    CHECK(ID3D12GraphicsCommandList_Close(gp));
    wait64(gc, ga, 9);
    write64(gc, gb, 1);
    CHECK(ID3D12GraphicsCommandList_Close(gc));
    t0 = GetTickCount64();
    ID3D12CommandQueue_ExecuteCommandLists(q2, 1, (ID3D12CommandList **)&gc);
    if (drain(q2, 10000)) return 1;
    ULONGLONG gms = GetTickCount64() - t0;
    if (!settle(gb, 1)) FAILF("guard: B = %llu", (unsigned long long)*gb);
    if (gms < 1000) FAILF("guard: consumer ran after %llu ms without its producer (expected a GPU wait)", gms);
    printf("ok   guard        unsubmitted producer: wait released after %llu ms\n", gms);
    /* A recorded 32-bit store must not create a backend fence for a 64-bit wait.
     * The unresolved wait takes the existing CPU fallback, not the GPU guard. */
    ID3D12CommandAllocator *mpa, *mca;
    ID3D12GraphicsCommandList *mp, *mc;
    if (new_list(&mpa, &mp) || new_list(&mca, &mc)) return 1;
    volatile uint64_t *ma = &mem[80], *mb = &mem[88];
    ((PFN_Write32)(*(void ***)mp)[71])(mp, (uint64_t)(uintptr_t)ma, 9, 0, 0);
    CHECK(ID3D12GraphicsCommandList_Close(mp));
    wait64(mc, ma, 9);
    write64(mc, mb, 1);
    CHECK(ID3D12GraphicsCommandList_Close(mc));
    t0 = GetTickCount64();
    ID3D12CommandQueue_ExecuteCommandLists(q2, 1, (ID3D12CommandList **)&mc);
    if (drain(q2, 10000)) return 1;
    ULONGLONG mms = GetTickCount64() - t0;
    if (mms >= 1500 || !settle(mb, 1))
        FAILF("mixed width wait did not use the CPU fallback (%llu ms)", mms);
    printf("ok   mixed width  unmatched writer uses CPU fallback (%llu ms)\n", mms);
    printf("PASS d3d12 memory wait: WaitOnMemory orders a list after another queue's producer\n");
    return 0;
}
