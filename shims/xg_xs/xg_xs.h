/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VISPOT_XG_XS_H
#define VISPOT_XG_XS_H

#include <d3d12.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VispotXGComputer VispotXGComputer;

/* The computer retains the Xbox swizzle and mip/array placement. The source is
 * the complete backing allocation. Destination is one linear D3D subresource,
 * in texel-block order for BC formats. Pitch arguments are bytes. Buffers
 * must not overlap. Release the computer through vtable slot 1. */
HRESULT VispotXGDetileSubresource(const VispotXGComputer *computer, UINT plane,
                                UINT subresource, const void *src, size_t src_size,
                                void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch);

#ifdef __cplusplus
}
#endif
#endif
