/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VISPOT_XG_LAYOUT_H
#define VISPOT_XG_LAYOUT_H
#include "xg_xs.h"

enum { XG_MAX_MIPS = 15, XG_MAX_PLANES = 4, XG_LAYOUT_SWIZZLED = 0x100 };

struct XgMipLayout {
    uint64_t size_bytes, offset_bytes, slice_bytes;
    UINT pitch_pixels, pitch_bytes, alignment;
    UINT padded_width, padded_height, padded_depth;
    UINT width, height, width_pixels, height_pixels, depth;
    UINT samples, swizzle_mode;
    BYTE reserved[0x14];
    UINT slice_depth_elements, in_tail; // official SliceDepthElements, IsMipTail
    BYTE padding[8];
};

struct XgPlaneLayout {
    UINT usage;
    uint64_t size_bytes, slice_bytes, offset_bytes, alignment;
    UINT bytes_per_element, first_tail_mip, tail_mips;
    XgMipLayout mip[XG_MAX_MIPS];
};

struct XgResourceLayout {
    uint64_t size_bytes, alignment;
    UINT mips, planes;
    XgPlaneLayout plane[XG_MAX_PLANES];
    UINT dimension;
};

static_assert(sizeof(D3D12_RESOURCE_DESC) == 0x38);
static_assert(offsetof(D3D12_RESOURCE_DESC, Layout) == 0x2c);
static_assert(sizeof(XgMipLayout) == 0x70);
static_assert(offsetof(XgMipLayout, pitch_bytes) == 0x1c);
static_assert(offsetof(XgMipLayout, slice_bytes) == 0x10);
static_assert(offsetof(XgMipLayout, in_tail) == 0x64);
static_assert(sizeof(XgPlaneLayout) == 0x6c8);
static_assert(offsetof(XgResourceLayout, plane[0].mip) == 0x50);
static_assert(offsetof(XgResourceLayout, dimension) == 0x1b38);
static_assert(sizeof(XgResourceLayout) == 0x1b40);
#endif
