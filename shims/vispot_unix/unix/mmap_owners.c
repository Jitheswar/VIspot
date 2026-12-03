/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Optional host mmap attribution. Internal libc/Wine syscalls can bypass
 * this interposer, so unlabelled space retains its unknown ownership. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef void *(*mmap_fn)(void *, size_t, int, int, int, off64_t);
static mmap_fn real_mmap, real_mmap64;
static _Thread_local int in_hook;

static const char *owner(void *caller) {
    Dl_info info;
    if (!dladdr(caller, &info) || !info.dli_fname) return "vispot-native-unknown";
    const char *name = strrchr(info.dli_fname, '/');
    name = name ? name + 1 : info.dli_fname;
    if (!strncmp(name, "libnvidia", 9) || !strncmp(name, "libcuda", 7))
        return "vispot-native-nvidia";
    if (!strncmp(name, "libvulkan", 9) || !strncmp(name, "libgallium", 10))
        return "vispot-native-vulkan";
    if (strstr(info.dli_fname, "/wine/") || !strcmp(name, "wine"))
        return "vispot-native-wine";
    if (!strncmp(name, "vispot_", 7)) return "vispot-native-shim";
    if (!strncmp(name, "libc.so", 7)) return "vispot-native-libc";
    return "vispot-native-other";
}

static void *map(mmap_fn *slot, const char *symbol, void *addr, size_t len,
                 int prot, int flags, int fd, off64_t off, void *caller) {
    /* dlsym and dladdr may themselves map memory. */
    if (in_hook) return (void *)syscall(SYS_mmap, addr, len, prot, flags, fd, off);
    in_hook = 1;
    mmap_fn real = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!real) {
        real = (mmap_fn)dlsym(RTLD_NEXT, symbol);
        __atomic_store_n(slot, real, __ATOMIC_RELEASE);
    }
    void *result = real ? real(addr, len, prot, flags, fd, off)
                        : (void *)syscall(SYS_mmap, addr, len, prot, flags, fd, off);
    int saved_errno = errno;
    if (result != MAP_FAILED && len >= 65536 && (flags & MAP_ANONYMOUS))
        prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, (uintptr_t)result, len, owner(caller));
    in_hook = 0;
    errno = saved_errno;
    return result;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    return map(&real_mmap, "mmap", addr, len, prot, flags, fd, off, __builtin_return_address(0));
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off) {
    return map(&real_mmap64, "mmap64", addr, len, prot, flags, fd, off, __builtin_return_address(0));
}
