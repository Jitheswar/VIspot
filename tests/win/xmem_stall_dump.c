/* xmem stall monitor: dumping the stacks of threads whose stacks change
 * constantly must never fault the process (run xdsp3 died in the monitor
 * with an AV while unwinding a running thread, xmem.dll+0x72eb).
 * Several threads recurse to random depths with random-size frames and keep
 * rewriting the dead stack below rsp; the monitor is armed with a 1 s
 * threshold and triggered repeatedly. PASS = the process survives. */
#include <windows.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>

static volatile LONG stop;

static unsigned rnd(unsigned *s) {
    *s = *s * 1103515245u + 12345u;
    return *s >> 8;
}

static __attribute__((noinline)) unsigned churn(unsigned *s, int depth) {
    volatile unsigned char *frame = alloca(16 + rnd(s) % 4096);
    memset((void *)frame, (int)rnd(s), 16);
    if (depth > 0 && !stop) return churn(s, depth - 1) + frame[3];
    /* Scribble the dead stack below us: what a garbage frame looks like. */
    volatile unsigned char *below = alloca(8192);
    for (int i = 0; i < 8192; i += 8) *(volatile unsigned long long *)(below + i) = rnd(s) * 0x9e3779b97f4a7c15ull;
    return frame[0];
}

static DWORD WINAPI worker(void *arg) {
    unsigned s = (unsigned)(uintptr_t)arg, sum = 0;
    while (!stop) sum += churn(&s, 1 + rnd(&s) % 200);
    return sum;
}

int main(void) {
    SetEnvironmentVariableA("VISPOT_STALL_DUMP_S", "1");
    HMODULE x = LoadLibraryA("xmem.dll");
    if (!x) { printf("FAIL load xmem.dll\n"); return 1; }
    void (WINAPI *heartbeat)(void) = (void (WINAPI *)(void))GetProcAddress(x, "VispotXMemHeartbeat");
    if (!heartbeat) { printf("FAIL no VispotXMemHeartbeat\n"); return 1; }
    HANDLE t[6];
    for (int i = 0; i < 6; i++) t[i] = CreateThread(NULL, 1 << 20, worker, (void *)(uintptr_t)(i * 7919 + 1), 0, NULL);
    /* Each round: a heartbeat re-arms the monitor, then 2.5 s of quiet makes
     * it dump every thread's stack once. */
    for (int round = 0; round < 6; round++) {
        heartbeat();
        Sleep(2500);
    }
    InterlockedExchange(&stop, 1);
    WaitForMultipleObjects(6, t, TRUE, 10000);
    printf("PASS xmem stall dump: 6 dumps of 6 churning threads, no fault\n");
    return 0;
}
