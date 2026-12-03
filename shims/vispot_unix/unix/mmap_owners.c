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
#ifdef VISPOT_TRACE_NATIVE_ALLOCATIONS
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#endif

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

#ifdef VISPOT_TRACE_NATIVE_ALLOCATIONS
/* Count live native allocations at the public glibc entry points. The
 * totals describe usable allocation bytes by immediate caller. They
 * exclude private libc and driver allocators and cannot be added to RSS. */

extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void __libc_free(void *);

#define LARGE_SIZE (64u << 10)
#define LIVE_COUNT (1u << 17)
enum module { NVIDIA, WINE, VULKAN, SHIM, OTHER, MODULE_COUNT };
static struct allocation {
    uintptr_t address;
    size_t bytes;
    enum module module;
} allocations[LIVE_COUNT];
static uint64_t live_bytes[MODULE_COUNT], omitted;
static size_t live_count;
static pthread_mutex_t allocation_lock = PTHREAD_MUTEX_INITIALIZER;
static int profile;
static _Thread_local int profiling;

static void after_fork(void) { profile = 0; }
__attribute__((constructor)) static void setup_profile(void) {
    if (pthread_atfork(NULL, NULL, after_fork) == 0) profile = 1;
}

static enum module module_for(void *caller) {
    const char *name = owner(caller);
    if (!strcmp(name, "vispot-native-nvidia")) return NVIDIA;
    if (!strcmp(name, "vispot-native-wine")) return WINE;
    if (!strcmp(name, "vispot-native-vulkan")) return VULKAN;
    if (!strcmp(name, "vispot-native-shim")) return SHIM;
    return OTHER;
}

static size_t index_for(uintptr_t address) {
    return ((address >> 4) * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - 17);
}

static void track(uintptr_t address, size_t size, enum module mod) {
    if (live_count >= LIVE_COUNT / 2) {
        ++omitted;
        return;
    }
    size_t i = index_for(address);
    for (size_t n = 0; n < LIVE_COUNT; ++n, i = (i + 1) % LIVE_COUNT) {
        if (allocations[i].address) continue;
        allocations[i] = (struct allocation){address, size, mod};
        live_bytes[mod] += size;
        ++live_count;
        return;
    }
    ++omitted;
}

static void forget(uintptr_t address) {
    size_t i = index_for(address);
    while (allocations[i].address && allocations[i].address != address) i = (i + 1) % LIVE_COUNT;
    if (!allocations[i].address) return;
    live_bytes[allocations[i].module] -= allocations[i].bytes;
    --live_count;
    /* Shift later entries back if their probe sequence crossed this slot. */
    while (1) {
        allocations[i].address = 0;
        size_t j = i;
        do {
            j = (j + 1) % LIVE_COUNT;
            if (!allocations[j].address) return;
        } while ((i - index_for(allocations[j].address)) % LIVE_COUNT >=
                 (j - index_for(allocations[j].address)) % LIVE_COUNT);
        allocations[i] = allocations[j];
        i = j;
    }
}

static void report_locked(void) {
    static time_t last;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec - last < 10) return;
    last = now.tv_sec;
    char line[280];
    int len = snprintf(line, sizeof line,
        "native malloc owners pid=%d nvidia=%llu wine=%llu vulkan=%llu shim=%llu other=%llu omitted=%llu\n",
        (int)getpid(), (unsigned long long)live_bytes[NVIDIA], (unsigned long long)live_bytes[WINE],
        (unsigned long long)live_bytes[VULKAN], (unsigned long long)live_bytes[SHIM],
        (unsigned long long)live_bytes[OTHER], (unsigned long long)omitted);
    if (len > 0 && (size_t)len < sizeof line) write(STDERR_FILENO, line, (size_t)len);
}

static void record(void *ptr, void *caller) {
    if (!profile || profiling || !ptr) return;
    size_t bytes = malloc_usable_size(ptr);
    if (bytes < LARGE_SIZE) return;
    profiling = 1;
    enum module module = module_for(caller);
    pthread_mutex_lock(&allocation_lock);
    track((uintptr_t)ptr, bytes, module);
    report_locked();
    pthread_mutex_unlock(&allocation_lock);
    profiling = 0;
}

void *malloc(size_t bytes) {
    void *ptr = __libc_malloc(bytes);
    int saved_errno = errno;
    record(ptr, __builtin_return_address(0));
    errno = saved_errno;
    return ptr;
}

void *calloc(size_t count, size_t bytes) {
    void *ptr = __libc_calloc(count, bytes);
    int saved_errno = errno;
    record(ptr, __builtin_return_address(0));
    errno = saved_errno;
    return ptr;
}

void free(void *ptr) {
    int saved_errno = errno;
    if (profile && !profiling && ptr && malloc_usable_size(ptr) >= LARGE_SIZE) {
        profiling = 1;
        pthread_mutex_lock(&allocation_lock);
        forget((uintptr_t)ptr);
        pthread_mutex_unlock(&allocation_lock);
        profiling = 0;
    }
    __libc_free(ptr);
    errno = saved_errno;
}

void *realloc(void *ptr, size_t bytes) {
    if (!profile || profiling || (bytes < LARGE_SIZE - 32 && (!ptr || malloc_usable_size(ptr) < LARGE_SIZE)))
        return __libc_realloc(ptr, bytes);
    int saved_errno = errno;
    profiling = 1;
    enum module module = module_for(__builtin_return_address(0));
    pthread_mutex_lock(&allocation_lock);
    errno = saved_errno;
    uintptr_t address = (uintptr_t)ptr;
    void *next = __libc_realloc(ptr, bytes);
    saved_errno = errno;
    if (next || !bytes) {
        if (address) forget(address);
        size_t actual = next ? malloc_usable_size(next) : 0;
        if (actual >= LARGE_SIZE) track((uintptr_t)next, actual, module);
        report_locked();
    }
    pthread_mutex_unlock(&allocation_lock);
    profiling = 0;
    errno = saved_errno;
    return next;
}
#endif
