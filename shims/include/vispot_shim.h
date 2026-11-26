/* VIspot PE shim common helpers (MIT OR Apache-2.0).
 *
 * Every Xbox-facing export uses the Windows x64 ABI (mingw default for PE).
 * Unimplemented exports log "vispot: UNIMPL dll!func" with the first four
 * integer-register arguments and the caller address, rate-limited per symbol
 * (1st, 2nd, 4th, 8th, ... call), then return a safe error value.
 */
#ifndef VISPOT_SHIM_H
#define VISPOT_SHIM_H

#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#define VS_E_NOTIMPL ((uint64_t)0x80004001u)
#define VS_E_FAIL ((uint64_t)0x80004005u)

/* VISPOT_SHIM_LOG=0 silences info logs; UNIMPL logs are always emitted. */
static inline int vs_verbose(void) {
    static volatile LONG cached = -1;
    if (cached < 0) {
        char buf[8];
        DWORD n = GetEnvironmentVariableA("VISPOT_SHIM_LOG", buf, sizeof buf);
        InterlockedExchange(&cached, (n == 1 && buf[0] == '0') ? 0 : 1);
    }
    return cached;
}

static inline void vs_vlog(const char *fmt, va_list ap) {
    char line[1024];
    int n = snprintf(line, sizeof line, "vispot[%04lx]: ", GetCurrentThreadId());
    if (n < 0) return;
    int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    if (m < 0) return;
    size_t len = (size_t)n + (size_t)m;
    if (len > sizeof line - 2) len = sizeof line - 2;
    line[len++] = '\n';
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)len, &w, NULL);
}

static inline void vs_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vs_vlog(fmt, ap);
    va_end(ap);
}

#define VS_INFO(...) do { if (vs_verbose()) vs_log(__VA_ARGS__); } while (0)

/* Returns nonzero when call number `n` (1-based) should be logged. */
static inline int vs_should_log(LONG n) { return (n & (n - 1)) == 0; }

#define VS_LOG_ONCE_PER_POW2(counter, ...) \
    do { LONG vs_n_ = InterlockedIncrement(&(counter)); \
         if (vs_should_log(vs_n_)) vs_log(__VA_ARGS__); } while (0)

/* Defines an exported stub `fn` that logs and returns `ret`. */
#define VS_STUB(dll, fn, ret)                                                        \
    __declspec(dllexport) uint64_t fn(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { \
        static volatile LONG calls;                                                   \
        LONG n = InterlockedIncrement(&calls);                                        \
        if (vs_should_log(n))                                                         \
            vs_log("UNIMPL %s!%s #%ld (%#llx, %#llx, %#llx, %#llx) caller=%p -> %#llx", \
                   dll, #fn, n, (unsigned long long)a, (unsigned long long)b,         \
                   (unsigned long long)c, (unsigned long long)d,                      \
                   __builtin_return_address(0), (unsigned long long)(ret));           \
        return (uint64_t)(ret);                                                       \
    }

#endif
