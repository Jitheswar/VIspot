/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Xbox ID3D12Fence: desktop slots 0..11 plus slot 12 `UINT64 *GetCompletedValueAddress()`.
 * The title spins on that CPU-visible value (MONITORX/MWAITX between reads; -1 =
 * device removed). Each wrapped fence owns a value that a watcher thread keeps
 * equal to the backend fence's completed value, driven by SetEventOnCompletion. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdlib.h>
#include "vispot_shim.h"
#include "vs_xobj.h"
#include "d3d12_xs_internal.h"
#include "vkexec.h"

#define MAX_FENCES 1024
#define WAIT_BATCH (MAXIMUM_WAIT_OBJECTS - 1)

typedef struct {
    ID3D12Fence *real;
    volatile UINT64 *value; /* title-visible completed value */
    HANDLE event;
    UINT64 armed;          /* value the event is armed for */
} fence_ent;

static fence_ent fences[MAX_FENCES];
static volatile LONG nfences;
static SRWLOCK fence_lock = SRWLOCK_INIT;
static HANDLE wake;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static char fence_tag;

static void refresh(fence_ent *f) {
    if (!f->real) return; /* slot reserved, not yet published */
    UINT64 v = ID3D12Fence_GetCompletedValue(f->real);
    *f->value = v; /* UINT64_MAX on device removal, matching the Xbox convention */
    if (v != UINT64_MAX && f->armed != v + 1) {
        f->armed = v + 1;
        ID3D12Fence_SetEventOnCompletion(f->real, v + 1, f->event);
    }
}

static void drain_writes(HANDLE *h, DWORD *k);
static DWORD WINAPI watcher(void *arg) {
    (void)arg;
    HANDLE h[MAXIMUM_WAIT_OBJECTS];
    for (;;) {
        AcquireSRWLockExclusive(&fence_lock);
        LONG n = nfences;
        for (LONG i = 0; i < n; i++) refresh(&fences[i]);
        ReleaseSRWLockExclusive(&fence_lock);
        DWORD k = 0;
        h[k++] = wake;
        drain_writes(h, &k);
        vkx_reap_pipelines();
        AcquireSRWLockShared(&fence_lock);
        for (LONG i = 0; i < n && k < MAXIMUM_WAIT_OBJECTS; i++)
            if (fences[i].real) h[k++] = fences[i].event;
        ReleaseSRWLockShared(&fence_lock);
        /* More fences than one wait can hold: poll the rest every millisecond. */
        WaitForMultipleObjects(k, h, FALSE, n > WAIT_BATCH ? 1 : 100);
    }
    return 0;
}

static BOOL CALLBACK start(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, watcher, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
    return TRUE;
}

static UINT64 *WINAPI fence_completed_value_address(void *obj) {
    fence_ent *f = (fence_ent *)(uintptr_t)vs_meta(obj)->flags;
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 6)
        vs_log("d3d12_xs: fence %p GetCompletedValueAddress -> %p (value %llu) caller=%p", obj, (void *)f->value,
               (unsigned long long)*f->value, __builtin_return_address(0));
    return (UINT64 *)f->value;
}
static ULONG WINAPI fence_addref(void *obj) {
    return (ULONG)InterlockedIncrement(&vs_meta(obj)->refs);
}

static HRESULT WINAPI fence_qi(void *obj, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D12Object) ||
        IsEqualGUID(iid, &IID_ID3D12DeviceChild) || IsEqualGUID(iid, &IID_ID3D12Pageable) ||
        IsEqualGUID(iid, &IID_ID3D12Fence)) {
        *out = obj;
        fence_addref(obj);
        return S_OK;
    }
    return ID3D12Fence_QueryInterface((ID3D12Fence *)vs_real(obj), iid, out);
}

/* The wrapper owns one backend reference. Remove it from the watcher before
 * dropping that reference, independently of vkd3d's internal references. The
 * event stays valid because the watcher or backend may still be using it. */
static ULONG WINAPI fence_release(void *obj) {
    vs_xmeta *m = vs_meta(obj);
    LONG refs = InterlockedDecrement(&m->refs);
    if (refs) return (ULONG)refs;
    fence_ent *f = (fence_ent *)(uintptr_t)m->flags;
    AcquireSRWLockExclusive(&fence_lock);
    ID3D12Fence *real = f->real;
    f->real = NULL;
    ReleaseSRWLockExclusive(&fence_lock);
    SetEvent(wake);
    ID3D12Fence_Release(real);
    VirtualFree((void *)f->value, 0, MEM_RELEASE);
    vs_xobj_free(m);
    return 0;
}

/* CPU Signal (slot 10): publish immediately. */
static HRESULT WINAPI fence_signal(void *obj, UINT64 v) {
    fence_ent *f = (fence_ent *)(uintptr_t)vs_meta(obj)->flags;
    HRESULT hr = ID3D12Fence_Signal(f->real, v);
    if (SUCCEEDED(hr)) { *f->value = ID3D12Fence_GetCompletedValue(f->real); SetEvent(wake); }
    return hr;
}

int fence_is_x(void *obj) {
    if (!obj) return 0;
    vs_xmeta *m = vs_meta(obj);
    return *(void ***)obj == m->slots && m->user == (void *)&fence_tag;
}
void *fence_unwrap(void *obj) { return fence_is_x(obj) ? vs_real(obj) : obj; }

void *fence_wrap(void *real) {
    InitOnceExecuteOnce(&once, start, NULL, NULL);
    LONG i = InterlockedIncrement(&nfences) - 1;
    if (i >= MAX_FENCES) {
        InterlockedDecrement(&nfences);
        vs_log("d3d12_xs: more than %d fences; returning an unwrapped fence", MAX_FENCES);
        return real;
    }
    void *x = vs_xobj_new("d3d12_xs.dll", "ID3D12FenceX", real, 12, 0x1000);
    if (!x) { InterlockedDecrement(&nfences); return real; }
    fence_ent *f = &fences[i];
    f->value = VirtualAlloc(NULL, sizeof(UINT64), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    f->event = CreateEventA(NULL, FALSE, FALSE, NULL);
    f->armed = 0;
    *f->value = ID3D12Fence_GetCompletedValue((ID3D12Fence *)real);
    AcquireSRWLockExclusive(&fence_lock);
    f->real = real; /* published last: the watcher reads entries < nfences */
    ReleaseSRWLockExclusive(&fence_lock);
    vs_xmeta *m = vs_meta(x);
    m->user = (void *)&fence_tag;
    m->flags = (uint64_t)(uintptr_t)f;
    m->slots[0] = (void *)fence_qi;
    m->slots[1] = (void *)fence_addref;
    m->slots[2] = (void *)fence_release;
    m->slots[10] = (void *)fence_signal;
    m->slots[12] = (void *)fence_completed_value_address;
    SetEvent(wake);
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) == 1) vs_log("d3d12_xs: Xbox fences wrapped (slot 12 completed-value address)");
    return x;
}

/* ---- GPU-ordered writes to CPU memory -------------------------------------
 * Xbox lists write 32/64-bit values (frame markers, timestamps, completion
 * words) to memory the CPU polls. When the destination is not GPU-visible to
 * the backend, the write is recorded per list and applied by the watcher once
 * the queue's internal fence shows the submission completed. */
#define MAX_LISTS 1024
#define WRITES_PER_LIST 64
#define MAX_PENDING 8192
#define MAX_QUEUES 16

typedef struct { uint64_t va, value; int size; } cpu_write;
typedef struct { void *list; UINT n; cpu_write w[WRITES_PER_LIST]; } list_writes;
typedef struct { ID3D12CommandQueue *q; ID3D12Fence *f; HANDLE ev; UINT64 seq; } queue_ent;
typedef struct { queue_ent *q; UINT64 at; cpu_write w; } pending_write;

static SRWLOCK wlock = SRWLOCK_INIT;
static list_writes lw[MAX_LISTS];
static unsigned nlw;
static queue_ent queues[MAX_QUEUES];
static volatile LONG nqueues;
static pending_write pend[MAX_PENDING];
static unsigned npend;

/* VISPOT_CPUW_MASK (diagnostic): bit 0 = 32-bit writes, bit 1 = 64-bit writes
 * (timestamps, size 8), bit 2 = 64-bit value writes (size 16 tag, stored as 8
 * bytes); default 7 = all. A cleared bit drops those writes. */
static int cpuw_mask = -1;
static void apply(const cpu_write *w) {
    if (cpuw_mask < 0) {
        char v[8];
        cpuw_mask = GetEnvironmentVariableA("VISPOT_CPUW_MASK", v, sizeof v) ? atoi(v) : 7;
    }
    if (!(cpuw_mask & (w->size == 16 ? 4 : w->size == 8 ? 2 : 1))) return;
    MEMORY_BASIC_INFORMATION mbi;
    if (!w->va || !VirtualQuery((void *)(uintptr_t)w->va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return;
    if (w->size >= 8) *(volatile uint64_t *)(uintptr_t)w->va = w->value;
    else *(volatile uint32_t *)(uintptr_t)w->va = (uint32_t)w->value;
}

static list_writes *list_slot(void *list, int create) {
    for (unsigned i = 0; i < nlw; i++) if (lw[i].list == list) return &lw[i];
    if (!create || nlw >= MAX_LISTS) return NULL;
    lw[nlw] = (list_writes){.list = list};
    return &lw[nlw++];
}

void cpuw_record(void *list, uint64_t va, uint64_t value, int size) {
    cpu_write w = {va, value, size};
    AcquireSRWLockExclusive(&wlock);
    list_writes *l = list_slot(list, 1);
    int ok = l && l->n < WRITES_PER_LIST;
    if (ok) l->w[l->n++] = w;
    ReleaseSRWLockExclusive(&wlock);
    if (!ok) apply(&w); /* overflow: best effort, immediately */
}

/* ---- Xbox list waits on memory (slots 73/74) ------------------------------
 * WaitOnMemory32/64(va, comparison, reference): the queue does not run later
 * work in the list until *va <comparison> reference holds (D3D12 comparison
 * codes: 1 never, 2 <, 3 ==, 4 <=, 5 >, 6 !=, 7 >=, 8 always). Recorded per
 * list and applied before the submission reaches the backend (stricter than
 * mid-list, never weaker).
 *
 * Cross-queue progress counters become GPU waits. From story frame ~6,450 the
 * title signals passes with Write64BitValueBottomOfPipeX(va, frame) on one
 * queue and makes another queue's list WaitOnMemory64X(va >= frame), often
 * submitting the waiting list first (ih5: value 0 at the wait, the producer
 * recorded but not yet submitted). A CPU check at submit can never see that
 * value, and releasing it after a timeout ran the consumer before its producer
 * (analysis/story-loading.md 12.22). Each address a list writes a value to
 * gets a backend fence: after a submission, the fence is signalled with every
 * new higher value its lists wrote (queue order puts the Signal after them),
 * and an unmet >= / > wait on such an address becomes ID3D12CommandQueue::Wait
 * on it (wait-before-signal stalls only that queue). Waits whose value no
 * signal covers and no unsubmitted list writes, other comparisons and waits a
 * list in the same batch satisfies
 * keep the CPU check, bounded by VISPOT_MEMWAIT_MS (default 100) so a value
 * produced later in the same submission cannot deadlock the title. */
#define WAITS_PER_LIST 32
typedef struct { uint64_t va, ref; int size, cmp; UINT sigs_before; } mem_wait; /* sigs_before: list writes recorded before it */
typedef struct { void *list; UINT n; mem_wait w[WAITS_PER_LIST]; } list_waits;
static list_waits lwait[MAX_LISTS];
static unsigned nlwait;
static SRWLOCK waitlock = SRWLOCK_INIT;

static list_waits *wait_slot(void *list, int create) {
    for (unsigned i = 0; i < nlwait; i++) if (lwait[i].list == list) return &lwait[i];
    if (!create || nlwait >= MAX_LISTS) return NULL;
    lwait[nlwait] = (list_waits){.list = list};
    return &lwait[nlwait++];
}

static UINT sigs_recorded(void *list);
void memwait_record(void *list, uint64_t va, int cmp, uint64_t ref, int size) {
    AcquireSRWLockExclusive(&waitlock);
    list_waits *l = wait_slot(list, 1);
    if (l && l->n < WAITS_PER_LIST) l->w[l->n++] = (mem_wait){va, ref, size, cmp, sigs_recorded(list)};
    ReleaseSRWLockExclusive(&waitlock);
}

/* Values the list writes with Write32/64BitValueBottomOfPipeX (flags 0). */
#define SIGS_PER_LIST 64
#define MAX_SIG_ADDRS 512
typedef struct { uint64_t va, value; unsigned size; } mem_sig;
typedef struct { void *list; UINT n; mem_sig s[SIGS_PER_LIST]; } list_sigs;
typedef struct {
    uint64_t va;
    unsigned size;
    ID3D12Fence *f;      /* backend fence; its value is the highest value signalled */
    uint64_t signalled;  /* highest value signalled by the queue or the guard */
    uint64_t producer_value; /* highest value successfully queued by a producer */
} sig_addr;
static list_sigs lsig[MAX_LISTS];
static unsigned nlsig;
static sig_addr saddr[MAX_SIG_ADDRS];
static unsigned nsaddr;

static list_sigs *sig_slot(void *list, int create) {
    for (unsigned i = 0; i < nlsig; i++) if (lsig[i].list == list) return &lsig[i];
    if (!create || nlsig >= MAX_LISTS) return NULL;
    lsig[nlsig] = (list_sigs){.list = list};
    return &lsig[nlsig++];
}
static UINT sigs_recorded(void *list) {
    list_sigs *l = sig_slot(list, 0);
    return l ? l->n : 0;
}
static sig_addr *addr_slot(uint64_t va, unsigned size, int create) {
    for (unsigned i = 0; i < nsaddr; i++)
        if (saddr[i].va == va && saddr[i].size == size) return &saddr[i];
    if (!create || nsaddr >= MAX_SIG_ADDRS) return NULL;
    saddr[nsaddr] = (sig_addr){.va = va, .size = size};
    return &saddr[nsaddr++];
}

void memsig_record(void *list, uint64_t va, uint64_t value, unsigned size) {
    AcquireSRWLockExclusive(&waitlock);
    list_sigs *l = sig_slot(list, 1);
    if (l && l->n < SIGS_PER_LIST) l->s[l->n++] = (mem_sig){va, value, size};
    addr_slot(va, size, 1);
    ReleaseSRWLockExclusive(&waitlock);
}

/* Caller holds waitlock. The fence is created on first use, on `q`'s device. */
static ID3D12Fence *addr_fence(sig_addr *a, ID3D12CommandQueue *q) {
    if (a->f) return a->f;
    ID3D12Device *dev = NULL;
    if (FAILED(ID3D12CommandQueue_GetDevice(q, &IID_ID3D12Device, (void **)&dev))) return NULL;
    if (FAILED(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&a->f))) a->f = NULL;
    ID3D12Device_Release(dev);
    return a->f;
}

/* A list in this batch writes a value that satisfies the wait: queue order
 * already provides it (and a GPU wait before the batch would deadlock). */
static int batch_writes(UINT n, void *const *lists, uint64_t va, unsigned size, uint64_t need) {
    for (UINT i = 0; i < n; i++) {
        list_sigs *l = sig_slot(lists[i], 0);
        for (UINT k = 0; l && k < l->n; k++)
            if (l->s[k].va == va && l->s[k].size == size && l->s[k].value >= need) return 1;
    }
    return 0;
}

/* A recorded list not yet submitted (nor Reset) writes a value >= need to va. */
static int pending_writes(uint64_t va, unsigned size, uint64_t need) {
    for (unsigned i = 0; i < nlsig; i++)
        for (UINT k = 0; k < lsig[i].n; k++)
            if (lsig[i].s[k].va == va && lsig[i].s[k].size == size && lsig[i].s[k].value >= need) return 1;
    return 0;
}

/* Outstanding GPU waits, released from the CPU if their value never comes
 * (memwait_guard). */
#define MAX_GPU_WAITS 256
typedef struct {
    sig_addr *a;
    uint64_t need;
    ULONGLONG t0;
    BOOL producer_queued_at_start;
} gpu_waiting;
static gpu_waiting gwait[MAX_GPU_WAITS];
static unsigned ngwait;
static void memwait_guard_start(void);

/* Queue a GPU wait for `w` (list `i` of the batch) on backend queue `q` when a
 * recorded list write produces its value: one already signalled, or one a
 * recorded list that is not yet submitted writes (a list Reset unsubmitted
 * drops its writes, so no wait is left on a value nothing will signal).
 *
 * The wait goes before the whole batch, but on the console it blocks only the
 * commands after it. A value this batch writes before the wait (earlier lists,
 * or earlier in the same list) can be what the producer side waits for: run
 * int1b deadlocked five queues that way at ref 0x1965 (analysis 12.23). Such
 * waits keep the CPU check. 0 = not applicable (CPU check). Caller holds
 * waitlock. */
static int gpu_wait(ID3D12CommandQueue *q, UINT i, UINT n, void *const *lists, const mem_wait *w) {
    if (!q || (w->cmp != 7 && w->cmp != 5) || w->sigs_before) return 0;
    for (UINT j = 0; j < i; j++)
        if (sigs_recorded(lists[j])) return 0;
    uint64_t ref = w->size == 8 ? w->ref : (uint32_t)w->ref;
    uint64_t need = w->cmp == 7 ? ref : ref + 1;
    if (need < ref || (w->size == 4 && need > UINT32_MAX)) return 0;
    sig_addr *a = addr_slot(w->va, w->size, 0);
    if (!a || batch_writes(n, lists, w->va, w->size, need)) return 0;
    BOOL producer_queued = a->signalled >= need;
    if (!producer_queued && !pending_writes(w->va, w->size, need)) return 0;
    ID3D12Fence *f = addr_fence(a, q);
    if (!f || ngwait >= MAX_GPU_WAITS) return 0;
    HRESULT hr = ID3D12CommandQueue_Wait(q, f, need);
    if (FAILED(hr)) {
        vs_log("d3d12_xs: GPU memory wait enqueue failed: [%#llx] need %#llx, hr %#lx",
               (unsigned long long)w->va, (unsigned long long)need, (unsigned long)hr);
        return 0;
    }
    gwait[ngwait++] = (gpu_waiting){a, need, GetTickCount64(), a->producer_value >= need};
    memwait_guard_start();
    return 1;
}

/* A GPU wait whose value has not arrived after VISPOT_MEMWAIT_GPU_MS (default
 * 2000) is released by signalling its fence from the CPU, and logged. Waits
 * the title's own ordering satisfies complete in a frame; this only bounds a
 * dependency the translation cannot see, so the title never deadlocks. */
static DWORD WINAPI memwait_guard(void *arg) {
    const ULONGLONG limit = (ULONGLONG)(uintptr_t)arg;
    static volatile LONG released;
    for (;;) {
        Sleep(50);
        AcquireSRWLockExclusive(&waitlock);
        const ULONGLONG now = GetTickCount64();
        for (unsigned k = 0; k < ngwait;) {
            gpu_waiting *g = &gwait[k];
            uint64_t done = ID3D12Fence_GetCompletedValue(g->a->f);
            if (done == UINT64_MAX) {
                static volatile LONG removed;
                VS_LOG_ONCE_PER_POW2(removed, "d3d12_xs: GPU memory wait abandoned after device removal #%ld", removed);
                gwait[k] = gwait[--ngwait];
                continue;
            }
            if (done >= g->need) { gwait[k] = gwait[--ngwait]; continue; }
            if (now - g->t0 < limit) { k++; continue; }
            LONG r = InterlockedIncrement(&released);
            if (r <= 32 || vs_should_log(r)) {
                BOOL producer_pending = pending_writes(g->a->va, g->a->size, g->need);
                uint64_t observed = 0;
                BOOL readable = ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)g->a->va,
                                                  &observed, g->a->size, NULL);
                vs_log("d3d12_xs: GPU memory wait released after %llu ms #%ld: [%#llx] need %#llx, fence %#llx, "
                       "signalled %#llx, memory %#llx (readable %d), producer at enqueue %s, latest producer %#llx, recorded write pending %d", (unsigned long long)(now - g->t0), (long)r,
                       (unsigned long long)g->a->va, (unsigned long long)g->need, (unsigned long long)done,
                       (unsigned long long)g->a->signalled,
                       (unsigned long long)observed, readable,
                       g->producer_queued_at_start ? "queued" : "not queued",
                       (unsigned long long)g->a->producer_value, producer_pending);
            }
            if (g->need > g->a->signalled) g->a->signalled = g->need; /* no lower GPU signal rewinds it */
            ID3D12Fence_Signal(g->a->f, g->need);
            gwait[k] = gwait[--ngwait];
        }
        ReleaseSRWLockExclusive(&waitlock);
    }
    return 0;
}
static void memwait_guard_start(void) {
    static LONG started;
    if (InterlockedExchange(&started, 1)) return;
    char v[12];
    DWORD k = GetEnvironmentVariableA("VISPOT_MEMWAIT_GPU_MS", v, sizeof v);
    int ms = k && k < sizeof v ? atoi(v) : 2000;
    HANDLE t = CreateThread(NULL, 0, memwait_guard, (void *)(uintptr_t)(ms > 0 ? ms : 2000), 0, NULL);
    if (t) CloseHandle(t);
}

/* After a submission on backend queue `q`: signal each written address's
 * fence with its new highest value. Queue order puts the Signal after the
 * lists, so it completes when they do. */
void memsig_after_submit(void *queue, UINT n, void *const *lists) {
    ID3D12CommandQueue *q = queue;
    AcquireSRWLockExclusive(&waitlock);
    for (UINT i = 0; i < n; i++) {
        list_sigs *l = sig_slot(lists[i], 0);
        for (UINT k = 0; l && k < l->n; k++) {
            sig_addr *a = addr_slot(l->s[k].va, l->s[k].size, 1);
            if (!a || l->s[k].value <= a->signalled) continue;
            ID3D12Fence *f = addr_fence(a, q);
            if (!f) continue;
            uint64_t v = l->s[k].value;
            for (UINT j = k + 1; j < l->n; j++) /* the highest value this list writes there */
                if (l->s[j].va == a->va && l->s[j].size == a->size && l->s[j].value > v) v = l->s[j].value;
            HRESULT hr = ID3D12CommandQueue_Signal(q, f, v);
            if (SUCCEEDED(hr)) {
                a->producer_value = v;
                a->signalled = v;
            } else
                vs_log("d3d12_xs: GPU memory signal enqueue failed: [%#llx] value %#llx, hr %#lx",
                       (unsigned long long)a->va, (unsigned long long)v, (unsigned long)hr);
        }
        if (l) l->n = 0; /* a list is re-recorded after Reset */
    }
    ReleaseSRWLockExclusive(&waitlock);
}

static int wait_met(const mem_wait *w) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!w->va || !VirtualQuery((void *)(uintptr_t)w->va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return 1; /* unmapped: nothing to wait for */
    uint64_t v = w->size == 8 ? *(volatile uint64_t *)(uintptr_t)w->va : *(volatile uint32_t *)(uintptr_t)w->va;
    uint64_t r = w->size == 8 ? w->ref : (uint32_t)w->ref;
    switch (w->cmp) {
    case 1: return 0;
    case 2: return v < r;
    case 3: return v == r;
    case 4: return v <= r;
    case 5: return v > r;
    case 6: return v != r;
    case 7: return v >= r;
    default: return 1; /* 8 always, unknown codes: treat as met */
    }
}

/* Before the backend submission of `lists`: honour their recorded waits. */
void memwait_before_submit(void *queue, UINT n, void *const *lists) {
    static int limit_ms = -1;
    if (limit_ms < 0) {
        char v[12];
        DWORD k = GetEnvironmentVariableA("VISPOT_MEMWAIT_MS", v, sizeof v);
        limit_ms = k && k < sizeof v ? atoi(v) : 100;
    }
    static volatile LONG met, waited, timeouts, gpu;
    for (UINT i = 0; i < n; i++) {
        mem_wait w[WAITS_PER_LIST];
        UINT c = 0;
        AcquireSRWLockExclusive(&waitlock);
        list_waits *l = wait_slot(lists[i], 0);
        if (l) { c = l->n; memcpy(w, l->w, c * sizeof *w); l->n = 0; }
        ReleaseSRWLockExclusive(&waitlock);
        for (UINT k = 0; k < c; k++) {
            if (wait_met(&w[k])) { VS_LOG_ONCE_PER_POW2(met, "d3d12_xs: memory waits met at submit #%ld", met); continue; }
            AcquireSRWLockExclusive(&waitlock);
            int queued = gpu_wait(queue, i, n, lists, &w[k]);
            ReleaseSRWLockExclusive(&waitlock);
            if (queued) {
                LONG g = InterlockedIncrement(&gpu);
                if (vs_should_log(g))
                    vs_log("d3d12_xs: memory wait #%ld on the GPU: [%#llx] %s cmp %d ref %#llx (now %#llx), list %u/%u",
                           g,
                           (unsigned long long)w[k].va, w[k].size == 8 ? "u64" : "u32", w[k].cmp,
                           (unsigned long long)w[k].ref,
                           (unsigned long long)(w[k].size == 8 ? *(volatile uint64_t *)(uintptr_t)w[k].va
                                                               : *(volatile uint32_t *)(uintptr_t)w[k].va),
                           i + 1, n);
                continue;
            }
            const ULONGLONG start = GetTickCount64();
            const ULONGLONG budget = limit_ms > 0 ? (ULONGLONG)limit_ms : 0;
            int satisfied;
            while (!(satisfied = wait_met(&w[k]))) {
                const ULONGLONG elapsed = GetTickCount64() - start;
                if (elapsed >= budget) break;
                /* Give short waits a chance to finish, then stop spinning on
                 * the submission thread while the producer needs CPU time. */
                if (elapsed < 1) SwitchToThread();
                else Sleep(1);
            }
            if (satisfied) {
                VS_LOG_ONCE_PER_POW2(waited, "d3d12_xs: memory waits satisfied after waiting #%ld", waited);
            } else {
                LONG t = InterlockedIncrement(&timeouts);
                if (vs_should_log(t))
                    vs_log("d3d12_xs: memory wait timed out #%ld: [%#llx] %s cmp %d ref %#llx (now %#llx), list %u/%u, "
                           "%u writes before it", t,
                           (unsigned long long)w[k].va, w[k].size == 8 ? "u64" : "u32", w[k].cmp,
                           (unsigned long long)w[k].ref,
                           (unsigned long long)(w[k].size == 8 ? *(volatile uint64_t *)(uintptr_t)w[k].va
                                                               : *(volatile uint32_t *)(uintptr_t)w[k].va),
                           i + 1, n, w[k].sigs_before);
            }
        }
    }
}

void cpuw_reset(void *list) {
    AcquireSRWLockExclusive(&waitlock);
    list_waits *lw2 = wait_slot(list, 0);
    if (lw2) lw2->n = 0;
    list_sigs *ls = sig_slot(list, 0);
    if (ls) ls->n = 0;
    ReleaseSRWLockExclusive(&waitlock);
    AcquireSRWLockExclusive(&wlock);
    list_writes *l = list_slot(list, 0);
    if (l) l->n = 0;
    ReleaseSRWLockExclusive(&wlock);
}

static queue_ent *queue_for(ID3D12CommandQueue *q) {
    LONG n = nqueues;
    for (LONG i = 0; i < n; i++) if (queues[i].q == q) return &queues[i];
    if (n >= MAX_QUEUES) return NULL;
    ID3D12Device *dev = NULL;
    if (FAILED(ID3D12CommandQueue_GetDevice(q, &IID_ID3D12Device, (void **)&dev))) return NULL;
    queue_ent e = {.q = q, .ev = CreateEventA(NULL, FALSE, FALSE, NULL)};
    HRESULT hr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&e.f);
    ID3D12Device_Release(dev);
    if (FAILED(hr)) return NULL;
    queues[n] = e;
    MemoryBarrier();
    InterlockedIncrement(&nqueues);
    return &queues[n];
}

/* After ExecuteCommandLists on `q` (backend queue) with the title's lists. */
void cpuw_submit(void *q, UINT n, void *const *lists) {
    InitOnceExecuteOnce(&once, start, NULL, NULL);
    AcquireSRWLockExclusive(&wlock);
    queue_ent *qe = NULL;
    for (UINT i = 0; i < n; i++) {
        list_writes *l = list_slot(lists[i], 0);
        if (!l || !l->n) continue;
        if (!qe) {
            if (!(qe = queue_for(q))) break;
            qe->seq++; /* one internal signal per submission */
        }
        for (UINT k = 0; k < l->n; k++) {
            if (npend < MAX_PENDING) pend[npend++] = (pending_write){qe, qe->seq, l->w[k]};
            else apply(&l->w[k]);
        }
        l->n = 0; /* a list is re-recorded after Reset */
    }
    if (qe) {
        ID3D12CommandQueue_Signal(qe->q, qe->f, qe->seq);
        ID3D12Fence_SetEventOnCompletion(qe->f, qe->seq, qe->ev);
    }
    ReleaseSRWLockExclusive(&wlock);
    if (qe) SetEvent(wake);
}

static void drain_writes(HANDLE *h, DWORD *k) {
    AcquireSRWLockExclusive(&wlock);
    unsigned o = 0;
    for (unsigned i = 0; i < npend; i++) {
        pending_write *p = &pend[i];
        if (ID3D12Fence_GetCompletedValue(p->q->f) >= p->at) apply(&p->w);
        else pend[o++] = *p;
    }
    npend = o;
    ReleaseSRWLockExclusive(&wlock);
    LONG nq = nqueues;
    for (LONG i = 0; i < nq && *k < MAXIMUM_WAIT_OBJECTS; i++) h[(*k)++] = queues[i].ev;
}
