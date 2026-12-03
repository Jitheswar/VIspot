/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Unix half of vispot_unix.dll (see ../vispot_unix.c). Built with the host
 * gcc as vispot_unix.so; Wine loads it beside the builtin PE. */
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include "../heap_stats.h"
#include <stdint.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef int NTSTATUS;
typedef NTSTATUS (*unixlib_entry_t)(void *args);
struct discard_args { uint64_t addr, len; int32_t result, pad; };
struct write_args { uint64_t dst, src, len; int32_t result, pad; };
struct resident_args { uint64_t addr, len, bytes; int32_t result, pad; };
struct nice_args { int32_t nice, result; };

static NTSTATUS discard_shared(void *p) {
    struct discard_args *a = p;
    a->result = madvise((void *)(uintptr_t)a->addr, a->len, MADV_REMOVE) ? -errno : 0;
    return 0;
}

static int self_mem = -1;
static NTSTATUS write_force(void *p) {
    struct write_args *a = p;
    int fd = __atomic_load_n(&self_mem, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        int opened = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
        if (opened < 0) { a->result = -errno; return 0; }
        int expected = -1;
        if (__atomic_compare_exchange_n(&self_mem, &expected, opened, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) fd = opened;
        else { close(opened); fd = expected; }
    }
    uint64_t done = 0;
    while (done < a->len) {
        ssize_t n = pwrite(fd, (const char *)(uintptr_t)a->src + done, a->len - done, (off_t)(a->dst + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { a->result = n < 0 ? -errno : -EIO; return 0; }
        done += (uint64_t)n;
    }
    a->result = 0;
    return 0;
}

static NTSTATUS resident_bytes(void *p) {
    struct resident_args *a = p;
    unsigned char resident[4096];
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || a->addr % page || a->len % page) {
        a->result = -EINVAL;
        return 0;
    }
    uint64_t batch = sizeof resident * (uint64_t)page;
    for (uint64_t off = 0; off < a->len; off += batch) {
        uint64_t len = a->len - off < batch ? a->len - off : batch;
        if (mincore((void *)(uintptr_t)(a->addr + off), len, resident)) {
            a->result = -errno;
            return 0;
        }
        for (size_t i = 0; i < len / page; i++) a->bytes += (resident[i] & 1u) * page;
    }
    return 0;
}

static NTSTATUS heap_stats(void *p) {
    struct mallinfo2 heap = mallinfo2();
    *(vispot_unix_heap_stats *)p = (vispot_unix_heap_stats){
        .arena_used = heap.uordblks,
        .arena_free = heap.fordblks,
        .direct_mappings = heap.hblkhd,
        .top_free = heap.keepcost,
    };
    return 0;
}

static NTSTATUS trim_heap(void *p) {
    struct mallinfo2 heap = mallinfo2();
    /* A release is worthwhile only when a material share of our arenas is
     * free. malloc_trim leaves live and partially occupied pages intact. */
    *(int *)p = heap.arena && heap.fordblks >= heap.arena / 16 && malloc_trim(0);
    return 0;
}

/* Linux nice values are per thread: this lowers only the calling thread's
 * CPU weight. Without RLIMIT_NICE (0 on the owner's host) it cannot be raised
 * again, so it is for dedicated background workers only. */
static NTSTATUS set_thread_nice(void *p) {
    struct nice_args *a = p;
    a->result = setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), a->nice) ? -errno : 0;
    return 0;
}

__attribute__((visibility("default"))) const unixlib_entry_t __wine_unix_call_funcs[] = {
    discard_shared,
    write_force,
    resident_bytes,
    heap_stats,
    trim_heap,
    set_thread_nice,
};
