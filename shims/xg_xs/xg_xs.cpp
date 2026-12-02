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
    // VISPOT_XG_HARDWARE (XG_HARDWARE_VERSION, run.sh derives it from
    // VISPOT_CONSOLE): 4 = Lockhart (Series S), otherwise Anaconda (Series X).
    // Both match the official XG_XS texel addressing exactly (2D, all
    // swizzle modes, 8-128 bpp).
    char hardware[16] = {};
    const bool lockhart = GetEnvironmentVariableA("VISPOT_XG_HARDWARE", hardware, sizeof hardware) &&
                          strtoul(hardware, nullptr, 0) == 4;
    config.bits.NUM_PIPES = lockhart ? 3 : 5; // log2: Series S 8 pipes, Series X 32
    config.bits.NUM_PKRS = lockhart ? 2 : 3;  // log2: Series S 4 packers, Series X 8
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
    (void)flags; // XG_SUGGEST_SWIZZLE_MODE_FLAGS hints are not modelled
    // XG_XS's choice (differential test and title descs against the official
    // library, Anaconda): tiled 64 KiB layouts -> 64KB_D (depth 64KB_Z_X);
    // 2D depth -> 64KB_Z_X; render targets -> 64KB_R_X; 2D UAVs -> 64KB_R_X
    // above 64 KiB per slice, else 4KB_S_X; everything else -> 4KB_S.
    const bool tiled = layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
                       layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    const bool volume = in.resourceType == ADDR_RSRC_TEX_3D;
    const Format format = get_format(desc.Format);
    const uint64_t slice_bytes = static_cast<uint64_t>(div_round_up(in.width, format.block_width)) *
                                 div_round_up(in.height, format.block_height) * format.bytes;
    if (in.flags.depth && !volume) mode = ADDR_SW_64KB_Z_X;
    else if (tiled) mode = ADDR_SW_64KB_D;
    else if (in.flags.color) mode = ADDR_SW_64KB_R_X;
    else if (in.flags.unordered && !volume) mode = slice_bytes > 0x10000 ? ADDR_SW_64KB_R_X : ADDR_SW_4KB_S_X;
    else mode = ADDR_SW_4KB_S;
    return S_OK;
}

} // namespace

struct VispotXGComputer {
    const void *const *vtbl;
    volatile LONG refs;
};

struct XgSwizzleInfo {
    UINT32 equation, block_width, block_height, block_slices; // XG_SWIZZLE_PATTERN_INFO
};

// Implemented only inside the official DLL. Kept outside the anonymous
// namespace: there GCC proves no implementation exists and devirtualizes the
// calls to unreachable code.
// Mirrors the official XGTextureAddressComputer interface (xg_xs.h); x64 calls
// pass `this` first, as for our flat vtables.
struct XGOfficial {
    virtual ULONG AddRef() = 0;
    virtual ULONG Release() = 0;
    virtual HRESULT GetResourceLayout(XgResourceLayout *layout) = 0;
    virtual UINT64 GetResourceSizeBytes() = 0;
    virtual UINT64 GetResourceBaseAlignmentBytes() = 0;
    virtual UINT64 GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) = 0;
    virtual UINT64 GetTexelElementOffsetBytes(UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 z,
                                              UINT32 sample, UINT32 *bit) = 0;
    virtual HRESULT GetTexelCoordinate(UINT64 offset, UINT32 *plane, UINT32 *mip, UINT64 *x, UINT32 *y,
                                       UINT32 *z, UINT32 *sample) = 0;
    virtual HRESULT CopyIntoSubresource(void *tiled, UINT32 plane, UINT32 subresource, const void *linear,
                                        UINT32 row_pitch, UINT32 slice_pitch) = 0;
    virtual HRESULT CopyFromSubresource(void *linear, UINT32 plane, UINT32 subresource, UINT32 sample,
                                        const void *tiled, UINT32 row_pitch, UINT32 slice_pitch) = 0;
    virtual HRESULT GetResourceTiling(UINT32 *tiles, D3D12_PACKED_MIP_INFO *packed, D3D12_TILE_SHAPE *shape,
                                      UINT32 *count, UINT32 first, D3D12_SUBRESOURCE_TILING *out) = 0;
    virtual HRESULT GetTextureViewDescriptor(UINT32 plane, void *descriptor) = 0;
    virtual bool IsTiledResource() const = 0;
    virtual HRESULT GetSwizzlePatternInfo(UINT32 plane, XgSwizzleInfo *info) const = 0;
};


namespace {

// Clean-room computer: Gfx10.3 layouts through the pinned Mesa AddrLib.
struct CleanComputer : VispotXGComputer {
    uint64_t stencil_offset, stencil_size; // separate stencil plane (0 if none)
    ADDR2_COMPUTE_SURFACE_INFO_INPUT input;
    ADDR2_COMPUTE_SURFACE_INFO_OUTPUT surface;
    ADDR2_MIP_INFO mip[XG_MAX_MIPS];
    Format format;
    UINT dimension;
};

bool is_volume(const CleanComputer *c) {
    return c->input.resourceType == ADDR_RSRC_TEX_3D;
}

UINT width_at(const CleanComputer *c, UINT mip) {
    return div_round_up(mip_dim(c->input.width, mip), c->format.block_width);
}

UINT height_at(const CleanComputer *c, UINT mip) {
    return div_round_up(mip_dim(c->input.height, mip), c->format.block_height);
}

UINT slices_at(const CleanComputer *c, UINT mip) {
    return is_volume(c) ? mip_dim(c->input.numSlices, mip) : c->input.numSlices;
}

ULONG add_ref(CleanComputer *c) {
    return InterlockedIncrement(&c->refs);
}

ULONG release(CleanComputer *c) {
    const LONG refs = InterlockedDecrement(&c->refs);
    if (!refs) HeapFree(GetProcessHeap(), 0, c);
    return refs;
}

HRESULT get_layout(const CleanComputer *c, XgResourceLayout *out) {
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
        layout.slice_depth_elements = is_volume(c) ? c->surface.blockSlices : 1;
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

uint64_t resource_size(const CleanComputer *c) {
    return c->stencil_size ? c->stencil_offset + c->stencil_size : c->surface.surfSize;
}

uint64_t resource_alignment(const CleanComputer *c) { return c->surface.baseAlign; }

uint64_t mip_offset(const CleanComputer *c, UINT plane, UINT mip) {
    return plane || mip >= c->input.numMipLevels ? UINT64_MAX : c->mip[mip].offset;
}

uint64_t texel_offset(const CleanComputer *c, UINT plane, UINT mip, uint64_t x, UINT y,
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

HRESULT copy_subresource(const CleanComputer *c, UINT plane, UINT subresource,
                         void *tiled, size_t tiled_size, void *linear, size_t linear_size,
                         size_t row_pitch, size_t slice_pitch, bool detile, bool block_retile = false) {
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
    // VAR swizzles have no Gfx10.3 pattern: AddrLib's LUT copy then reads
    // garbage (title fault in HwlCopySurfaceToMem on Lockhart boots).
    const AddrSwizzleMode sw = c->input.swizzleMode;
    const UINT sw_index = static_cast<UINT>(sw); // XG_SWIZZLE_MODE numbering: VAR_* = 12-15, VAR_*_X = 28-31
    const bool var_mode = (sw_index >= 12 && sw_index <= 15) || (sw_index >= 28 && sw_index <= 31);
    // Detile: CopySurfaceToMem. Retile (CopyMemToSurface) only for VIspot's
    // own reclaim path, which verifies every byte; the title's
    // CopyIntoSubresource keeps the per-texel path.
    if ((detile || block_retile) && !linear_mode && !volume && !var_mode &&
        c->surface.equationIndex != ADDR_INVALID_EQUATION_INDEX) {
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
        if ((detile ? Addr2CopySurfaceToMem(addr, &input, &region, 1)
                    : Addr2CopyMemToSurface(addr, &input, &region, 1)) == ADDR_OK)
            return S_OK;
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

HRESULT copy_into(const CleanComputer *c, void *dst, UINT plane, UINT subresource,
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

// Official slot 9 takes a sample index ahead of the tiled base address.
HRESULT copy_from(const CleanComputer *c, void *dst, UINT plane, UINT subresource, UINT sample,
                  const void *src, UINT row_pitch, UINT slice_pitch) {
    HRESULT hr = sample ? E_NOTIMPL :
        copy_subresource(c, plane, subresource, const_cast<void *>(src), c->surface.surfSize,
                         dst, SIZE_MAX, row_pitch, slice_pitch, true);
    if (hr == E_NOTIMPL) {
        static volatile LONG calls;
        VS_LOG_ONCE_PER_POW2(calls, "UNIMPL xg_xs.dll!XGTextureAddressComputer::CopyFromSubresource "
                            "plane=%u sample=%u samples=%u", plane, sample, c->input.numSamples);
    }
    return hr;
}

HRESULT get_tiling(const CleanComputer *c, UINT *tiles, D3D12_PACKED_MIP_INFO *packed,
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

bool is_tiled(const CleanComputer *c) { return c->input.flags.prt; }

HRESULT swizzle_info(const CleanComputer *c, UINT plane, XgSwizzleInfo *out) {
    if (!out) return E_POINTER;
    if (plane) return E_INVALIDARG;
    *out = {c->surface.equationIndex, c->surface.blockWidth, c->surface.blockHeight, c->surface.blockSlices};
    return S_OK;
}

// Slot order follows the official XGTextureAddressComputer (xg_xs.h).
const void *const vtable[] = {
    reinterpret_cast<const void *>(add_ref), reinterpret_cast<const void *>(release),
    reinterpret_cast<const void *>(get_layout), reinterpret_cast<const void *>(resource_size),
    reinterpret_cast<const void *>(resource_alignment), reinterpret_cast<const void *>(mip_offset),
    reinterpret_cast<const void *>(texel_offset), reinterpret_cast<const void *>(unimplemented<7>),
    reinterpret_cast<const void *>(copy_into), reinterpret_cast<const void *>(copy_from),
    reinterpret_cast<const void *>(get_tiling), reinterpret_cast<const void *>(unimplemented<11>),
    reinterpret_cast<const void *>(is_tiled), reinterpret_cast<const void *>(swizzle_info),
};

HRESULT report_failure(volatile LONG &calls, const char *api, HRESULT hr,
                       const D3D12_RESOURCE_DESC &desc, void *caller) {
    VS_LOG_ONCE_PER_POW2(calls, "%s xg_xs.dll!%s dim=%u format=%u layout=%#x flags=%#x caller=%p -> %#lx",
                         hr == E_NOTIMPL ? "UNIMPL" : "error", api, desc.Dimension,
                         desc.Format, desc.Layout, desc.Flags, caller, static_cast<unsigned long>(hr));
    return hr;
}

HRESULT clean_suggest(const D3D12_RESOURCE_DESC &in, UINT flags, UINT *layout) {
    // As XG_XS: an extension (swizzle-mode) layout in the desc is ignored.
    D3D12_RESOURCE_DESC desc = in;
    if (static_cast<UINT>(desc.Layout) >= XG_LAYOUT_SWIZZLED || desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR)
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; // also ROW_MAJOR
    ADDR2_COMPUTE_SURFACE_INFO_INPUT input = {};
    AddrSwizzleMode mode;
    HRESULT hr = surface_input(desc, get_format(desc.Format), input);
    if (SUCCEEDED(hr)) hr = select_swizzle(desc, input, flags, mode);
    if (SUCCEEDED(hr)) *layout = XG_LAYOUT_SWIZZLED | mode;
    return hr;
}

HRESULT clean_create(const D3D12_RESOURCE_DESC &desc, CleanComputer **out) {
    *out = nullptr;
    const Format format = get_format(desc.Format);
    ADDR2_COMPUTE_SURFACE_INFO_INPUT input = {};
    HRESULT hr = surface_input(desc, format, input);
    if (SUCCEEDED(hr)) hr = select_swizzle(desc, input, 0, input.swizzleMode);
    if (FAILED(hr)) return hr;
    auto *computer = static_cast<CleanComputer *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                            sizeof(CleanComputer)));
    if (!computer) return E_OUTOFMEMORY;
    computer->vtbl = vtable;
    computer->refs = 1;
    computer->input = input;
    computer->format = format;
    computer->dimension = desc.Dimension;
    computer->surface.size = sizeof computer->surface;
    computer->surface.pMipInfo = computer->mip;
    if (Addr2ComputeSurfaceInfo(addr, &input, &computer->surface) != ADDR_OK) {
        release(computer);
        return E_INVALIDARG;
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
    *out = computer;
    return S_OK;
}

// ---------------------------------------------------------------------------
// Official GDKX XG library (owner-licensed PC devtools xg_xs.dll, never
// redistributed). VISPOT_XG_DLL names it; it must not resolve to this shim
// (same base name), so scripts/run.sh passes a renamed copy. Without it the
// clean-room AddrLib path above serves every call.

enum : UINT {
    XG_USAGE_DEFAULT = 1, XG_USAGE_LUMA = 5, XG_USAGE_CHROMA = 6, XG_USAGE_DEPTH = 7, XG_USAGE_STENCIL = 8,
    XG_HARDWARE_ANACONDA = 5,
};

bool data_usage(UINT usage) {
    return usage == XG_USAGE_DEFAULT || (usage >= XG_USAGE_LUMA && usage <= XG_USAGE_STENCIL);
}

INIT_ONCE official_once = INIT_ONCE_STATIC_INIT;
HRESULT (*official_create)(const D3D12_RESOURCE_DESC *, XGOfficial **);
HRESULT (*official_suggest)(const D3D12_RESOURCE_DESC *, UINT, UINT *);
bool diff_enabled, official_intern;
// VISPOT_XG_OFFICIAL=suggest|computer limits forwarding to one API (diagnostics).
bool official_suggest_on = true, official_computer_on = true;

UINT env_uint(const char *name, UINT fallback) {
    char buf[32];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
    return n && n < sizeof buf ? static_cast<UINT>(strtoul(buf, nullptr, 0)) : fallback;
}

BOOL CALLBACK load_official(PINIT_ONCE, PVOID, PVOID *) {
    char path[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableA("VISPOT_XG_DLL", path, sizeof path);
    if (!n || n >= sizeof path) return TRUE;
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&load_official), &self);
    HMODULE module = LoadLibraryExA(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module || module == self) {
        vs_log("xg_xs: official XG library %s unavailable (%s, error %lu); using clean-room layouts", path,
               module ? "resolved to this shim" : "load failed", GetLastError());
        return TRUE;
    }
    auto init = reinterpret_cast<HRESULT (*)()>(GetProcAddress(module, "XGInitializeLibrary"));
    auto hardware = reinterpret_cast<void (*)(UINT)>(GetProcAddress(module, "XGSetHardwareVersion"));
    auto create = reinterpret_cast<decltype(official_create)>(GetProcAddress(module, "XGCreateTextureComputer"));
    auto suggest = reinterpret_cast<decltype(official_suggest)>(GetProcAddress(module, "XGSuggestSwizzleMode"));
    if (!init || !hardware || !create || !suggest || FAILED(init())) {
        vs_log("xg_xs: official XG library %s lacks the expected exports; using clean-room layouts", path);
        FreeLibrary(module);
        return TRUE;
    }
    // XG_XS selects Anaconda (Series X) for unknown versions as well.
    const UINT version = env_uint("VISPOT_XG_HARDWARE", XG_HARDWARE_ANACONDA);
    hardware(version);
    official_create = create;
    official_suggest = suggest;
    diff_enabled = env_uint("VISPOT_XG_DIFF", 0) != 0;
    official_intern = env_uint("VISPOT_XG_INTERN", 1) != 0;
    char only[16] = {};
    if (GetEnvironmentVariableA("VISPOT_XG_OFFICIAL", only, sizeof only)) {
        official_suggest_on = !strcmp(only, "suggest");
        official_computer_on = !strcmp(only, "computer");
    }
    vs_log("xg_xs: layouts from official XG library %s (hardware version %u%s)", path, version,
           diff_enabled ? ", clean-room differential logging" : "");
    return TRUE;
}

bool official_available() {
    InitOnceExecuteOnce(&official_once, load_official, nullptr, nullptr);
    return official_create != nullptr;
}

// Wrapper around an official computer: the title sees the official methods;
// CopyIntoSubresource also reports the write to d3d12_xs.
// Immutable once constructed: interned by exact D3D12_RESOURCE_DESC so tens of
// thousands of placed textures sharing the same shape reuse one object instead
// of holding ~420-930 MiB of duplicate XGTextureAddressComputer instances.
struct OfficialComputer : VispotXGComputer {
    XGOfficial *xg;
    UINT data_plane[XG_MAX_PLANES], data_planes;
    uint64_t block_bytes[XG_MAX_PLANES]; // swizzle block per official plane (0: linear/unknown)
    bool metadata, depth_stencil;
    // Detile fast path: a clean-room (AddrLib) twin with the official
    // swizzle mode, used only after its layout is verified against this
    // computer (first detile). Official CopyFromSubresource is per texel.
    INIT_ONCE fast_once;
    CleanComputer *shadow;
    D3D12_RESOURCE_DESC desc;
    XgResourceLayout layout;
    OfficialComputer *cache_next;
    UINT cache_bucket;
    bool in_cache;
};

constexpr UINT OFFICIAL_CACHE_BUCKETS = 4096;
SRWLOCK official_cache_lock = SRWLOCK_INIT;
OfficialComputer *official_buckets[OFFICIAL_CACHE_BUCKETS];
volatile LONG official_cache_hits, official_cache_misses, official_cache_live;

bool desc_equal(const D3D12_RESOURCE_DESC &a, const D3D12_RESOURCE_DESC &b) {
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}

UINT desc_bucket(const D3D12_RESOURCE_DESC &d) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(d.Dimension);
    mix(d.Alignment);
    mix(d.Width);
    mix(d.Height);
    mix(d.DepthOrArraySize);
    mix(d.MipLevels);
    mix(d.Format);
    mix(d.SampleDesc.Count);
    mix(d.SampleDesc.Quality);
    mix(d.Layout);
    mix(d.Flags);
    return static_cast<UINT>((h ^ (h >> 32)) & (OFFICIAL_CACHE_BUCKETS - 1));
}

bool try_add_ref(OfficialComputer *c) {
    LONG r = c->refs;
    while (r > 0) {
        const LONG prev = InterlockedCompareExchange(&c->refs, r + 1, r);
        if (prev == r) return true;
        r = prev;
    }
    return false;
}

ULONG o_add_ref(OfficialComputer *c) { return InterlockedIncrement(&c->refs); }

ULONG o_release(OfficialComputer *c) {
    const LONG refs = InterlockedDecrement(&c->refs);
    if (!refs) {
        if (c->in_cache) {
            AcquireSRWLockExclusive(&official_cache_lock);
            OfficialComputer **pp = &official_buckets[c->cache_bucket];
            while (*pp && *pp != c) pp = &(*pp)->cache_next;
            if (*pp == c) {
                *pp = c->cache_next;
                InterlockedDecrement(&official_cache_live);
            }
            ReleaseSRWLockExclusive(&official_cache_lock);
        }
        c->xg->Release();
        if (c->shadow) release(c->shadow);
        HeapFree(GetProcessHeap(), 0, c);
    }
    return refs;
}

HRESULT o_layout(OfficialComputer *c, XgResourceLayout *out) { return c->xg->GetResourceLayout(out); }
uint64_t o_size(OfficialComputer *c) { return c->xg->GetResourceSizeBytes(); }
uint64_t o_alignment(OfficialComputer *c) { return c->xg->GetResourceBaseAlignmentBytes(); }
uint64_t o_mip_offset(OfficialComputer *c, UINT plane, UINT mip) { return c->xg->GetMipLevelOffsetBytes(plane, mip); }

uint64_t o_texel_offset(OfficialComputer *c, UINT plane, UINT mip, uint64_t x, UINT y, UINT z, UINT sample,
                        UINT *bit) {
    return c->xg->GetTexelElementOffsetBytes(plane, mip, x, y, z, sample, bit);
}

HRESULT o_coordinate(OfficialComputer *c, uint64_t offset, UINT *plane, UINT *mip, uint64_t *x, UINT *y,
                     UINT *z, UINT *sample) {
    return c->xg->GetTexelCoordinate(offset, plane, mip, x, y, z, sample);
}

HRESULT o_copy_into(OfficialComputer *c, void *dst, UINT plane, UINT subresource, const void *src,
                    UINT row_pitch, UINT slice_pitch) {
    HRESULT hr = c->xg->CopyIntoSubresource(dst, plane, subresource, src, row_pitch, slice_pitch);
    static volatile LONG successes, failures;
    if (SUCCEEDED(hr)) {
        vs_notify_texture_subresource(dst, c, subresource);
        if (InterlockedIncrement(&successes) == 1)
            VS_INFO("xg_xs: official CopyIntoSubresource succeeded plane=%u row=%u slice=%u caller=%p",
                    plane, row_pitch, slice_pitch, __builtin_return_address(0));
    } else {
        VS_LOG_ONCE_PER_POW2(failures, "error xg_xs.dll!XGTextureAddressComputer::CopyIntoSubresource "
                             "(official) plane=%u subresource=%u row=%u slice=%u -> %#lx", plane, subresource,
                             row_pitch, slice_pitch, static_cast<unsigned long>(hr));
    }
    return hr;
}

HRESULT o_copy_from(OfficialComputer *c, void *dst, UINT plane, UINT subresource, UINT sample, const void *src,
                    UINT row_pitch, UINT slice_pitch) {
    return c->xg->CopyFromSubresource(dst, plane, subresource, sample, src, row_pitch, slice_pitch);
}

HRESULT o_tiling(OfficialComputer *c, UINT *tiles, D3D12_PACKED_MIP_INFO *packed, D3D12_TILE_SHAPE *shape,
                 UINT *count, UINT first, D3D12_SUBRESOURCE_TILING *out) {
    return c->xg->GetResourceTiling(tiles, packed, shape, count, first, out);
}

HRESULT o_view(OfficialComputer *c, UINT plane, void *descriptor) {
    return c->xg->GetTextureViewDescriptor(plane, descriptor);
}

bool o_is_tiled(const OfficialComputer *c) { return c->xg->IsTiledResource(); }

HRESULT o_swizzle(const OfficialComputer *c, UINT plane, XgSwizzleInfo *info) {
    return c->xg->GetSwizzlePatternInfo(plane, info);
}

const void *const official_vtable[] = {
    reinterpret_cast<const void *>(o_add_ref), reinterpret_cast<const void *>(o_release),
    reinterpret_cast<const void *>(o_layout), reinterpret_cast<const void *>(o_size),
    reinterpret_cast<const void *>(o_alignment), reinterpret_cast<const void *>(o_mip_offset),
    reinterpret_cast<const void *>(o_texel_offset), reinterpret_cast<const void *>(o_coordinate),
    reinterpret_cast<const void *>(o_copy_into), reinterpret_cast<const void *>(o_copy_from),
    reinterpret_cast<const void *>(o_tiling), reinterpret_cast<const void *>(o_view),
    reinterpret_cast<const void *>(o_is_tiled), reinterpret_cast<const void *>(o_swizzle),
};

OfficialComputer *as_official(const VispotXGComputer *c) {
    return c && c->vtbl == official_vtable ? const_cast<OfficialComputer *>(static_cast<const OfficialComputer *>(c))
                                           : nullptr;
}

CleanComputer *as_clean(const VispotXGComputer *c) {
    return c && c->vtbl == vtable ? const_cast<CleanComputer *>(static_cast<const CleanComputer *>(c)) : nullptr;
}

HRESULT official_computer(const D3D12_RESOURCE_DESC &desc, OfficialComputer **out) {
    *out = nullptr;
    const UINT bucket = official_intern ? desc_bucket(desc) : 0;
    if (official_intern) {
        AcquireSRWLockShared(&official_cache_lock);
        for (OfficialComputer *e = official_buckets[bucket]; e; e = e->cache_next) {
            if (desc_equal(e->desc, desc) && try_add_ref(e)) {
                ReleaseSRWLockShared(&official_cache_lock);
                LONG h = InterlockedIncrement(&official_cache_hits);
                if (vs_should_log(h))
                    vs_log("xg_xs: official computer cache: %ld hits, %ld misses, %ld live",
                           h, (long)official_cache_misses, (long)official_cache_live);
                *out = e;
                return S_OK;
            }
        }
        ReleaseSRWLockShared(&official_cache_lock);
    }
    XGOfficial *xg = nullptr;
    HRESULT hr = official_create(&desc, &xg);
    if (FAILED(hr) || !xg) return FAILED(hr) ? hr : E_FAIL;
    auto *c = static_cast<OfficialComputer *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(OfficialComputer)));
    if (!c) {
        xg->Release();
        return E_OUTOFMEMORY;
    }
    c->vtbl = official_vtable;
    c->refs = 1;
    c->xg = xg;
    c->desc = desc;
    InitOnceInitialize(&c->fast_once);
    hr = xg->GetResourceLayout(&c->layout);
    if (FAILED(hr) || c->layout.planes > XG_MAX_PLANES || !c->layout.mips || c->layout.mips > XG_MAX_MIPS) {
        o_release(c);
        return FAILED(hr) ? hr : E_FAIL;
    }
    for (UINT p = 0; p < c->layout.planes; ++p) {
        const XgPlaneLayout &plane = c->layout.plane[p];
        if (!data_usage(plane.usage)) {
            c->metadata = true;
            continue;
        }
        if (plane.usage == XG_USAGE_DEPTH || plane.usage == XG_USAGE_STENCIL) c->depth_stencil = true;
        c->data_plane[c->data_planes++] = p;
        XgSwizzleInfo info = {};
        if (plane.mip[0].swizzle_mode && SUCCEEDED(xg->GetSwizzlePatternInfo(p, &info)))
            c->block_bytes[p] = static_cast<uint64_t>(info.block_width) * info.block_height * info.block_slices *
                                plane.bytes_per_element * std::max(1u, plane.mip[0].samples);
    }
    if (official_intern) {
        AcquireSRWLockExclusive(&official_cache_lock);
        for (OfficialComputer *e = official_buckets[bucket]; e; e = e->cache_next) {
            if (desc_equal(e->desc, desc) && try_add_ref(e)) {
                ReleaseSRWLockExclusive(&official_cache_lock);
                InterlockedIncrement(&official_cache_hits);
                o_release(c);
                *out = e;
                return S_OK;
            }
        }
        c->cache_bucket = bucket;
        c->cache_next = official_buckets[bucket];
        c->in_cache = true;
        official_buckets[bucket] = c;
        InterlockedIncrement(&official_cache_misses);
        InterlockedIncrement(&official_cache_live);
        ReleaseSRWLockExclusive(&official_cache_lock);
    }
    *out = c;
    return S_OK;
}

// ---- Vispot-only helpers on official computers -------------------------------

bool o_volume(const OfficialComputer *c) { return c->layout.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D; }

HRESULT o_span(const OfficialComputer *c, UINT subresource, uint64_t *offset, uint64_t *size) {
    // Colour metadata (CMASK/FMASK/DCC) is ignored, as on the clean-room path;
    // CPU writes through XG are uncompressed texels.
    if (c->depth_stencil || c->data_planes != 1) return E_NOTIMPL;
    const UINT index = c->data_plane[0];
    const XgPlaneLayout &plane = c->layout.plane[index];
    if (plane.mip[0].samples > 1) return E_NOTIMPL;
    const UINT mips = c->layout.mips, mip = subresource % mips, item = subresource / mips;
    const bool volume = o_volume(c);
    if (item >= (volume ? 1 : plane.mip[0].depth)) return E_INVALIDARG;
    if (volume) {
        *offset = plane.offset_bytes;
        *size = plane.size_bytes;
        return S_OK;
    }
    const uint64_t block = c->block_bytes[index];
    // Tail members align down to their shared swizzle block.
    const auto start = [&](UINT i) {
        const uint64_t at = plane.mip[i].offset_bytes;
        return block ? at / block * block : at;
    };
    const uint64_t begin = start(mip);
    uint64_t end = plane.slice_bytes;
    for (UINT i = 0; i < mips; ++i)
        if (start(i) > begin && start(i) < end) end = start(i);
    if (end <= begin) return E_FAIL;
    *offset = plane.offset_bytes + item * plane.slice_bytes + begin;
    *size = end - begin;
    return S_OK;
}

BOOL o_touches(const OfficialComputer *c, UINT subresource, uint64_t begin, uint64_t end) {
    uint64_t offset, size;
    if (begin >= end || FAILED(o_span(c, subresource, &offset, &size)) || begin >= offset + size || end <= offset)
        return FALSE;
    if (begin <= offset && end >= offset + size) return TRUE;
    const UINT index = c->data_plane[0];
    const XgPlaneLayout &plane = c->layout.plane[index];
    const UINT mip = subresource % c->layout.mips, item = subresource / c->layout.mips;
    const XgMipLayout &level = plane.mip[mip];
    const bool volume = o_volume(c);
    for (UINT z = 0; z < (volume ? level.depth : 1); ++z)
        for (UINT y = 0; y < level.height; ++y)
            for (UINT x = 0; x < level.width; ++x) {
                const uint64_t byte = c->xg->GetTexelElementOffsetBytes(index, mip, x, y, volume ? z : item, 0,
                                                                        nullptr);
                if (byte < end && begin < byte + plane.bytes_per_element) return TRUE;
            }
    return FALSE;
}

bool block_copy_mode(const CleanComputer *c) {
    const UINT mode = c->input.swizzleMode;
    const bool linear = mode == ADDR_SW_LINEAR || mode == ADDR_SW_LINEAR_GENERAL;
    const bool var = (mode >= 12 && mode <= 15) || (mode >= 28 && mode <= 31);
    return !is_volume(c) && c->input.numSamples == 1 &&
           (linear || (!var && c->surface.equationIndex != ADDR_INVALID_EQUATION_INDEX));
}

// Builds and verifies the clean-room twin; leaves c->shadow null when the
// official layout cannot be reproduced exactly.
BOOL CALLBACK build_shadow(PINIT_ONCE, PVOID param, PVOID *) {
    auto *c = static_cast<OfficialComputer *>(param);
    static volatile LONG fast, slow;
    const auto give_up = [&](const char *why, CleanComputer *twin) {
        if (twin) release(twin);
        VS_LOG_ONCE_PER_POW2(slow, "xg_xs: detile via official CopyFromSubresource (%s) fmt=%u %llux%u "
                             "layout=%#x [%ld slow, %ld fast]", why, c->desc.Format,
                             static_cast<unsigned long long>(c->desc.Width), c->desc.Height, c->desc.Layout,
                             static_cast<long>(slow), static_cast<long>(fast));
        return TRUE;
    };
    if (c->data_planes != 1 || c->depth_stencil) return give_up("planes", nullptr);
    const UINT index = c->data_plane[0];
    const XgPlaneLayout &plane = c->layout.plane[index];
    if (plane.offset_bytes || plane.mip[0].samples > 1 || o_volume(c)) return give_up("plane shape", nullptr);
    D3D12_RESOURCE_DESC desc = c->desc;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(XG_LAYOUT_SWIZZLED | plane.mip[0].swizzle_mode);
    desc.MipLevels = static_cast<UINT16>(c->layout.mips);
    CleanComputer *twin = nullptr;
    if (FAILED(clean_create(desc, &twin))) return give_up("no clean layout", nullptr);
    if (!block_copy_mode(twin)) return give_up("no block copy", twin);
    if (twin->input.numMipLevels != c->layout.mips || twin->format.bytes != plane.bytes_per_element ||
        twin->surface.sliceSize != plane.slice_bytes || twin->surface.surfSize > c->layout.size_bytes)
        return give_up("surface mismatch", twin);
    const UINT items = plane.mip[0].depth;
    for (UINT m = 0; m < c->layout.mips; ++m) {
        const XgMipLayout &level = plane.mip[m];
        if (twin->mip[m].offset != level.offset_bytes || width_at(twin, m) != level.width ||
            height_at(twin, m) != level.height)
            return give_up("mip mismatch", twin);
        const UINT w = level.width, h = level.height;
        const UINT xs[] = {0, 1 % w, w / 3, w / 2, w - 1}, ys[] = {0, 1 % h, h / 2, h - 1};
        const UINT zs[] = {0, items - 1};
        for (UINT z : zs)
            for (UINT y : ys)
                for (UINT x : xs) {
                    const uint64_t official = c->xg->GetTexelElementOffsetBytes(index, m, x, y, z, 0, nullptr);
                    if (official != texel_offset(twin, 0, m, x, y, z, 0, nullptr))
                        return give_up("texel mismatch", twin);
                }
    }
    c->shadow = twin;
    InterlockedIncrement(&fast);
    return TRUE;
}

HRESULT o_detile(const OfficialComputer *c, UINT plane, UINT subresource, const void *src, size_t src_size,
                 void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch) {
    if (!src || !dst) return E_POINTER;
    if (!plane && src_size >= c->layout.size_bytes) {
        auto *mutable_c = const_cast<OfficialComputer *>(c);
        InitOnceExecuteOnce(&mutable_c->fast_once, build_shadow, mutable_c, nullptr);
        if (c->shadow)
            return copy_subresource(c->shadow, 0, subresource, const_cast<void *>(src), src_size, dst, dst_size,
                                    row_pitch, slice_pitch, true);
    }
    if (plane >= c->data_planes) return E_INVALIDARG;
    const UINT index = c->data_plane[plane];
    const XgPlaneLayout &layout = c->layout.plane[index];
    if (layout.mip[0].samples > 1) return E_NOTIMPL;
    if (src_size < c->layout.size_bytes) return E_INVALIDARG;
    const UINT mips = c->layout.mips, mip = subresource % mips, item = subresource / mips;
    const bool volume = o_volume(c);
    const XgMipLayout &level = layout.mip[mip];
    if (item >= (volume ? 1 : level.depth)) return E_INVALIDARG;
    const UINT rows = level.height, slices = volume ? level.depth : 1;
    const size_t row_bytes = static_cast<size_t>(level.width) * layout.bytes_per_element;
    if (row_pitch < row_bytes || row_pitch > UINT32_MAX || slice_pitch > UINT32_MAX ||
        (rows > 1 && row_pitch > (SIZE_MAX - row_bytes) / (rows - 1)))
        return E_INVALIDARG;
    const size_t slice_bytes = row_pitch * (rows - 1) + row_bytes;
    if (slice_bytes > dst_size || (slices > 1 &&
        (slice_pitch < slice_bytes || slice_pitch > (dst_size - slice_bytes) / (slices - 1))))
        return E_INVALIDARG;
    return c->xg->CopyFromSubresource(dst, index, subresource, 0, src, static_cast<UINT>(row_pitch),
                                      static_cast<UINT>(slice_pitch));
}

// ---- Differential check: official vs clean-room ------------------------------

struct Text {
    char *buf;
    size_t size, used;
    void put(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!buf || used + 1 >= size) return;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf + used, size - used, fmt, ap);
        va_end(ap);
        if (n > 0) used = std::min(size - 1, used + static_cast<size_t>(n));
    }
};

using u64 = unsigned long long;

int compare_layouts(const D3D12_RESOURCE_DESC &d, Text &t) {
    t.put("fmt=%u dim=%u %llux%ux%u mips=%u layout=%#x flags=%#x:", d.Format, d.Dimension,
          static_cast<u64>(d.Width), d.Height, d.DepthOrArraySize, d.MipLevels, d.Layout, d.Flags);
    int diffs = 0;
    UINT os = 0, cs = 0;
    const HRESULT osh = official_suggest(&d, 0, &os), csh = clean_suggest(d, 0, &cs);
    if (FAILED(osh) != FAILED(csh) || (SUCCEEDED(osh) && os != cs)) {
        t.put(" suggest(official %#x/%#lx clean %#x/%#lx)", os, static_cast<unsigned long>(osh), cs,
              static_cast<unsigned long>(csh));
        ++diffs;
    }
    OfficialComputer *o = nullptr;
    CleanComputer *c = nullptr;
    const HRESULT ohr = official_computer(d, &o), chr = clean_create(d, &c);
    if (FAILED(ohr) || FAILED(chr)) {
        if (FAILED(ohr) != FAILED(chr)) {
            t.put(" create(official %#lx clean %#lx)", static_cast<unsigned long>(ohr), static_cast<unsigned long>(chr));
            ++diffs;
        } else {
            t.put(" both rejected (%#lx/%#lx)", static_cast<unsigned long>(ohr), static_cast<unsigned long>(chr));
        }
        if (o) o_release(o);
        if (c) release(c);
        return diffs;
    }
    static XgResourceLayout cl; // guarded by the caller's lock
    get_layout(c, &cl);
    const XgResourceLayout &ol = o->layout;
    const auto field = [&](const char *name, u64 official, u64 clean) {
        if (official == clean) return;
        t.put(" %s(%#llx/%#llx)", name, official, clean);
        ++diffs;
    };
    field("size", ol.size_bytes, resource_size(c));
    field("align", ol.alignment, c->surface.baseAlign);
    for (UINT p = 0; p < ol.planes; ++p)
        if (!data_usage(ol.plane[p].usage)) {
            t.put(" metadata-plane(usage=%u size=%#llx at %#llx)", ol.plane[p].usage,
                  static_cast<u64>(ol.plane[p].size_bytes), static_cast<u64>(ol.plane[p].offset_bytes));
            ++diffs;
        }
    if (!o->data_planes) {
        t.put(" no data plane");
        o_release(o);
        release(c);
        return diffs + 1;
    }
    const XgPlaneLayout &op = ol.plane[o->data_plane[0]], &cp = cl.plane[0];
    field("base", op.offset_bytes, 0);
    field("swizzle", op.mip[0].swizzle_mode, c->input.swizzleMode);
    field("mips", ol.mips, cl.mips);
    field("plane-size", op.size_bytes, c->surface.surfSize);
    field("slice", op.slice_bytes, cp.slice_bytes);
    field("bpe", op.bytes_per_element, cp.bytes_per_element);
    field("standard-mips", op.first_tail_mip, cp.first_tail_mip);
    UINT bad = 0;
    for (UINT m = 0; m < std::min(ol.mips, cl.mips); ++m) {
        const XgMipLayout &a = op.mip[m], &b = cp.mip[m];
        if (a.offset_bytes == b.offset_bytes && a.padded_width == b.padded_width &&
            a.padded_height == b.padded_height && a.pitch_bytes == b.pitch_bytes && a.width == b.width &&
            a.height == b.height && a.depth == b.depth)
            continue;
        if (!bad++)
            t.put(" mip%u(off %#llx/%#llx pad %ux%u/%ux%u pitch %u/%u el %ux%ux%u/%ux%ux%u)", m,
                  static_cast<u64>(a.offset_bytes), static_cast<u64>(b.offset_bytes), a.padded_width,
                  a.padded_height, b.padded_width, b.padded_height, a.pitch_bytes, b.pitch_bytes, a.width,
                  a.height, a.depth, b.width, b.height, b.depth);
    }
    if (bad) {
        t.put(" mips-differing=%u", bad);
        ++diffs;
    }
    // Sampled texel addresses decide whether differing metadata moves bytes.
    UINT texels = 0, wrong = 0;
    const bool volume = is_volume(c);
    for (UINT m = 0; m < std::min(ol.mips, cl.mips); ++m) {
        const XgMipLayout &a = op.mip[m];
        if (a.width != width_at(c, m) || a.height != height_at(c, m)) continue;
        const UINT depth = volume ? std::min(a.depth, slices_at(c, m)) : std::min(a.depth, c->input.numSlices);
        const UINT xs[] = {0, a.width / 3, a.width / 2, a.width - 1}, ys[] = {0, a.height / 2, a.height - 1};
        const UINT zs[] = {0, depth / 2, depth ? depth - 1 : 0};
        for (UINT z : zs)
            for (UINT y : ys)
                for (UINT x : xs) {
                    const uint64_t oa = o->xg->GetTexelElementOffsetBytes(o->data_plane[0], m, x, y, z, 0, nullptr);
                    const uint64_t ca = texel_offset(c, 0, m, x, y, z, 0, nullptr);
                    ++texels;
                    if (oa != ca && !wrong++)
                        t.put(" texel(mip%u %u,%u,%u %#llx/%#llx)", m, x, y, z, static_cast<u64>(oa),
                              static_cast<u64>(ca));
                }
    }
    if (wrong) {
        t.put(" texels-differing=%u/%u", wrong, texels);
        ++diffs;
    }
    bool stencil = false;
    for (UINT i = 0; i < o->data_planes; ++i) {
        const XgPlaneLayout &sp = ol.plane[o->data_plane[i]];
        if (sp.usage != XG_USAGE_STENCIL) continue;
        stencil = true;
        field("stencil-base", sp.offset_bytes, c->stencil_offset);
        field("stencil-size", sp.size_bytes, c->stencil_size);
    }
    if (!stencil && c->stencil_size) {
        t.put(" clean-only-stencil(%#llx)", static_cast<u64>(c->stencil_size));
        ++diffs;
    }
    o_release(o);
    release(c);
    return diffs;
}

struct SeenDesc {
    SeenDesc *next;
    D3D12_RESOURCE_DESC desc;
};

// VISPOT_XG_DIFF=1: compare every distinct title desc once and log mismatches.
void record_difference(const D3D12_RESOURCE_DESC &desc) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static SeenDesc *seen;
    static UINT unique, differing;
    AcquireSRWLockExclusive(&lock);
    for (SeenDesc *entry = seen; entry; entry = entry->next) {
        if (!memcmp(&entry->desc, &desc, sizeof desc)) {
            ReleaseSRWLockExclusive(&lock);
            return;
        }
    }
    if (unique < 4096) {
        auto *entry = static_cast<SeenDesc *>(HeapAlloc(GetProcessHeap(), 0, sizeof(SeenDesc)));
        if (entry) {
            entry->next = seen;
            entry->desc = desc;
            seen = entry;
        }
    }
    char line[900];
    Text text{line, sizeof line, 0};
    const int diffs = compare_layouts(desc, text);
    ++unique;
    if (diffs) {
        ++differing;
        vs_log("xg_xs: DIFF %s", line);
    }
    if (vs_should_log(static_cast<LONG>(unique)))
        vs_log("xg_xs: differential %u distinct descs, %u differ from clean-room", unique, differing);
    ReleaseSRWLockExclusive(&lock);
}

} // namespace

extern "C" __declspec(dllexport) HRESULT XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC *desc,
                                                            UINT flags, UINT *layout) {
    if (!desc || !layout) return E_POINTER;
    const bool official = official_available() && official_suggest_on;
    HRESULT hr = official ? official_suggest(desc, flags, layout) : clean_suggest(*desc, flags, layout);
    static volatile LONG failures;
    if (FAILED(hr))
        return report_failure(failures, official ? "XGSuggestSwizzleMode(official)" : "XGSuggestSwizzleMode", hr,
                              *desc, __builtin_return_address(0));
    if (official && diff_enabled) {
        UINT clean = 0;
        const HRESULT chr = clean_suggest(*desc, flags, &clean);
        static volatile LONG mismatches;
        if (FAILED(chr) || clean != *layout)
            VS_LOG_ONCE_PER_POW2(mismatches, "xg_xs: DIFF suggest fmt=%u dim=%u %llux%ux%u mips=%u layout=%#x "
                                 "flags=%#x hint=%#x: official %#x clean %#x/%#lx", desc->Format, desc->Dimension,
                                 static_cast<unsigned long long>(desc->Width), desc->Height, desc->DepthOrArraySize,
                                 desc->MipLevels, desc->Layout, desc->Flags, flags, *layout, clean,
                                 static_cast<unsigned long>(chr));
    }
    log_layout(*desc, *layout);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT XGCreateTextureComputer(const D3D12_RESOURCE_DESC *desc,
                                                               VispotXGComputer **out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_POINTER;
    static volatile LONG failures;
    HRESULT hr;
    if (official_available() && official_computer_on) {
        if (diff_enabled) record_difference(*desc);
        OfficialComputer *computer;
        hr = official_computer(*desc, &computer);
        if (FAILED(hr))
            return report_failure(failures, "XGCreateTextureComputer(official)", hr, *desc,
                                  __builtin_return_address(0));
        log_layout(*desc, XG_LAYOUT_SWIZZLED | computer->layout.plane[computer->data_planes ?
                                                   computer->data_plane[0] : 0].mip[0].swizzle_mode);
        *out = computer;
        return S_OK;
    }
    CleanComputer *computer;
    hr = clean_create(*desc, &computer);
    if (FAILED(hr))
        return report_failure(failures, "XGCreateTextureComputer", hr, *desc, __builtin_return_address(0));
    log_layout(*desc, XG_LAYOUT_SWIZZLED | computer->input.swizzleMode);
    *out = computer;
    return S_OK;
}

// Always the clean-room computer (tests and differential checks).
extern "C" __declspec(dllexport) HRESULT VispotXGCreateCleanRoomComputer(const D3D12_RESOURCE_DESC *desc,
                                                                       VispotXGComputer **out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_POINTER;
    CleanComputer *computer;
    HRESULT hr = clean_create(*desc, &computer);
    if (SUCCEEDED(hr)) *out = computer;
    return hr;
}

// -1 without the official library; otherwise the number of differing fields,
// described in `text`.
extern "C" __declspec(dllexport) int VispotXGCompareLayouts(const D3D12_RESOURCE_DESC *desc, char *text,
                                                            size_t size) {
    if (text && size) *text = 0;
    if (!desc || !official_available()) return -1;
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    Text out{text, size, 0};
    const int diffs = compare_layouts(*desc, out);
    ReleaseSRWLockExclusive(&lock);
    return diffs;
}

extern "C" __declspec(dllexport) BOOL VispotXGOfficialLayouts(void) { return official_available(); }

extern "C" __declspec(dllexport) HRESULT VispotXGDetileSubresource(
    const VispotXGComputer *computer, UINT plane, UINT subresource, const void *src, size_t src_size,
    void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch) {
    if (OfficialComputer *o = as_official(computer))
        return o_detile(o, plane, subresource, src, src_size, dst, dst_size, row_pitch, slice_pitch);
    CleanComputer *c = as_clean(computer);
    if (!c) return E_POINTER;
    return copy_subresource(c, plane, subresource, const_cast<void *>(src), src_size,
                            dst, dst_size, row_pitch, slice_pitch, true);
}

// Inverse of VispotXGDetileSubresource for VIspot-internal use (title-memory
// reclaim, texture_upload.c): writes one linear subresource into the tiled
// allocation. Unlike the title's CopyIntoSubresource it reports nothing to
// d3d12_xs (the destination is a private buffer, not title memory).
extern "C" __declspec(dllexport) HRESULT VispotXGRetileSubresource(
    const VispotXGComputer *computer, UINT plane, UINT subresource, const void *src, size_t src_size,
    void *dst, size_t dst_size, size_t row_pitch, size_t slice_pitch) {
    if (!src || !dst) return E_POINTER;
    if (OfficialComputer *o = as_official(computer)) {
        if (plane || dst_size < o->layout.size_bytes) return E_INVALIDARG;
        InitOnceExecuteOnce(&o->fast_once, build_shadow, o, nullptr);
        if (o->shadow)
            return copy_subresource(o->shadow, 0, subresource, dst, dst_size, const_cast<void *>(src), src_size,
                                    row_pitch, slice_pitch, false, true);
        if (row_pitch > UINT32_MAX || slice_pitch > UINT32_MAX) return E_INVALIDARG;
        return o->xg->CopyIntoSubresource(dst, o->data_plane[0], subresource, src, static_cast<UINT>(row_pitch),
                                          static_cast<UINT>(slice_pitch));
    }
    CleanComputer *c = as_clean(computer);
    if (!c) return E_POINTER;
    return copy_subresource(c, plane, subresource, dst, dst_size, const_cast<void *>(src), src_size,
                            row_pitch, slice_pitch, false, true);
}

extern "C" __declspec(dllexport) HRESULT VispotXGSubresourceSpan(
    const VispotXGComputer *computer, UINT subresource, uint64_t *offset, uint64_t *size) {
    if (!computer || !offset || !size) return E_POINTER;
    if (OfficialComputer *o = as_official(computer)) return o_span(o, subresource, offset, size);
    CleanComputer *c = as_clean(computer);
    if (!c) return E_POINTER;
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
    const VispotXGComputer *computer, UINT subresource, uint64_t begin, uint64_t end) {
    if (OfficialComputer *o = as_official(computer)) return o_touches(o, subresource, begin, end);
    CleanComputer *c = as_clean(computer);
    uint64_t offset, size;
    if (!c || begin >= end || FAILED(VispotXGSubresourceSpan(c, subresource, &offset, &size)) ||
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

extern "C" __declspec(dllexport) BOOL VispotXGSameLayout(const VispotXGComputer *x, const VispotXGComputer *y) {
    const OfficialComputer *oa = as_official(x), *ob = as_official(y);
    if (oa || ob) return oa && ob && !memcmp(&oa->layout, &ob->layout, sizeof oa->layout);
    const CleanComputer *a = as_clean(x), *b = as_clean(y);
    return a && b && a->input.swizzleMode == b->input.swizzleMode &&
           a->input.resourceType == b->input.resourceType && a->input.width == b->input.width &&
           a->input.height == b->input.height && a->input.numSlices == b->input.numSlices &&
           a->input.numMipLevels == b->input.numMipLevels && a->input.numSamples == b->input.numSamples &&
           a->format.bytes == b->format.bytes && a->format.block_width == b->format.block_width &&
           a->format.block_height == b->format.block_height && a->surface.sliceSize == b->surface.sliceSize &&
           a->surface.surfSize == b->surface.surfSize &&
           !memcmp(a->mip, b->mip, a->input.numMipLevels * sizeof(a->mip[0]));
}
