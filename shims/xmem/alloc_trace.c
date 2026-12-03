/* Opt-in virtual-memory allocation tracer (MIT OR Apache-2.0).
 *
 * VISPOT_ALLOC_TRACE=1 hooks ntdll!NtAllocateVirtualMemory and
 * NtFreeVirtualMemory for the whole process (title, vkd3d-proton, our shims,
 * the PE heap) and every VISPOT_ALLOC_TRACE_SECS (default 30) logs the call
 * stacks holding the most live bytes:
 *   vispot: alloc-trace live=<MiB> n=<live allocs> size=<last size> <module+rva> ...
 * Diagnostics only: each call captures a stack and takes a lock.
 *
 * Wine's ntdll syscall thunks are position-independent (absolute
 * KUSER_SHARED_DATA addresses and short in-thunk jumps), so the original
 * thunk is copied whole into an executable trampoline.
 */
#include "vispot_shim.h"
#include <winternl.h>

#define THUNK_BYTES 32
#define FRAMES 8
#define KEYS 8192
#define LIVE_SLOTS (1u << 21)

typedef NTSTATUS (WINAPI *alloc_fn)(HANDLE, PVOID *, ULONG_PTR, SIZE_T *, ULONG, ULONG);
typedef NTSTATUS (WINAPI *free_fn)(HANDLE, PVOID *, SIZE_T *, ULONG);

typedef struct {
    void *frames[FRAMES];
    uint64_t live_bytes, total_bytes, last_size;
    int64_t live;
    uint64_t calls;
    int used;
} trace_key;

typedef struct { uintptr_t base; uint32_t key; uint32_t reservation; uint64_t size; } live_slot;

static alloc_fn real_alloc;
static free_fn real_free;
static trace_key *keys;
static live_slot *live;
static SRWLOCK lock = SRWLOCK_INIT;
static DWORD tls_busy = TLS_OUT_OF_INDEXES;

static uint32_t hash_ptr(uintptr_t p) { return (uint32_t)((p >> 16) * 0x9E3779B97F4A7C15ull >> 43); }

static uint32_t key_for(void *const *frames, uint64_t size) {
    uint64_t h = size >> 12;
    for (int i = 0; i < FRAMES; i++) h = (h ^ (uintptr_t)frames[i]) * 0x100000001B3ull;
    uint32_t k = (uint32_t)(h % KEYS);
    for (uint32_t probe = 0; probe < KEYS; probe++, k = (k + 1) % KEYS) {
        trace_key *e = &keys[k];
        if (!e->used) {
            memcpy(e->frames, frames, sizeof e->frames);
            e->used = 1;
            return k;
        }
        if (!memcmp(e->frames, frames, sizeof e->frames)) return k;
    }
    return 0;
}

static live_slot *slot_for(uintptr_t base, int insert) {
    uint32_t s = hash_ptr(base) & (LIVE_SLOTS - 1);
    for (uint32_t probe = 0; probe < LIVE_SLOTS; probe++, s = (s + 1) & (LIVE_SLOTS - 1)) {
        if (live[s].base == base) return &live[s];
        if (!live[s].base) return insert ? &live[s] : NULL;
    }
    return NULL;
}

static void remove_slot(live_slot *slot) {
    /* Backward-shift deletion keeps linear probing chains intact. */
    uint32_t i = (uint32_t)(slot - live);
    for (;;) {
        live[i].base = 0;
        uint32_t j = i;
        for (;;) {
            j = (j + 1) & (LIVE_SLOTS - 1);
            if (!live[j].base) return;
            uint32_t home = hash_ptr(live[j].base) & (LIVE_SLOTS - 1);
            if ((j > i && (home <= i || home > j)) || (j < i && home <= i && home > j)) break;
        }
        live[i] = live[j];
        i = j;
    }
}

static NTSTATUS WINAPI traced_alloc(HANDLE process, PVOID *addr, ULONG_PTR zero_bits, SIZE_T *size,
                                    ULONG type, ULONG prot) {
    void *in_addr = addr ? *addr : NULL;
    NTSTATUS st = real_alloc(process, addr, zero_bits, size, type, prot);
    if (process != GetCurrentProcess() || !addr || !size || TlsGetValue(tls_busy)) return st;
    if (st) {
        if ((uint32_t)st == 0xc0000017u || (uint32_t)st == 0xc000012du) {
            /* STATUS_NO_MEMORY or STATUS_COMMITMENT_LIMIT. */
            static volatile LONG failures;
            TlsSetValue(tls_busy, (void *)1);
            VS_LOG_ONCE_PER_POW2(failures,
                                 "alloc-trace: NtAllocateVirtualMemory(%p, %#zx, type=%#lx, prot=%#lx) "
                                 "failed %#lx caller=%p", in_addr, *size, (unsigned long)type,
                                 (unsigned long)prot, (unsigned long)(uint32_t)st, __builtin_return_address(0));
            TlsSetValue(tls_busy, NULL);
        }
        return st;
    }
    TlsSetValue(tls_busy, (void *)1);
    void *frames[FRAMES + 1] = {0};
    RtlCaptureStackBackTrace(1, FRAMES, frames, NULL);
    uintptr_t base = (uintptr_t)*addr;
    uint64_t bytes = *size;
    AcquireSRWLockExclusive(&lock);
    /* Commits inside an existing traced reservation keep the reservation's owner. */
    live_slot *slot = in_addr ? slot_for(base, 0) : NULL;
    if (!slot) {
        uint32_t k = key_for(frames, bytes);
        trace_key *e = &keys[k];
        e->calls++;
        e->total_bytes += bytes;
        e->last_size = bytes;
        slot = slot_for(base, 1);
        if (slot && !slot->base) {
            slot->base = base;
            slot->key = k;
            slot->size = bytes;
            slot->reservation = !!(type & MEM_RESERVE);
            e->live++;
            e->live_bytes += bytes;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    TlsSetValue(tls_busy, NULL);
    return st;
}

static NTSTATUS WINAPI traced_free(HANDLE process, PVOID *addr, SIZE_T *size, ULONG type) {
    uintptr_t base = addr ? (uintptr_t)*addr : 0;
    NTSTATUS st = real_free(process, addr, size, type);
    if (st || !(type & MEM_RELEASE) || process != GetCurrentProcess() || !base) return st;
    AcquireSRWLockExclusive(&lock);
    live_slot *slot = slot_for(base, 0);
    if (slot) {
        trace_key *e = &keys[slot->key];
        e->live--;
        e->live_bytes -= slot->size;
        remove_slot(slot);
    }
    ReleaseSRWLockExclusive(&lock);
    return st;
}

static void describe(void *pc, char *out, size_t cap) {
    HMODULE mod = NULL;
    char path[MAX_PATH] = "?";
    if (pc && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, pc, &mod) && mod) {
        GetModuleFileNameA(mod, path, sizeof path);
        const char *name = strrchr(path, '\\');
        snprintf(out, cap, "%s+%#llx", name ? name + 1 : path,
                 (unsigned long long)((uintptr_t)pc - (uintptr_t)mod));
    } else {
        snprintf(out, cap, "%p", pc);
    }
}

/* Use the first project or title frame, rather than assigning a guest
 * allocation to ntdll merely because it implemented the system call. */
static const char *span_owner(const trace_key *key) {
    HMODULE title = GetModuleHandleA(NULL);
    for (int i = 0; i < FRAMES && key->frames[i]; i++) {
        HMODULE mod;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, key->frames[i], &mod))
            continue;
        if (mod == title) return "guest_title";
        char path[MAX_PATH];
        if (!GetModuleFileNameA(mod, path, sizeof path)) continue;
        const char *name = strrchr(path, '\\');
        name = name ? name + 1 : path;
        if (!_stricmp(name, "d3d12core.dll") || !_stricmp(name, "dxgi.dll")) return "guest_vkd3d_dxvk";
        if (!_stricmp(name, "xmem.dll") || !_stricmp(name, "d3d12_xs.dll") ||
            !_stricmp(name, "xg_xs.dll") || !_stricmp(name, "vispot_rdna2.dll") ||
            !_stricmp(name, "XCRDAPI.dll") || !_stricmp(name, "AcpHal.dll") ||
            !_stricmp(name, "xapu.dll") || !_stricmp(name, "chad.dll") ||
            !_stricmp(name, "gameinput.dll") || !_stricmp(name, "xgameruntime.dll"))
            return "guest_shims";
    }
    return "guest_unattributed";
}

static DWORD WINAPI report_thread(void *arg) {
    DWORD secs = (DWORD)(uintptr_t)arg;
    static trace_key snap[KEYS];
    static live_slot spans[4096];
    const BOOL map = GetEnvironmentVariableA("VISPOT_SMAPS_OWNERS", NULL, 0) != 0;
    for (unsigned round = 1;; round++) {
        Sleep(secs * 1000);
        unsigned count = 0, omitted = 0;
        AcquireSRWLockShared(&lock);
        memcpy(snap, keys, sizeof snap);
        if (map) {
            for (unsigned i = 0; i < LIVE_SLOTS; ++i) {
                if (!live[i].base || !live[i].reservation || live[i].size < (1u << 20)) continue;
                if (count < ARRAYSIZE(spans)) spans[count++] = live[i];
                else omitted++;
            }
        }
        ReleaseSRWLockShared(&lock);
        if (map) {
            vs_log("alloc-trace: map begin %u", round);
            for (unsigned i = 0; i < count; ++i)
                vs_log("alloc-trace: map %#llx %#llx %s", (unsigned long long)spans[i].base,
                       (unsigned long long)spans[i].size, span_owner(&snap[spans[i].key]));
            vs_log("alloc-trace: map end %u omitted %u", round, omitted);
        }
        uint64_t total = 0;
        for (int i = 0; i < KEYS; i++) total += snap[i].live_bytes;
        vs_log("alloc-trace: round %u, traced live %llu MiB", round, (unsigned long long)(total >> 20));
        for (int shown = 0; shown < 12; shown++) {
            int best = -1;
            for (int i = 0; i < KEYS; i++)
                if (snap[i].used && snap[i].live_bytes && (best < 0 || snap[i].live_bytes > snap[best].live_bytes)) best = i;
            if (best < 0 || snap[best].live_bytes < (8ull << 20)) break;
            char line[900] = "", part[160];
            for (int f = 0; f < FRAMES && snap[best].frames[f]; f++) {
                describe(snap[best].frames[f], part, sizeof part);
                strncat(line, " ", sizeof line - strlen(line) - 1);
                strncat(line, part, sizeof line - strlen(line) - 1);
            }
            vs_log("alloc-trace: live=%lluMiB n=%lld calls=%llu size=%#llx%s",
                   (unsigned long long)(snap[best].live_bytes >> 20), (long long)snap[best].live,
                   (unsigned long long)snap[best].calls, (unsigned long long)snap[best].last_size, line);
            snap[best].live_bytes = 0;
        }
    }
    return 0;
}

static void *make_trampoline(void *exec, const BYTE *thunk) {
    memcpy(exec, thunk, THUNK_BYTES);
    return exec;
}

static BOOL patch(BYTE *target, void *hook) {
    DWORD old;
    if (!VirtualProtect(target, 12, PAGE_EXECUTE_READWRITE, &old)) return FALSE;
    target[0] = 0x48; target[1] = 0xb8;                       /* movabs rax, hook */
    memcpy(target + 2, &hook, sizeof hook);
    target[10] = 0xff; target[11] = 0xe0;                     /* jmp rax */
    VirtualProtect(target, 12, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 12);
    return TRUE;
}

/* Recognises Wine's x86_64 syscall thunk: mov r10, rcx; mov eax, imm32; ... */
static BOOL is_thunk(const BYTE *p) {
    return p && p[0] == 0x4c && p[1] == 0x8b && p[2] == 0xd1 && p[3] == 0xb8;
}

void vs_alloc_trace_init(void) {
    char v[16];
    DWORD n = GetEnvironmentVariableA("VISPOT_ALLOC_TRACE", v, sizeof v);
    if (!(n == 1 && v[0] == '1')) return;
    DWORD secs = 30;
    if ((n = GetEnvironmentVariableA("VISPOT_ALLOC_TRACE_SECS", v, sizeof v)) && n < sizeof v)
        secs = (DWORD)strtoul(v, NULL, 10);
    if (!secs) secs = 30;
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    BYTE *a = (BYTE *)GetProcAddress(ntdll, "NtAllocateVirtualMemory");
    BYTE *f = (BYTE *)GetProcAddress(ntdll, "NtFreeVirtualMemory");
    if (!is_thunk(a) || !is_thunk(f)) { vs_log("alloc-trace: ntdll thunks not recognised; disabled"); return; }
    BYTE *exec = VirtualAlloc(NULL, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    keys = VirtualAlloc(NULL, sizeof(trace_key) * KEYS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    live = VirtualAlloc(NULL, sizeof(live_slot) * LIVE_SLOTS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    tls_busy = TlsAlloc();
    if (!exec || !keys || !live || tls_busy == TLS_OUT_OF_INDEXES) { vs_log("alloc-trace: setup failed"); return; }
    real_alloc = (alloc_fn)make_trampoline(exec, a);
    real_free = (free_fn)make_trampoline(exec + 64, f);
    if (!patch(a, (void *)traced_alloc) || !patch(f, (void *)traced_free)) {
        vs_log("alloc-trace: patching failed");
        return;
    }
    HANDLE t = CreateThread(NULL, 0, report_thread, (void *)(uintptr_t)secs, 0, NULL);
    if (t) CloseHandle(t);
    vs_log("alloc-trace: tracing NtAllocateVirtualMemory/NtFreeVirtualMemory, report every %lu s", secs);
}
