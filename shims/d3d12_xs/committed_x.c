/* ID3D12Device::CreateCommittedResourceX (MIT OR Apache-2.0).
 * GDKX d3d12_xs.h: (heap properties, heap flags, D3D12XBOX_RESOURCE_DESC,
 * initial state, clear value, riid, out). The Xbox desc is the desktop
 * D3D12_RESOURCE_DESC followed by D3D12XBOX_DCC_OPTIONS (two enums), which
 * has no desktop equivalent and is dropped. FidelityFX (Series S profile)
 * creates its targets through it. */
#include "vispot_shim.h"
#include "present.h"
#include "d3d12_xs_internal.h"

typedef struct {
    D3D12_RESOURCE_DESC desc;
    UINT dcc_compression_level, dcc_color_transform;
} xbox_resource_desc;
_Static_assert(sizeof(xbox_resource_desc) == 0x40, "D3D12XBOX_RESOURCE_DESC size");

static HRESULT WINAPI create_committed_resource_x(void *obj, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS flags,
                                                  const xbox_resource_desc *desc, D3D12_RESOURCE_STATES state,
                                                  const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out) {
    static volatile LONG calls;
    if (!desc) return E_INVALIDARG;
    HRESULT hr = dev_create_committed_resource(obj, hp, flags, &desc->desc, state, clear, iid, out);
    /* As for placed textures: some console UAV/RT formats (e.g. R9G9B9E5 UAV)
     * are not storage/attachment formats on the host; retry without them. */
    static const D3D12_RESOURCE_FLAGS drop[] = {D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_RESOURCE_DESC d = desc->desc;
    for (UINT i = 0; hr == E_INVALIDARG && i < 2; i++) {
        if (!(d.Flags & drop[i])) continue;
        d.Flags &= ~drop[i];
        hr = dev_create_committed_resource(obj, hp, flags, &d, state, clear, iid, out);
        vs_log("d3d12_xs: CreateCommittedResourceX fmt %d %llux%u: flags %#x unsupported by backend, retried with %#x -> %#lx",
               desc->desc.Format, (unsigned long long)d.Width, d.Height, (unsigned)desc->desc.Flags,
               (unsigned)d.Flags, (unsigned long)hr);
    }
    VS_LOG_ONCE_PER_POW2(calls, "d3d12_xs: CreateCommittedResourceX(dim=%d %llux%u fmt=%d flags=%#x dcc=%u/%u) -> %#lx",
                         desc->desc.Dimension, (unsigned long long)desc->desc.Width, desc->desc.Height,
                         desc->desc.Format, (unsigned)desc->desc.Flags, desc->dcc_compression_level,
                         desc->dcc_color_transform, (unsigned long)hr);
    return hr;
}

void committed_x_device_slots(void **slots) {
    slots[XS_CREATE_COMMITTED_RESOURCE_X] = (void *)create_committed_resource_x;
}
