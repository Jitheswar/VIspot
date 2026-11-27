/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "vispot_shim.h"
#include "vs_texture_write.h"
#include "xg_layout.h"
#include "addrinterface.h"
#include "amdgpu_asic_addr.h"
#include "gfx10_gb_reg.h"

#include <algorithm>

namespace {

INIT_ONCE addr_once = INIT_ONCE_STATIC_INIT;
ADDR_HANDLE addr;

void *ADDR_API addr_alloc(const ADDR_ALLOCSYSMEM_INPUT *input) {
    return HeapAlloc(GetProcessHeap(), 0, input->sizeInBytes);
}

ADDR_E_RETURNCODE ADDR_API addr_free(const ADDR_FREESYSMEM_INPUT *input) {
    HeapFree(GetProcessHeap(), 0, input->pVirtAddr);
    return ADDR_OK;
}

BOOL CALLBACK init_addr(PINIT_ONCE, PVOID, PVOID *) {
    GB_ADDR_CONFIG_GFX10 config = {};
    config.bits.NUM_PIPES = 5;  // Series X: 32 pipes
    config.bits.NUM_PKRS = 3;   // Series X: 8 packers
    config.bits.MAX_COMPRESSED_FRAGS = 3;
    ADDR_CREATE_INPUT input = {};
    input.size = sizeof input;
    input.chipEngine = 0x0d;    // CIASICIDGFXENGINE_ARCTICISLAND
    input.chipFamily = FAMILY_NV;
    input.chipRevision = 0x28;  // Activate Gfx10.3 (Navi 21) equations.
    input.regValue.gbAddrConfig = config.u32All;
    input.callbacks.allocSysMem = addr_alloc;
    input.callbacks.freeSysMem = addr_free;
    input.createFlags.fillSizeFields = 1;
    ADDR_CREATE_OUTPUT output = {};
    output.size = sizeof output;
    if (AddrCreate(&input, &output) != ADDR_OK) return FALSE;
    addr = output.hLib;
    return TRUE;
}

struct Format {
    AddrFormat addr_format;
    UINT bytes, block_width, block_height;
    bool stencil; // depth formats with a separate 8-bit stencil plane (GFX10)
};

Format get_format(DXGI_FORMAT format) {
    // Use common AddrLib formats for equal-sized elements, preserving the
    // pixel-to-block conversion for BC and packed 4:2:2.
    const UINT f = format;
    if (f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT) return {ADDR_FMT_32_32_32_32, 16, 1, 1};
    // Depth/stencil: GFX10 stores depth as a 32-bit plane and stencil as its own
    // 8-bit plane (plane 0 described here; the stencil plane adds to the size).
    if (f >= DXGI_FORMAT_R32G8X24_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) return {ADDR_FMT_32, 4, 1, 1, true};
    if (f >= DXGI_FORMAT_R24G8_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) return {ADDR_FMT_32, 4, 1, 1, true};
    // Xbox-only DXGI extensions: 118 D16_UNORM_S8_UINT, 119 R16_UNORM_X8_TYPELESS,
    // 120 X16_TYPELESS_G8_UINT (16-bit depth plane + separate stencil plane).
    if (f >= 118 && f <= 120) return {ADDR_FMT_16, 2, 1, 1, true};
    if (f >= DXGI_FORMAT_R32G32B32_TYPELESS && f <= DXGI_FORMAT_R32G32B32_SINT) return {ADDR_FMT_32_32_32, 12, 1, 1};
    if (f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_R32G32_SINT) return {ADDR_FMT_32_32, 8, 1, 1};
    if ((f >= DXGI_FORMAT_R10G10B10A2_TYPELESS && f <= DXGI_FORMAT_R32_SINT) ||
        f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
        (f >= DXGI_FORMAT_B8G8R8A8_UNORM && f <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB))
        return {ADDR_FMT_32, 4, 1, 1};
    if ((f >= DXGI_FORMAT_R8G8_TYPELESS && f <= DXGI_FORMAT_R16_SINT) ||
        f == DXGI_FORMAT_B5G6R5_UNORM || f == DXGI_FORMAT_B5G5R5A1_UNORM ||
        f == DXGI_FORMAT_B4G4R4A4_UNORM)
        return {ADDR_FMT_16, 2, 1, 1};
    if (f >= DXGI_FORMAT_R8_TYPELESS && f <= DXGI_FORMAT_A8_UNORM) return {ADDR_FMT_8, 1, 1, 1};
    if (f == DXGI_FORMAT_R8G8_B8G8_UNORM || f == DXGI_FORMAT_G8R8_G8B8_UNORM || f == DXGI_FORMAT_YUY2) return {ADDR_FMT_GB_GR, 4, 2, 1};
    if (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) {
        UINT group = (f - DXGI_FORMAT_BC1_TYPELESS) / 3;
        return {static_cast<AddrFormat>(ADDR_FMT_BC1 + group),
                group == 0 || group == 3 ? 8u : 16u, 4, 4};
    }
    if (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB)
        return {f < DXGI_FORMAT_BC7_TYPELESS ? ADDR_FMT_BC6 : ADDR_FMT_BC7, 16, 4, 4};
    return {};
}

UINT mip_dim(UINT base, UINT mip) {
    return std::max(1u, base >> mip);
}

UINT div_round_up(UINT value, UINT divisor) {
    return value / divisor + (value % divisor != 0);
}

struct SeenLayout {
    SeenLayout *next;
    UINT dimension, format, layout;
};

void log_layout(const D3D12_RESOURCE_DESC &desc, UINT layout) {
    if (!vs_verbose()) return;
    static SRWLOCK lock = SRWLOCK_INIT;
    static SeenLayout *seen;
    AcquireSRWLockExclusive(&lock);
    for (SeenLayout *entry = seen; entry; entry = entry->next) {
        if (entry->dimension == desc.Dimension && entry->format == desc.Format && entry->layout == layout) {
            ReleaseSRWLockExclusive(&lock);
            return;
        }
    }
    auto *entry = static_cast<SeenLayout *>(HeapAlloc(GetProcessHeap(), 0, sizeof(SeenLayout)));
    if (entry) {
        *entry = {seen, desc.Dimension, desc.Format, layout};
        seen = entry;
    }
    ReleaseSRWLockExclusive(&lock);
    vs_log("xg_xs: format=%u layout=%#x dimension=%u first=%llux%ux%u mips=%u samples=%u flags=%#x",
           desc.Format, layout, desc.Dimension, static_cast<unsigned long long>(desc.Width),
           desc.Height, desc.DepthOrArraySize, desc.MipLevels, desc.SampleDesc.Count, desc.Flags);
}

HRESULT surface_input(const D3D12_RESOURCE_DESC &desc, Format format,
                      ADDR2_COMPUTE_SURFACE_INFO_INPUT &in) {
    if (desc.Dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
        desc.Dimension > D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        !desc.Width || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !desc.Height || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !desc.DepthOrArraySize || desc.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION ||
        desc.MipLevels > XG_MAX_MIPS || !desc.SampleDesc.Count ||
        desc.SampleDesc.Count > 8 || (desc.SampleDesc.Count & (desc.SampleDesc.Count - 1)))
        return E_INVALIDARG;
    if (!format.bytes) return E_NOTIMPL;
    if (!InitOnceExecuteOnce(&addr_once, init_addr, nullptr, nullptr)) return E_FAIL;

    in.size = sizeof in;
    in.resourceType = static_cast<AddrResourceType>(desc.Dimension - D3D12_RESOURCE_DIMENSION_TEXTURE1D);
    in.format = format.addr_format;
    in.width = static_cast<UINT>(desc.Width);
    in.height = in.resourceType == ADDR_RSRC_TEX_1D ? 1 : desc.Height;
    in.numSlices = desc.DepthOrArraySize;
    in.numMipLevels = desc.MipLevels;
    UINT depth = in.resourceType == ADDR_RSRC_TEX_3D ? in.numSlices : 1;
    UINT max_mips = 0;
    for (UINT extent = std::max({in.width, in.height, depth}); extent; extent >>= 1)
        ++max_mips;
    if (!in.numMipLevels) in.numMipLevels = max_mips;
    if (in.numMipLevels > max_mips) return E_INVALIDARG;
    in.numSamples = desc.SampleDesc.Count;
    in.numFrags = in.numSamples;
    in.flags.color = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    in.flags.depth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    in.flags.unordered = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    in.flags.texture = (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
    in.flags.noMetadata = 1; // Represent the texel plane only.
    in.flags.prt = desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
                   desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    return S_OK;
}

HRESULT select_swizzle(const D3D12_RESOURCE_DESC &desc, const ADDR2_COMPUTE_SURFACE_INFO_INPUT &in,
                       UINT flags, AddrSwizzleMode &mode) {
    const UINT layout = desc.Layout;
    if (layout >= XG_LAYOUT_SWIZZLED && layout < XG_LAYOUT_SWIZZLED + ADDR_SW_MAX_TYPE) {
        mode = static_cast<AddrSwizzleMode>(layout - XG_LAYOUT_SWIZZLED);
        return S_OK;
    }
    if (layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR || in.resourceType == ADDR_RSRC_TEX_1D ||
        in.format == ADDR_FMT_32_32_32) {
        mode = ADDR_SW_LINEAR;
        return S_OK;
    }
    if (layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) return E_NOTIMPL;
    ADDR2_GET_PREFERRED_SURF_SETTING_INPUT input = {};
    input.size = sizeof input;
    input.flags = in.flags;
    input.resourceType = in.resourceType;
    input.format = in.format;
    input.width = in.width;
    input.height = in.height;
    input.numSlices = in.numSlices;
    input.numMipLevels = in.numMipLevels;
    input.numSamples = in.numSamples;
    input.numFrags = in.numFrags;
    if (desc.Alignment <= UINT32_MAX) input.maxAlign = static_cast<UINT>(desc.Alignment);
    input.forbiddenBlock.linear = 1;
    if (!flags && !in.flags.prt) input.flags.opt4space = 1;
    ADDR2_GET_PREFERRED_SURF_SETTING_OUTPUT output = {};
    output.size = sizeof output;
    if (Addr2GetPreferredSurfaceSetting(addr, &input, &output) != ADDR_OK) return E_INVALIDARG;
    mode = output.swizzleMode;
    return S_OK;
}

} // namespace

struct VispotXGComputer {
    const void *const *vtbl;
    volatile LONG refs;
    uint64_t stencil_offset, stencil_size; // separate stencil plane (0 if none)
    ADDR2_COMPUTE_SURFACE_INFO_INPUT input;
    ADDR2_COMPUTE_SURFACE_INFO_OUTPUT surface;
    ADDR2_MIP_INFO mip[XG_MAX_MIPS];
    Format format;
    UINT dimension;
};

namespace {

bool is_volume(const VispotXGComputer *c) {
    return c->input.resourceType == ADDR_RSRC_TEX_3D;
}

UINT width_at(const VispotXGComputer *c, UINT mip) {
    return div_round_up(mip_dim(c->input.width, mip), c->format.block_width);
}

UINT height_at(const VispotXGComputer *c, UINT mip) {
    return div_round_up(mip_dim(c->input.height, mip), c->format.block_height);
}

UINT slices_at(const VispotXGComputer *c, UINT mip) {
    return is_volume(c) ? mip_dim(c->input.numSlices, mip) : c->input.numSlices;
}

ULONG add_ref(VispotXGComputer *c) {
    return InterlockedIncrement(&c->refs);
}

ULONG release(VispotXGComputer *c) {
    const LONG refs = InterlockedDecrement(&c->refs);
    if (!refs) HeapFree(GetProcessHeap(), 0, c);
    return refs;
}

HRESULT get_layout(const VispotXGComputer *c, XgResourceLayout *out) {
    if (!out) return E_POINTER;
    *out = {};
    out->size_bytes = c->surface.surfSize;
    out->alignment = c->surface.baseAlign;
    out->dimension = c->dimension;
    out->mips = c->input.numMipLevels;
    out->planes = 1;
    XgPlaneLayout &plane = out->plane[0];
    plane.size_bytes = out->size_bytes;
    plane.slice_bytes = c->surface.sliceSize;
    plane.first_tail_mip = c->surface.firstMipIdInTail;
    plane.tail_mips = out->mips - plane.first_tail_mip;
    plane.alignment = out->alignment;
    plane.bytes_per_element = c->format.bytes;
    plane.usage = c->input.flags.depth ? 7 : 1;
    const bool linear = c->input.swizzleMode == ADDR_SW_LINEAR ||
                        c->input.swizzleMode == ADDR_SW_LINEAR_GENERAL;
    if (linear) {
        plane.first_tail_mip = out->mips;
        plane.tail_mips = 0;
    }
    for (UINT level = 0; level < out->mips; ++level) {
        const ADDR2_MIP_INFO &mip = c->mip[level];
        XgMipLayout &layout = plane.mip[level];
        layout.offset_bytes = mip.offset;
        layout.in_tail = level >= plane.first_tail_mip;
        layout.element_planes = 1;
        layout.alignment = layout.in_tail ? 256 : c->surface.baseAlign;
        layout.width_pixels = mip_dim(c->input.width, level);
        layout.height_pixels = mip_dim(c->input.height, level);
        layout.width = width_at(c, level);
        layout.height = height_at(c, level);
        layout.depth = slices_at(c, level);
        layout.padded_width = c->format.bytes == 12 ? mip.pixelPitch : mip.pitch;
        layout.padded_height = mip.height;
        layout.padded_depth = is_volume(c) ? mip.depth : c->surface.numSlices;
        layout.pitch_pixels = mip.pixelPitch;
        layout.pitch_bytes = layout.padded_width * c->format.bytes;
        layout.samples = c->input.numSamples;
        layout.swizzle_mode = c->input.swizzleMode;
        layout.slice_bytes = static_cast<uint64_t>(layout.pitch_bytes) * mip.height * layout.samples;
        layout.size_bytes = layout.slice_bytes * layout.padded_depth;
    }
    return S_OK;
}

uint64_t resource_size(const VispotXGComputer *c) {
    return c->stencil_size ? c->stencil_offset + c->stencil_size : c->surface.surfSize;
}

uint64_t resource_alignment(const VispotXGComputer *c) { return c->surface.baseAlign; }

uint64_t mip_offset(const VispotXGComputer *c, UINT plane, UINT mip) {
    return plane || mip >= c->input.numMipLevels ? UINT64_MAX : c->mip[mip].offset;
}

uint64_t texel_offset(const VispotXGComputer *c, UINT plane, UINT mip, uint64_t x, UINT y,
                      UINT slice, UINT sample, UINT *bit_position) {
    if (bit_position) *bit_position = 0;
    if (plane || mip >= c->input.numMipLevels || x >= width_at(c, mip) ||
        y >= height_at(c, mip) || slice >= slices_at(c, mip) || sample >= c->input.numSamples)
        return UINT64_MAX;

    if (c->input.swizzleMode == ADDR_SW_LINEAR || c->input.swizzleMode == ADDR_SW_LINEAR_GENERAL) {
        uint64_t row_bytes = static_cast<uint64_t>(c->mip[mip].pitch) * (c->surface.bpp / 8);
        return c->mip[mip].offset + slice * c->surface.sliceSize + y * row_bytes + x * c->format.bytes;
    }
    ADDR2_COMPUTE_SURFACE_ADDRFROMCOORD_INPUT input = {};
    input.size = sizeof input;
    input.x = static_cast<UINT>(x);
    input.y = y;
    input.slice = slice;
    input.sample = sample;
    input.mipId = mip;
    input.swizzleMode = c->input.swizzleMode;
    input.flags = c->input.flags;
    input.resourceType = c->input.resourceType;
    input.bpp = c->surface.bpp;
    input.unalignedWidth = width_at(c, 0);
    input.unalignedHeight = height_at(c, 0);
    input.numSlices = c->input.numSlices;
    input.numMipLevels = c->input.numMipLevels;
    input.numSamples = c->input.numSamples;
    input.numFrags = c->input.numFrags;
    ADDR2_COMPUTE_SURFACE_ADDRFROMCOORD_OUTPUT out = {};
    out.size = sizeof out;
    if (Addr2ComputeSurfaceAddrFromCoord(addr, &input, &out) != ADDR_OK) return UINT64_MAX;
    if (bit_position) *bit_position = out.bitPosition;
    return out.addr;
}

HRESULT copy_subresource(const VispotXGComputer *c, UINT plane, UINT subresource,
                         void *tiled, size_t tiled_size, void *linear, size_t linear_size,
                         size_t row_pitch, size_t slice_pitch, bool detile) {
    if (!c || !tiled || !linear) return E_POINTER;
    if (plane || c->input.numSamples != 1) return E_NOTIMPL;
    if (tiled_size < c->surface.surfSize) return E_INVALIDARG;
    const UINT mip = subresource % c->input.numMipLevels;
    const UINT item = subresource / c->input.numMipLevels;
    const bool volume = is_volume(c);
    if (item >= (volume ? 1 : c->input.numSlices)) return E_INVALIDARG;
    const UINT width = width_at(c, mip);
    const UINT rows = height_at(c, mip);
    const UINT slices = volume ? slices_at(c, mip) : 1;
    const size_t row_bytes = static_cast<size_t>(width) * c->format.bytes;
    if (row_pitch < row_bytes || (rows > 1 && row_pitch > (SIZE_MAX - row_bytes) / (rows - 1)))
        return E_INVALIDARG;
    const size_t slice_bytes = row_pitch * (rows - 1) + row_bytes;
    if (slice_bytes > linear_size || (slices > 1 &&
        (slice_pitch < slice_bytes || slice_pitch > (linear_size - slice_bytes) / (slices - 1))))
        return E_INVALIDARG;

    const bool linear_mode = c->input.swizzleMode == ADDR_SW_LINEAR ||
                             c->input.swizzleMode == ADDR_SW_LINEAR_GENERAL;
    // AddrLib's block copy avoids recomputing the surface for every texel.
    // Keep the coordinate path for volumes (including interleaved mip tails).
    if (detile && !linear_mode && !volume) {
        ADDR2_COPY_MEMSURFACE_INPUT input = {};
        input.size = sizeof input;
        input.swizzleMode = c->input.swizzleMode;
        input.format = ADDR_FMT_INVALID;
        input.flags = c->input.flags;
        input.resourceType = c->input.resourceType;
        input.bpp = c->surface.bpp;
        input.unAlignedDims = {width_at(c, 0), height_at(c, 0), c->input.numSlices};
        input.numMipLevels = c->input.numMipLevels;
        input.numSamples = 1;
        input.pMappedSurface = tiled;
        ADDR2_COPY_MEMSURFACE_REGION region = {};
        region.size = sizeof region;
        region.slice = item;
        region.mipId = mip;
        region.copyDims = {width, rows, 1};
        region.pMem = linear;
        region.memRowPitch = row_pitch;
        region.memSlicePitch = slice_pitch;
        if (Addr2CopySurfaceToMem(addr, &input, &region, 1) == ADDR_OK) return S_OK;
    }
    const UINT step = linear_mode ? width : 1;
    const size_t bytes = linear_mode ? row_bytes : c->format.bytes;
    for (UINT z = 0; z < slices; ++z) {
        for (UINT y = 0; y < rows; ++y) {
            auto *row = static_cast<BYTE *>(linear) + z * slice_pitch + y * row_pitch;
            for (UINT x = 0; x < width; x += step) {
                uint64_t offset = texel_offset(c, plane, mip, x, y, volume ? z : item, 0, nullptr);
                if (offset > tiled_size || bytes > tiled_size - offset) return E_FAIL;
                auto *tile = static_cast<BYTE *>(tiled) + offset;
                if (detile) memcpy(row + x * c->format.bytes, tile, bytes);
                else memcpy(tile, row + x * c->format.bytes, bytes);
            }
        }
    }
    return S_OK;
}

HRESULT copy_into(const VispotXGComputer *c, void *dst, UINT plane, UINT subresource,
                  const void *src, UINT row_pitch, UINT slice_pitch) {
    HRESULT hr = copy_subresource(c, plane, subresource, dst, c->surface.surfSize,
                                  const_cast<void *>(src), SIZE_MAX, row_pitch, slice_pitch, false);
    static volatile LONG successes, failures;
    if (SUCCEEDED(hr)) {
        vs_notify_texture_subresource(dst, c, subresource);
        if (InterlockedIncrement(&successes) == 1)
            VS_INFO("xg_xs: CopyIntoSubresource succeeded layout=%#x row=%u slice=%u caller=%p",
                    XG_LAYOUT_SWIZZLED | c->input.swizzleMode, row_pitch, slice_pitch,
                    __builtin_return_address(0));
    } else {
        VS_LOG_ONCE_PER_POW2(failures, "%s xg_xs.dll!XGTextureAddressComputer::CopyIntoSubresource "
                             "plane=%u subresource=%u row=%u slice=%u -> %#lx",
                             hr == E_NOTIMPL ? "UNIMPL" : "error", plane, subresource, row_pitch,
                             slice_pitch, static_cast<unsigned long>(hr));
    }
    return hr;
}

HRESULT copy_from(const VispotXGComputer *c, void *dst, UINT plane, UINT subresource,
                  const void *src, UINT row_pitch, UINT slice_pitch) {
    HRESULT hr = copy_subresource(c, plane, subresource, const_cast<void *>(src), c->surface.surfSize,
                                  dst, SIZE_MAX, row_pitch, slice_pitch, true);
    if (hr == E_NOTIMPL) {
        static volatile LONG calls;
        VS_LOG_ONCE_PER_POW2(calls, "UNIMPL xg_xs.dll!XGTextureAddressComputer::CopyFromSubresource "
                            "plane=%u samples=%u", plane, c->input.numSamples);
    }
    return hr;
}

HRESULT get_tiling(const VispotXGComputer *c, UINT *tiles, D3D12_PACKED_MIP_INFO *packed,
                   D3D12_TILE_SHAPE *shape, UINT *count, UINT first, D3D12_SUBRESOURCE_TILING *out) {
    constexpr UINT tile_size = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    const uint64_t block_size = static_cast<uint64_t>(c->surface.blockWidth) * c->surface.blockHeight *
                               c->surface.blockSlices * c->format.bytes * c->input.numSamples;
    if (block_size != tile_size) {
        static volatile LONG calls;
        VS_LOG_ONCE_PER_POW2(calls, "UNIMPL xg_xs.dll!XGTextureAddressComputer::GetResourceTiling layout=%#x",
                             c->input.swizzleMode);
        return E_NOTIMPL;
    }

    const UINT mips = c->input.numMipLevels;
    const UINT standard = std::min(mips, c->surface.firstMipIdInTail);
    const UINT items = is_volume(c) ? 1 : c->input.numSlices;
    if (tiles) *tiles = static_cast<UINT>(c->surface.surfSize / tile_size);
    if (packed) {
        packed->NumStandardMips = static_cast<UINT8>(standard);
        packed->NumPackedMips = static_cast<UINT8>(mips - standard);
        packed->NumTilesForPackedMips = standard == mips ? 0 : items;
        packed->StartTileIndexInOverallResource =
            standard == mips ? 0 : static_cast<UINT>(c->mip[standard].macroBlockOffset / tile_size);
    }
    if (shape) {
        shape->WidthInTexels = c->surface.blockWidth * c->format.block_width;
        shape->HeightInTexels = c->surface.blockHeight * c->format.block_height;
        shape->DepthInTexels = c->surface.blockSlices;
    }
    if (count) {
        *count = first < mips * items ? std::min(*count, mips * items - first) : 0;
        if (*count && !out) return E_POINTER;
        for (UINT index = 0; index < *count; ++index) {
            const UINT sub = first + index;
            const UINT level = sub % mips;
            if (level >= standard) {
                out[index] = {0, 0, 0, D3D12_PACKED_TILE};
                continue;
            }
            const ADDR2_MIP_INFO &mip = c->mip[level];
            out[index] = {mip.pitch / c->surface.blockWidth,
                          static_cast<UINT16>(mip.height / c->surface.blockHeight),
                          static_cast<UINT16>(is_volume(c) ?
                              div_round_up(slices_at(c, level), c->surface.blockSlices) : 1),
                          static_cast<UINT>((sub / mips * c->surface.sliceSize + mip.macroBlockOffset) /
                                            tile_size)};
        }
    }
    return S_OK;
}

template <UINT Slot>
uint64_t unimplemented() {
    static volatile LONG calls;
    VS_LOG_ONCE_PER_POW2(calls, "UNIMPL xg_xs.dll!{XGTextureAddressComputer}[%u] caller=%p",
                         Slot, __builtin_return_address(0));
    return VS_E_NOTIMPL;
}

const void *const vtable[] = {
    reinterpret_cast<const void *>(add_ref), reinterpret_cast<const void *>(release),
    reinterpret_cast<const void *>(get_layout), reinterpret_cast<const void *>(resource_size),
    reinterpret_cast<const void *>(resource_alignment), reinterpret_cast<const void *>(mip_offset),
    reinterpret_cast<const void *>(texel_offset), reinterpret_cast<const void *>(unimplemented<7>),
    reinterpret_cast<const void *>(copy_into), reinterpret_cast<const void *>(copy_from),
    reinterpret_cast<const void *>(get_tiling),
};

HRESULT report_failure(volatile LONG &calls, const char *api, HRESULT hr,
                       const D3D12_RESOURCE_DESC &desc, void *caller) {
    VS_LOG_ONCE_PER_POW2(calls, "%s xg_xs.dll!%s dim=%u format=%u layout=%#x flags=%#x caller=%p -> %#lx",
                         hr == E_NOTIMPL ? "UNIMPL" : "error", api, desc.Dimension,
                         desc.Format, desc.Layout, desc.Flags, caller, static_cast<unsigned long>(hr));
    return hr;
}

} // namespace

extern "C" __declspec(dllexport) HRESULT XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC *desc,
                                                            UINT flags, UINT *layout) {
    if (!desc || !layout) return E_POINTER;
    ADDR2_COMPUTE_SURFACE_INFO_INPUT input = {};
    AddrSwizzleMode mode;
    HRESULT hr = surface_input(*desc, get_format(desc->Format), input);
    if (SUCCEEDED(hr)) hr = select_swizzle(*desc, input, flags, mode);
    static volatile LONG failures;
    if (FAILED(hr))
        return report_failure(failures, "XGSuggestSwizzleMode", hr, *desc, __builtin_return_address(0));
    *layout = XG_LAYOUT_SWIZZLED | mode;
    log_layout(*desc, *layout);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT XGCreateTextureComputer(const D3D12_RESOURCE_DESC *desc,
                                                               VispotXGComputer **out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_POINTER;
    const Format format = get_format(desc->Format);
    ADDR2_COMPUTE_SURFACE_INFO_INPUT input = {};
    HRESULT hr = surface_input(*desc, format, input);
    if (SUCCEEDED(hr)) hr = select_swizzle(*desc, input, 0, input.swizzleMode);
    static volatile LONG failures;
    if (FAILED(hr))
        return report_failure(failures, "XGCreateTextureComputer", hr, *desc, __builtin_return_address(0));

    auto *computer = static_cast<VispotXGComputer *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                              sizeof(VispotXGComputer)));
    if (!computer) return E_OUTOFMEMORY;
    computer->vtbl = vtable;
    computer->refs = 1;
    computer->input = input;
    computer->format = format;
    computer->dimension = desc->Dimension;
    computer->surface.size = sizeof computer->surface;
    computer->surface.pMipInfo = computer->mip;
    if (Addr2ComputeSurfaceInfo(addr, &input, &computer->surface) != ADDR_OK) {
        release(computer);
        return report_failure(failures, "XGCreateTextureComputer", E_INVALIDARG, *desc,
                              __builtin_return_address(0));
    }
    if (format.stencil) {
        ADDR2_COMPUTE_SURFACE_INFO_INPUT st = input;
        st.format = ADDR_FMT_8;
        st.flags.depth = 0;
        st.flags.stencil = 1;
        ADDR2_COMPUTE_SURFACE_INFO_OUTPUT so = {};
        so.size = sizeof so;
        if (Addr2ComputeSurfaceInfo(addr, &st, &so) == ADDR_OK) {
            const uint64_t a = so.baseAlign ? so.baseAlign : 256;
            computer->stencil_offset = (computer->surface.surfSize + a - 1) / a * a;
            computer->stencil_size = so.surfSize;
        }
    }
    log_layout(*desc, XG_LAYOUT_SWIZZLED | input.swizzleMode);
    *out = computer;
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT VispotXGDetileSubresource(
    const VispotXGComputer *computer, UINT plane, UINT subresource, const void *src, size_t src_size,
    void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch) {
    return copy_subresource(computer, plane, subresource, const_cast<void *>(src), src_size,
                            dst, dst_size, row_pitch, slice_pitch, true);
}

extern "C" __declspec(dllexport) HRESULT VispotXGSubresourceSpan(
    const VispotXGComputer *c, UINT subresource, uint64_t *offset, uint64_t *size) {
    if (!c || !offset || !size) return E_POINTER;
    if (c->format.stencil || c->input.flags.depth || c->input.numSamples != 1) return E_NOTIMPL;
    const UINT mips = c->input.numMipLevels, mip = subresource % mips, item = subresource / mips;
    const bool volume = is_volume(c);
    if (item >= (volume ? 1 : c->input.numSlices)) return E_INVALIDARG;
    if (volume) {
        *offset = 0;
        *size = c->surface.surfSize;
        return S_OK;
    }
    const bool linear = c->input.swizzleMode == ADDR_SW_LINEAR ||
                        c->input.swizzleMode == ADDR_SW_LINEAR_GENERAL;
    const auto start = [c, linear](UINT i) {
        return linear ? c->mip[i].offset : c->mip[i].macroBlockOffset;
    };
    // Do not depend on the ordering of mips. All members of an interleaved
    // tail share their macroblock's start.
    const uint64_t begin = start(mip);
    uint64_t end = c->surface.sliceSize;
    for (UINT i = 0; i < mips; ++i)
        if (start(i) > begin && start(i) < end) end = start(i);
    if (end <= begin) return E_FAIL;
    *offset = item * c->surface.sliceSize + begin;
    *size = end - begin;
    return S_OK;
}

extern "C" __declspec(dllexport) BOOL VispotXGSubresourceTouches(
    const VispotXGComputer *c, UINT subresource, uint64_t begin, uint64_t end) {
    uint64_t offset, size;
    if (begin >= end || FAILED(VispotXGSubresourceSpan(c, subresource, &offset, &size)) ||
        begin >= offset + size || end <= offset) return FALSE;
    if (begin <= offset && end >= offset + size) return TRUE;
    const UINT mip = subresource % c->input.numMipLevels;
    const UINT item = subresource / c->input.numMipLevels;
    const bool volume = is_volume(c);
    const UINT depth = volume ? slices_at(c, mip) : 1;
    const UINT rows = height_at(c, mip), width = width_at(c, mip);
    for (UINT z = 0; z < depth; ++z)
        for (UINT y = 0; y < rows; ++y)
            for (UINT x = 0; x < width; ++x) {
                const uint64_t byte = texel_offset(c, 0, mip, x, y, volume ? z : item, 0, nullptr);
                if (byte < end && begin < byte + c->format.bytes) return TRUE;
            }
    return FALSE;
}

extern "C" __declspec(dllexport) BOOL VispotXGSameLayout(const VispotXGComputer *a, const VispotXGComputer *b) {
    return a && b && a->input.swizzleMode == b->input.swizzleMode &&
           a->input.resourceType == b->input.resourceType && a->input.width == b->input.width &&
           a->input.height == b->input.height && a->input.numSlices == b->input.numSlices &&
           a->input.numMipLevels == b->input.numMipLevels && a->input.numSamples == b->input.numSamples &&
           a->format.bytes == b->format.bytes && a->format.block_width == b->format.block_width &&
           a->format.block_height == b->format.block_height && a->surface.sliceSize == b->surface.sliceSize &&
           a->surface.surfSize == b->surface.surfSize &&
           !memcmp(a->mip, b->mip, a->input.numMipLevels * sizeof(a->mip[0]));
}
