/* xapu shim (MIT OR Apache-2.0).
 * XApu is the title's command channel to the audio processor (SHAPE/APU). There
 * is no audio coprocessor here; the channel is accepted so the title's software
 * mixer path can run. Title evidence: XApuConnect(&DAT_149ae9890, &DAT_149ae98a8,
 * &DAT_149ae8960) from 0x1443aee50, checked as an HRESULT. The out-parameters
 * receive distinct non-NULL handles. Commands and results are implemented as the
 * title's use of them is identified (first calls are logged with arguments). */
#include "vispot_shim.h"
#include <stdint.h>

static uint64_t handles[3] = {0x7a700001, 0x7a700002, 0x7a700003};

__declspec(dllexport) HRESULT WINAPI XApuConnect(uint64_t *a, uint64_t *b, uint64_t *c) {
    if (a) *a = handles[0];
    if (b) *b = handles[1];
    if (c) *c = handles[2];
    vs_log("xapu: XApuConnect(%p, %p, %p) -> S_OK (no audio processor; software mixing)", (void *)a, (void *)b,
           (void *)c);
    return S_OK;
}

VS_STUB("xapu.dll", XApuDisconnect, VS_E_NOTIMPL)
VS_STUB("xapu.dll", XApuEnqueueCommand, VS_E_NOTIMPL)
VS_STUB("xapu.dll", XApuDequeueResult, VS_E_NOTIMPL)

/* The caller uses this return value directly as a count. The software-only
 * channel has no pending APU results. */
__declspec(dllexport) UINT WINAPI XApuGetResultCount(uint64_t handle, UINT flags) {
    return 0;
}
