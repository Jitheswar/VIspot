/* chad shim (MIT OR Apache-2.0).
 * XDsp: the title's channel to the audio DSP. There is no audio DSP here; the
 * channel is accepted so the software mixer path runs. Title evidence:
 * XDspConnectWithMaximumStreamLimit(mem, memSize, streams, 0x80, 1, &handle)
 * from 0x145b52600, which requires exactly S_OK. Other calls accept and log
 * their first use with arguments until the title's use is identified. */
#include "vispot_shim.h"
#include <stdint.h>

static volatile LONG next_handle = 0x7d500000;

__declspec(dllexport) HRESULT WINAPI XDspConnectWithMaximumStreamLimit(void *mem, UINT32 size, UINT32 streams,
                                                                      UINT32 limit, UINT32 flags, uint64_t *out) {
    if (out) *out = (uint64_t)InterlockedIncrement(&next_handle);
    vs_log("chad: XDspConnectWithMaximumStreamLimit(mem=%p, size=%#x, streams=%u, limit=%u, flags=%#x) -> S_OK "
           "(no audio DSP)", mem, size, streams, limit, flags);
    return S_OK;
}

#define XDSP_ACCEPT(name)                                                                              \
    __declspec(dllexport) HRESULT WINAPI name(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {         \
        static volatile LONG seen;                                                                    \
        if (!InterlockedExchange(&seen, 1))                                                           \
            vs_log("chad: " #name " first call (%#llx, %#llx, %#llx, %#llx) -> S_OK", (unsigned long long)a, \
                   (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);              \
        return S_OK;                                                                                  \
    }
XDSP_ACCEPT(XDspActivate)
XDSP_ACCEPT(XDspDeactivate)
XDSP_ACCEPT(XDspDisconnect)

/* Accepting a command that nothing executes is not safe: at the first story
 * cutscene the title submits one (game+0x144e5acc0 state 4 -> 5), then reads
 * the DSP's completion block through a pointer that stays NULL and faults
 * (analysis/story-loading.md section 12.5). Unimplemented: logged; still
 * S_OK by default. VISPOT_XDSP_SUBMIT_FAIL=1 (diagnostics) refuses every
 * submission instead, so the title keeps its non-DSP path. */
__declspec(dllexport) HRESULT WINAPI XDspSubmitCommand(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    static volatile LONG seen;
    static int fail = -1;
    if (fail < 0) fail = GetEnvironmentVariableA("VISPOT_XDSP_SUBMIT_FAIL", NULL, 0) != 0;
    HRESULT hr = fail ? E_FAIL : S_OK;
    if (!InterlockedExchange(&seen, 1))
        vs_log("chad: UNIMPL XDspSubmitCommand first call (%#llx, %#llx, %#llx, %#llx) -> %#lx", (unsigned long long)a,
               (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, (unsigned long)hr);
    return hr;
}
