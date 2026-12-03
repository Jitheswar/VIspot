/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* vispot_unix.dll: Wine builtin PE half of VIspot's Unixlib (the "memfd/mmap
 * Unixlib fallback" of AGENTS.md). Host memory operations that no Win32
 * call provides under Wine 11.20 (tests/win/d3d12_reclaim and the probe notes
 * in analysis/texture-residency.md):
 *  - VispotUnixDiscardShared: madvise(MADV_REMOVE) on a view of a pagefile
 *    section (Wine backs those with shmem), which frees its pages for every
 *    view. MEM_RESET / DiscardVirtualMemory on a view keep the data.
 *  - VispotUnixWriteForce: writes bytes into this process through
 *    /proc/self/mem, which reaches PAGE_NOACCESS private pages without making
 *    them accessible to other threads first.
 *  - VispotUnixResidentBytes: mincore over a shared backing view for telemetry.
 *  - VispotUnixSetThreadNice: setpriority() on the calling Linux thread.
 *    Wine leaves nice values alone without RLIMIT_NICE, so a Win32 thread
 *    priority does not lower the CPU weight of a background compile worker.
 * Raw `syscall` from PE code does not reach Linux under Wine 11 (it is taken
 * as an NT system call), hence the Unixlib. The .so half is
 * unix/vispot_unix_so.c. Loaded by Wine as a builtin (scripts/run.sh:
 * WINEDLLPATH + vispot_unix=b); without it the callers disable themselves. */
#include <windows.h>
#include <stdint.h>
#include "heap_stats.h"

typedef LONG NTSTATUS_;
typedef NTSTATUS_ (WINAPI *query_vm_fn)(HANDLE, const void *, int, void *, SIZE_T, SIZE_T *);
typedef NTSTATUS_ (WINAPI *dispatch_fn)(uint64_t, unsigned int, void *);
#define MEMORY_WINE_UNIX_FUNCS 1000

extern IMAGE_DOS_HEADER __ImageBase;
static uint64_t unix_handle;
static dispatch_fn dispatch;
static BOOL ready;

enum { UNIX_DISCARD_SHARED, UNIX_WRITE_FORCE, UNIX_RESIDENT_BYTES, UNIX_HEAP_STATS, UNIX_TRIM_HEAP,
       UNIX_SET_THREAD_NICE };
struct discard_args { uint64_t addr, len; int32_t result, pad; };
struct write_args { uint64_t dst, src, len; int32_t result, pad; };
struct resident_args { uint64_t addr, len, bytes; int32_t result, pad; };
struct nice_args { int32_t nice, result; };

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        HMODULE nt = GetModuleHandleA("ntdll.dll");
        query_vm_fn query = (query_vm_fn)(void *)GetProcAddress(nt, "NtQueryVirtualMemory");
        dispatch_fn *pointer = (dispatch_fn *)(void *)GetProcAddress(nt, "__wine_unix_call_dispatcher");
        dispatch = pointer ? *pointer : NULL;
        ready = query && dispatch &&
                !query((HANDLE)~(ULONG_PTR)0, &__ImageBase, MEMORY_WINE_UNIX_FUNCS, &unix_handle, sizeof unix_handle,
                       NULL);
    }
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI VispotUnixReady(void) { return ready; }

/* 0 or -errno. addr/len must be 4 KiB aligned and inside one shared view. */
__declspec(dllexport) int WINAPI VispotUnixDiscardShared(void *addr, SIZE_T len) {
    if (!ready) return -38; /* ENOSYS */
    struct discard_args a = {(uint64_t)(uintptr_t)addr, len, 0, 0};
    return dispatch(unix_handle, UNIX_DISCARD_SHARED, &a) ? -38 : a.result;
}

/* 0 or -errno: copies len bytes to dst regardless of dst's protection
 * (private memory only; shared views refuse with -EIO). */
__declspec(dllexport) int WINAPI VispotUnixWriteForce(void *dst, const void *src, SIZE_T len) {
    if (!ready) return -38;
    struct write_args a = {(uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)src, len, 0, 0};
    return dispatch(unix_handle, UNIX_WRITE_FORCE, &a) ? -38 : a.result;
}

/* Count resident backing over one shared view, including pages resident
 * through aliases that have never faulted into this view's page tables. */
__declspec(dllexport) BOOL WINAPI VispotUnixResidentBytes(const void *addr, SIZE_T len, uint64_t *bytes) {
    if (!ready || !bytes) return FALSE;
    struct resident_args a = {(uint64_t)(uintptr_t)addr, len, 0, 0, 0};
    if (dispatch(unix_handle, UNIX_RESIDENT_BYTES, &a) || a.result) return FALSE;
    *bytes = a.bytes;
    return TRUE;
}

/* Native allocator accounting. These virtual bytes overlap the smaps totals. */
__declspec(dllexport) BOOL WINAPI VispotUnixHeapStats(vispot_unix_heap_stats *stats) {
    return ready && stats && !dispatch(unix_handle, UNIX_HEAP_STATS, stats);
}

/* Returns an indication that glibc released free pages, not a byte count. */
__declspec(dllexport) BOOL WINAPI VispotUnixTrimHeap(void) {
    int trimmed = 0;
    return ready && !dispatch(unix_handle, UNIX_TRIM_HEAP, &trimmed) && trimmed;
}

/* 0 or -errno: sets the calling thread's Linux nice value (only upwards
 * without RLIMIT_NICE). */
__declspec(dllexport) int WINAPI VispotUnixSetThreadNice(int nice) {
    if (!ready) return -38;
    struct nice_args a = {nice, 0};
    return dispatch(unix_handle, UNIX_SET_THREAD_NICE, &a) ? -38 : a.result;
}
