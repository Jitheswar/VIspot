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
XDSP_ACCEPT(XDspSubmitCommand)
