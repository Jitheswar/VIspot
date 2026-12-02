/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Title import hooks for title-memory reclaim (texture_upload.c).
 *
 * Reclaimed title pages are inaccessible until restored. CPU accesses fault
 * and are restored by the vectored handler, but these calls touch memory
 * without a fault the title would see:
 *  - VirtualAlloc(MEM_COMMIT) over committed pages keeps their contents on
 *    Windows; over reclaimed pages it would reopen them with the backing gone.
 *  - VirtualFree, then a new allocation at the same address: a later restore
 *    must not write old bytes into it.
 *  - ReadFile/WriteFile hand the buffer to the host kernel, which fails with
 *    EFAULT instead of faulting.
 * So the in-memory import tables of the title's own modules (the executable
 * and DLLs from its directory; nothing on disk changes) point these four
 * imports at wrappers that restore the range first. Installed once, when
 * reclaim turns on. */
#define COBJMACROS
#include "vispot_shim.h"
#include <d3d12.h>
#include <psapi.h>
#include <stdlib.h>
#include "d3d12_xs_internal.h"

static LPVOID (WINAPI *real_virtual_alloc)(LPVOID, SIZE_T, DWORD, DWORD);
static BOOL (WINAPI *real_virtual_free)(LPVOID, SIZE_T, DWORD);
static BOOL (WINAPI *real_read_file)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL (WINAPI *real_write_file)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);

static LPVOID WINAPI hook_virtual_alloc(LPVOID address, SIZE_T size, DWORD type, DWORD protect) {
    if (address && size) tex_reclaim_restore_range(address, size);
    return real_virtual_alloc(address, size, type, protect);
}

static BOOL WINAPI hook_virtual_free(LPVOID address, SIZE_T size, DWORD type) {
    if (address) {
        uint64_t len = size;
        MEMORY_BASIC_INFORMATION mbi;
        if (!len && VirtualQuery(address, &mbi, sizeof mbi)) {
            /* Size 0 releases the whole allocation. */
            uint8_t *base = mbi.AllocationBase, *p = base;
            MEMORY_BASIC_INFORMATION q;
            while (VirtualQuery(p, &q, sizeof q) && q.AllocationBase == base && q.RegionSize) p += q.RegionSize;
            address = base;
            len = (uint64_t)(p - base);
        }
        if (len) tex_reclaim_restore_range(address, len);
    }
    return real_virtual_free(address, size, type);
}

static BOOL WINAPI hook_read_file(HANDLE file, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED overlapped) {
    if (buffer && size) tex_reclaim_restore_range(buffer, size);
    return real_read_file(file, buffer, size, read, overlapped);
}

static BOOL WINAPI hook_write_file(HANDLE file, LPCVOID buffer, DWORD size, LPDWORD written,
                                   LPOVERLAPPED overlapped) {
    if (buffer && size) tex_reclaim_restore_range(buffer, size);
    return real_write_file(file, buffer, size, written, overlapped);
}

typedef struct { const char *name; void *hook; } title_hook;
static const title_hook hooks[] = {
    {"VirtualAlloc", (void *)hook_virtual_alloc},
    {"VirtualFree", (void *)hook_virtual_free},
    {"ReadFile", (void *)hook_read_file},
    {"WriteFile", (void *)hook_write_file},
};

/* Points module's imports named in hooks[] at the wrappers; returns the count. */
static UINT patch_module(HMODULE module, const title_hook *hooks, UINT nhooks) {
    BYTE *base = (BYTE *)module;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return 0;
    UINT patched = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk || !d->FirstThunk) continue;
        IMAGE_THUNK_DATA64 *names = (IMAGE_THUNK_DATA64 *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA64 *slots = (IMAGE_THUNK_DATA64 *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const char *name = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData))->Name;
            for (UINT h = 0; h < nhooks; h++) {
                if (strcmp(name, hooks[h].name)) continue;
                DWORD old;
                if (!VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, PAGE_READWRITE, &old)) break;
                slots->u1.Function = (ULONGLONG)(uintptr_t)hooks[h].hook;
                VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, old, &old);
                patched++;
                break;
            }
        }
    }
    return patched;
}

/* Patches hooks[] into the import tables of the title's own modules (the
 * executable and DLLs from its directory); returns patched slots, *modules. */
static UINT patch_title(const title_hook *hooks, UINT nhooks, UINT *modules_touched) {
    *modules_touched = 0;
    /* The title's directory: modules loaded from it are the title's own. */
    WCHAR dir[MAX_PATH], path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    while (n && dir[n - 1] != L'\\' && dir[n - 1] != L'/') n--;
    dir[n] = 0;
    HMODULE modules[512];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &bytes)) return 0;
    UINT count = bytes / sizeof modules[0], patched = 0, touched = 0;
    for (UINT i = 0; i < count && i < ARRAYSIZE(modules); i++) {
        DWORD m = GetModuleFileNameW(modules[i], path, MAX_PATH);
        if (!m || m >= MAX_PATH || (modules[i] != GetModuleHandleW(NULL) && _wcsnicmp(path, dir, n))) continue;
        UINT k = patch_module(modules[i], hooks, nhooks);
        patched += k;
        touched += k != 0;
    }
    *modules_touched = touched;
    return patched;
}

void tex_install_title_hooks(void) {
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    real_virtual_alloc = (void *)GetProcAddress(kb, "VirtualAlloc");
    real_virtual_free = (void *)GetProcAddress(kb, "VirtualFree");
    real_read_file = (void *)GetProcAddress(kb, "ReadFile");
    real_write_file = (void *)GetProcAddress(kb, "WriteFile");
    if (!real_virtual_alloc || !real_virtual_free || !real_read_file || !real_write_file) return;
    UINT touched = 0, patched = patch_title(hooks, ARRAYSIZE(hooks), &touched);
    vs_log("d3d12_xs: reclaim: %u title imports (VirtualAlloc/VirtualFree/ReadFile/WriteFile) hooked in %u modules",
           patched, touched);
}

/* ---- Held calls and the title's stall watchdog ------------------------------
 * A title thread ticks once a second with Sleep and ends the process after 30
 * ticks without progress from the main thread (story-loading.md §6). When the
 * title is held inside a runtime call that legitimately takes long (a backend
 * pipeline compile: one FidelityFX module takes 41 s cold on this GPU, which
 * the title waits for at world entry), that time is not the title's hang. So
 * (also resource placement and creation, whose driver allocations stalled
 * 20 s and more under host-memory pressure in run g5) a title Sleep of 1 s or more (the watchdog's tick; run g4 showed that also
 * holding shorter sleeps, e.g. the main thread's, stalls the title) returns
 * only once no runtime call has held the title for over 1 s. Background
 * compile workers never hold (title_hold_worker). Honest: GPU hangs, deadlocks and waits elsewhere
 * still count, and a held call older than VISPOT_SLEEP_HOLD_MAX_S (300) no
 * longer extends anything, so a compile that never ends still trips the
 * watchdog. VISPOT_SLEEP_HOLD=0 disables. */
/* Open holds per thread (start time of the outermost one): the watchdog is
 * held only while one single call has run for over 1 s, never because short
 * calls on several threads overlap. */
#define HOLD_SLOTS 64
static struct { volatile LONG tid; volatile LONG64 since; } hold_slot[HOLD_SLOTS];
static volatile LONG holds;
static volatile LONG64 held_sleeps, held_ms;
static DWORD worker_tls = TLS_OUT_OF_INDEXES;
static BOOL CALLBACK worker_tls_init(INIT_ONCE *o, void *p, void **c) {
    worker_tls = TlsAlloc();
    return TRUE;
}
static INIT_ONCE worker_once = INIT_ONCE_STATIC_INIT;
void title_hold_worker(void) { /* called once by each background compile worker */
    InitOnceExecuteOnce(&worker_once, worker_tls_init, NULL, NULL);
    if (worker_tls != TLS_OUT_OF_INDEXES) TlsSetValue(worker_tls, (void *)1);
}
/* Background compile workers (compute PSOs nobody waits for yet, deferred mesh
 * PSOs) give the CPU to the title. Wine does not lower Linux nice values for
 * Win32 thread priorities without RLIMIT_NICE (0 on the owner's host), so the
 * worker sets its own nice value through vispot_unix (VISPOT_COMPILE_NICE,
 * default 10; 0 disables). A nice-10 thread still runs at full speed on an
 * idle core. It cannot be raised again, so only threads that never serve a
 * waiting title thread call this. Returns the nice value applied (0: none). */
typedef int (WINAPI *set_nice_fn)(int);
static set_nice_fn set_nice;
static int compile_nice;
static BOOL CALLBACK nice_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    char e[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_COMPILE_NICE", e, sizeof e);
    compile_nice = n && n < sizeof e ? atoi(e) : 10;
    if (compile_nice < 0) compile_nice = 0;
    if (compile_nice > 19) compile_nice = 19;
    HMODULE ux = compile_nice ? LoadLibraryA("vispot_unix.dll") : NULL;
    BOOL (WINAPI *ready)(void) = ux ? (void *)GetProcAddress(ux, "VispotUnixReady") : NULL;
    if (ready && ready()) set_nice = (set_nice_fn)(void *)GetProcAddress(ux, "VispotUnixSetThreadNice");
    if (compile_nice && !set_nice)
        vs_log("d3d12_xs: background compile workers keep the title's CPU priority (vispot_unix unavailable)");
    return TRUE;
}
static INIT_ONCE nice_once = INIT_ONCE_STATIC_INIT;
int title_background_worker(void) {
    title_hold_worker();
    InitOnceExecuteOnce(&nice_once, nice_init, NULL, NULL);
    if (!set_nice) return 0;
    int r = set_nice(compile_nice);
    static volatile LONG logged;
    if (r) vs_log("d3d12_xs: background compile worker nice %d failed (%d)", compile_nice, r);
    else if (InterlockedIncrement(&logged) == 1)
        vs_log("d3d12_xs: background compile workers run at nice %d (VISPOT_COMPILE_NICE)", compile_nice);
    return r ? 0 : compile_nice;
}
static BOOL on_worker(void) {
    InitOnceExecuteOnce(&worker_once, worker_tls_init, NULL, NULL);
    return worker_tls != TLS_OUT_OF_INDEXES && TlsGetValue(worker_tls);
}
static _Thread_local int held_here; /* this thread's open holds (only non-workers count) */
static _Thread_local int held_slot = -1;
void title_hold_begin(void) {
    if (on_worker()) return;
    if (held_here++) return; /* nested: the outermost call's start counts */
    LONG tid = (LONG)GetCurrentThreadId();
    for (int i = 0; i < HOLD_SLOTS; i++)
        if (InterlockedCompareExchange(&hold_slot[i].tid, tid, 0) == 0) {
            hold_slot[i].since = (LONG64)GetTickCount64();
            held_slot = i;
            InterlockedIncrement(&holds);
            return;
        }
}
void title_hold_end(void) {
    if (!held_here || --held_here) return;
    if (held_slot >= 0) {
        hold_slot[held_slot].since = 0;
        InterlockedExchange(&hold_slot[held_slot].tid, 0);
        held_slot = -1;
        InterlockedDecrement(&holds);
    }
}
/* Age of the oldest open hold (0 if none). */
static uint64_t hold_age(void) {
    uint64_t now = GetTickCount64(), age = 0;
    for (int i = 0; i < HOLD_SLOTS; i++) {
        uint64_t since = (uint64_t)hold_slot[i].since;
        if (hold_slot[i].tid && since && now > since && now - since > age) age = now - since;
    }
    return age;
}
static VOID (WINAPI *real_sleep)(DWORD);
static VOID WINAPI hook_sleep(DWORD ms) {
    real_sleep(ms);
    if (ms < 1000 || !holds) return;
    static uint64_t cap;
    if (!cap) {
        char v[12];
        DWORD n = GetEnvironmentVariableA("VISPOT_SLEEP_HOLD_MAX_S", v, sizeof v);
        cap = (uint64_t)(n && n < sizeof v ? atoi(v) : 300) * 1000;
    }
    uint64_t start = GetTickCount64();
    while (holds) {
        uint64_t age = hold_age();
        if (age < 1000 || age > cap) break;
        real_sleep(50);
    }
    uint64_t waited = GetTickCount64() - start;
    if (waited >= 50) {
        LONG64 k = InterlockedIncrement64(&held_sleeps);
        InterlockedAdd64(&held_ms, (LONG64)waited);
        if (vs_should_log((LONG)k))
            vs_log("d3d12_xs: title sleep #%lld held %llu ms while a pipeline compile held the title (%lld ms total)",
                   (long long)k, (unsigned long long)waited, (long long)held_ms);
    }
}
void title_install_sleep_hook(void) {
    char v[4];
    DWORD n = GetEnvironmentVariableA("VISPOT_SLEEP_HOLD", v, sizeof v);
    if (n == 1 && v[0] == '0') return;
    real_sleep = (void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "Sleep");
    if (!real_sleep) return;
    static const title_hook sleep_hook[] = {{"Sleep", (void *)hook_sleep}};
    UINT touched = 0, patched = patch_title(sleep_hook, 1, &touched);
    vs_log("d3d12_xs: %u title Sleep imports hooked in %u modules (held pipeline compiles do not tick the stall "
           "watchdog)", patched, touched);
}
