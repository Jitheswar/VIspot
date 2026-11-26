/* gameinput.dll shim (MIT OR Apache-2.0), clean-room.
 * Replaces Wine's builtin GameInput (whose GameInputCreate returns E_NOTIMPL).
 * The title imports ordinal #1 (GameInputCreate(IGameInput **)).
 * Phase 0: hand out a tracing IGameInput to map the methods the title uses. */
#include "vispot_shim.h"
#include "vs_tracer.h"

__declspec(dllexport) HRESULT GameInputCreate(void **out) {
    if (!out) return E_POINTER;
    vs_tracer *t = vs_tracer_new("gameinput.dll", "IGameInput");
    if (!t) return E_OUTOFMEMORY;
    *out = t;
    VS_INFO("gameinput: GameInputCreate -> tracer %p", (void *)t);
    return S_OK;
}
