/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Unix half of vispot_unix.dll (see ../vispot_unix.c). Built with the host
 * gcc as vispot_unix.so; Wine loads it beside the builtin PE. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

typedef int NTSTATUS;
typedef NTSTATUS (*unixlib_entry_t)(void *args);
struct discard_args { uint64_t addr, len; int32_t result, pad; };
struct write_args { uint64_t dst, src, len; int32_t result, pad; };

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

__attribute__((visibility("default"))) const unixlib_entry_t __wine_unix_call_funcs[] = {
    discard_shared,
    write_force,
};
