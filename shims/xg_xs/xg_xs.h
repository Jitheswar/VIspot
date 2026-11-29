/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VISPOT_XG_XS_H
#define VISPOT_XG_XS_H

#include <d3d12.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VispotXGComputer VispotXGComputer;

/* Conservative interval containing one subresource's tiled bytes. Mips in
 * the same tail can share an interval. A volume can span disjoint blocks. */
HRESULT VispotXGSubresourceSpan(const VispotXGComputer *computer, UINT subresource,
                               uint64_t *offset, uint64_t *size);
BOOL VispotXGSubresourceTouches(const VispotXGComputer *computer, UINT subresource,
                                uint64_t begin, uint64_t end);
BOOL VispotXGSameLayout(const VispotXGComputer *a, const VispotXGComputer *b);

/* The computer retains the Xbox swizzle and mip/array placement. The source is
 * the complete backing allocation. Destination is one linear D3D subresource,
 * in texel-block order for BC formats. Pitch arguments are bytes. Buffers
 * must not overlap. Release the computer through vtable slot 1. */
HRESULT VispotXGDetileSubresource(const VispotXGComputer *computer, UINT plane,
                                UINT subresource, const void *src, size_t src_size,
                                void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch);

/* Inverse of VispotXGDetileSubresource: one linear subresource into the
 * complete tiled allocation `dst` (VIspot-internal; reports no title write). */
HRESULT VispotXGRetileSubresource(const VispotXGComputer *computer, UINT plane,
                                UINT subresource, const void *src, size_t src_size,
                                void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch);

#ifdef __cplusplus
}
#endif
#endif
