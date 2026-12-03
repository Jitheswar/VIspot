/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "../xg_layout.h"
#include "addrinterface.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using Suggest = HRESULT (*)(const D3D12_RESOURCE_DESC *, UINT, UINT *);
using Create = HRESULT (*)(const D3D12_RESOURCE_DESC *, VispotXGComputer **);
using Offset = uint64_t (*)(const VispotXGComputer *, UINT, UINT, uint64_t, UINT, UINT, UINT, UINT *);
using Layout = HRESULT (*)(const VispotXGComputer *, XgResourceLayout *);
using Copy = HRESULT (*)(const VispotXGComputer *, void *, UINT, UINT, const void *, UINT, UINT);
using CopyFrom = HRESULT (*)(const VispotXGComputer *, void *, UINT, UINT, UINT, const void *, UINT, UINT);
using Release = ULONG (*)(VispotXGComputer *);
using Tiling = HRESULT (*)(const VispotXGComputer *, UINT *, D3D12_PACKED_MIP_INFO *,
                           D3D12_TILE_SHAPE *, UINT *, UINT, D3D12_SUBRESOURCE_TILING *);

void *ADDR_API allocate(const ADDR_ALLOCSYSMEM_INPUT *input) { return malloc(input->sizeInBytes); }

ADDR_E_RETURNCODE ADDR_API deallocate(const ADDR_FREESYSMEM_INPUT *input) {
    free(input->pVirtAddr);
    return ADDR_OK;
}

struct Case {
    const char *name;
    D3D12_RESOURCE_DIMENSION dimension;
    DXGI_FORMAT format;
    AddrFormat reference_format;
    AddrSwizzleMode mode;
    UINT32 width, height;
    UINT16 slices, mips;
    UINT32 block, element_bytes;
};

void check(ADDR_HANDLE addr, const Case &test, Create create, decltype(&VispotXGDetileSubresource) detile) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = test.dimension;
    desc.Width = test.width;
    desc.Height = test.height;
    desc.DepthOrArraySize = test.slices;
    desc.MipLevels = test.mips;
    desc.Format = test.format;
    desc.SampleDesc.Count = 1;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(XG_LAYOUT_SWIZZLED | test.mode);

    ADDR2_MIP_INFO mips[XG_MAX_MIPS] = {};
    ADDR2_COMPUTE_SURFACE_INFO_INPUT in = {};
    in.size = sizeof in;
    in.flags.texture = in.flags.noMetadata = 1;
    in.swizzleMode = test.mode;
    in.resourceType = static_cast<AddrResourceType>(test.dimension - D3D12_RESOURCE_DIMENSION_TEXTURE1D);
    in.format = test.reference_format;
    in.width = test.width;
    in.height = test.height;
    in.numSlices = test.slices;
    in.numMipLevels = test.mips;
    in.numSamples = in.numFrags = 1;
    ADDR2_COMPUTE_SURFACE_INFO_OUTPUT ref = {};
    ref.size = sizeof ref;
    ref.pMipInfo = mips;
    assert(Addr2ComputeSurfaceInfo(addr, &in, &ref) == ADDR_OK);

    VispotXGComputer *computer = nullptr;
    assert(create(&desc, &computer) == S_OK && computer);
    auto vtable = *reinterpret_cast<void ***>(computer);
    auto layout = reinterpret_cast<Layout>(vtable[2]);
    auto offset = reinterpret_cast<Offset>(vtable[6]);
    auto copy_into = reinterpret_cast<Copy>(vtable[8]);
    auto copy_from = reinterpret_cast<CopyFrom>(vtable[9]);
    auto release = reinterpret_cast<Release>(vtable[1]);
    XgResourceLayout actual = {};
    assert(layout(computer, &actual) == S_OK);
    assert(actual.size_bytes == ref.surfSize && actual.alignment == ref.baseAlign);
    assert(actual.mips == test.mips && actual.planes == 1 && actual.dimension == test.dimension);
    assert(actual.plane[0].bytes_per_element == test.element_bytes);
    assert(actual.plane[0].slice_bytes == ref.sliceSize);
    auto size_bytes = reinterpret_cast<uint64_t (*)(const VispotXGComputer *)>(vtable[3]);
    auto alignment_bytes = reinterpret_cast<uint64_t (*)(const VispotXGComputer *)>(vtable[4]);
    auto mip_offset = reinterpret_cast<uint64_t (*)(const VispotXGComputer *, UINT, UINT)>(vtable[5]);
    assert(size_bytes(computer) == ref.surfSize && alignment_bytes(computer) == ref.baseAlign);
    assert(offset(computer, 0, 0, 1ull << 32, 0, 0, 0, nullptr) == UINT64_MAX);

    const bool volume = test.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    std::vector<BYTE> resource(actual.size_bytes, 0xa5);
    ADDR2_COMPUTE_SURFACE_ADDRFROMCOORD_INPUT coord = {};
    coord.size = sizeof coord;
    coord.swizzleMode = test.mode;
    coord.flags = in.flags;
    coord.resourceType = in.resourceType;
    coord.bpp = ref.bpp;
    coord.unalignedWidth = (test.width + test.block - 1) / test.block;
    coord.unalignedHeight = (test.height + test.block - 1) / test.block;
    coord.numSlices = test.slices;
    coord.numMipLevels = test.mips;
    coord.numSamples = coord.numFrags = 1;
    for (UINT item = 0; item < (volume ? 1 : test.slices); ++item) {
        for (UINT mip = 0; mip < test.mips; ++mip) {
            const UINT width = (std::max(1u, test.width >> mip) + test.block - 1) / test.block;
            const UINT rows = (std::max(1u, test.height >> mip) + test.block - 1) / test.block;
            const UINT depth = volume ? std::max(1u, static_cast<UINT>(test.slices) >> mip) : 1;
            const XgMipLayout &level = actual.plane[0].mip[mip];
            assert(level.width == width && level.height == rows);
            assert(level.depth == (volume ? depth : test.slices));
            assert(level.padded_width == mips[mip].pitch);
            assert(level.padded_height == mips[mip].height);
            assert(level.offset_bytes == mips[mip].offset);
            assert(mip_offset(computer, 0, mip) == level.offset_bytes);
            assert(level.pitch_bytes == mips[mip].pitch * test.element_bytes);
            assert(level.swizzle_mode == test.mode);

            UINT pitch = width * test.element_bytes + 13;
            UINT slice_pitch = pitch * rows + 19;
            UINT subresource = item * test.mips + mip;
            std::vector<BYTE> linear(slice_pitch * depth, 0);
            std::vector<BYTE> result(linear.size(), 0);
            for (UINT z = 0; z < depth; ++z)
                for (UINT y = 0; y < rows; ++y)
                    for (UINT x = 0; x < width * test.element_bytes; ++x)
                        linear[z * slice_pitch + y * pitch + x] =
                            static_cast<BYTE>(x * 17 + y * 7 + z * 11 + subresource * 13);
            assert(copy_into(computer, resource.data(), 0, subresource, linear.data(), pitch, slice_pitch) == S_OK);

            coord.mipId = mip;
            for (UINT z = 0; z < depth; ++z) {
                coord.slice = volume ? z : item;
                for (UINT y = 0; y < rows; ++y) {
                    coord.y = y;
                    for (UINT x = 0; x < width; ++x) {
                        coord.x = x;
                        ADDR2_COMPUTE_SURFACE_ADDRFROMCOORD_OUTPUT reference = {};
                        reference.size = sizeof reference;
                        assert(Addr2ComputeSurfaceAddrFromCoord(addr, &coord, &reference) == ADDR_OK);
                        uint64_t actual_offset = offset(computer, 0, mip, x, y, coord.slice, 0, nullptr);
                        assert(actual_offset == reference.addr && actual_offset + test.element_bytes <= resource.size());
                        assert(memcmp(resource.data() + actual_offset,
                                      linear.data() + z * slice_pitch + y * pitch + x * test.element_bytes,
                                      test.element_bytes) == 0);
                    }
                }
            }
            assert(copy_from(computer, result.data(), 0, subresource, 0, resource.data(), pitch, slice_pitch) == S_OK);
            assert(linear == result);
            std::fill(result.begin(), result.end(), 0);
            assert(detile(computer, 0, subresource, resource.data(), resource.size() - 1,
                          result.data(), result.size(), pitch, slice_pitch) == E_INVALIDARG);
            assert(detile(computer, 0, subresource, resource.data(), resource.size(),
                          result.data(), result.size(), pitch, slice_pitch) == S_OK);
            assert(linear == result);
        }
    }
    constexpr UINT tile_bytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    if (!volume && ref.baseAlign == tile_bytes) {
        auto tiling = reinterpret_cast<Tiling>(vtable[10]);
        UINT total = 0;
        D3D12_PACKED_MIP_INFO packed = {};
        D3D12_TILE_SHAPE shape = {};
        UINT count = 1;
        D3D12_SUBRESOURCE_TILING sub = {};
        assert(tiling(computer, &total, &packed, &shape, &count, 0, &sub) == S_OK);
        assert(total == ref.surfSize / tile_bytes && count == 1);
        assert(packed.NumStandardMips == ref.firstMipIdInTail);
        assert(packed.NumPackedMips == test.mips - ref.firstMipIdInTail);
        assert(shape.WidthInTexels == ref.blockWidth * test.block);
        assert(shape.HeightInTexels == ref.blockHeight * test.block);
        assert(shape.DepthInTexels == ref.blockSlices);
        if (packed.NumStandardMips) {
            assert(sub.WidthInTiles == mips[0].pitch / ref.blockWidth);
            assert(sub.HeightInTiles == mips[0].height / ref.blockHeight);
            assert(sub.DepthInTiles == 1 && sub.StartTileIndexInOverallResource == mips[0].macroBlockOffset / tile_bytes);
        } else {
            assert(sub.StartTileIndexInOverallResource == D3D12_PACKED_TILE);
        }
    }
    assert(release(computer) == 0);
    printf("PASS %s\n", test.name);
}

D3D12_RESOURCE_DESC make_desc(UINT dimension, UINT format, UINT width, UINT height, UINT depth, UINT mips,
                              UINT layout, UINT flags) {
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = static_cast<D3D12_RESOURCE_DIMENSION>(dimension);
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = static_cast<UINT16>(depth);
    d.MipLevels = static_cast<UINT16>(mips);
    d.Format = static_cast<DXGI_FORMAT>(format);
    d.SampleDesc.Count = 1;
    d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
    d.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return d;
}

// Forwarded computers: official CopyIntoSubresource, then our Vispot helpers
// (detile, span, touches) must agree with the official texel addressing.
void forwarded(const D3D12_RESOURCE_DESC &desc, Create create, decltype(&VispotXGDetileSubresource) detile,
               decltype(&VispotXGSubresourceSpan) span, decltype(&VispotXGSubresourceTouches) touches,
               decltype(&VispotXGSameLayout) same) {
    VispotXGComputer *computer = nullptr, *twin = nullptr;
    assert(create(&desc, &computer) == S_OK && create(&desc, &twin) == S_OK);
    assert(same(computer, twin));
    void **vt = *reinterpret_cast<void ***>(computer);
    auto layout = reinterpret_cast<Layout>(vt[2]);
    auto offset = reinterpret_cast<Offset>(vt[6]);
    auto copy_into = reinterpret_cast<Copy>(vt[8]);
    auto copy_from = reinterpret_cast<CopyFrom>(vt[9]);
    static XgResourceLayout l;
    assert(layout(computer, &l) == S_OK && l.planes == 1);
    const XgPlaneLayout &plane = l.plane[0];
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT bpe = plane.bytes_per_element;
    std::vector<BYTE> resource(l.size_bytes, 0x5a);
    const UINT items = volume ? 1 : desc.DepthOrArraySize;
    for (UINT item = 0; item < items; ++item) {
        for (UINT mip = 0; mip < l.mips; ++mip) {
            const XgMipLayout &level = plane.mip[mip];
            const UINT depth = volume ? level.depth : 1, sub = item * l.mips + mip;
            const UINT pitch = level.width * bpe + 7, slice_pitch = pitch * level.height + 5;
            std::vector<BYTE> linear(static_cast<size_t>(slice_pitch) * depth), out(linear.size());
            for (size_t i = 0; i < linear.size(); ++i) linear[i] = static_cast<BYTE>(i * 31 + sub * 7 + 1);
            assert(copy_into(computer, resource.data(), 0, sub, linear.data(), pitch, slice_pitch) == S_OK);
            assert(detile(computer, 0, sub, resource.data(), resource.size(), out.data(), out.size(), pitch,
                          slice_pitch) == S_OK);
            std::vector<BYTE> back(linear.size());
            assert(copy_from(computer, back.data(), 0, sub, 0, resource.data(), pitch, slice_pitch) == S_OK);
            uint64_t begin = 0, size = 0;
            assert(span(computer, sub, &begin, &size) == S_OK && begin + size <= resource.size());
            for (UINT z = 0; z < depth; ++z)
                for (UINT y = 0; y < level.height; ++y) {
                    const size_t row = static_cast<size_t>(z) * slice_pitch + static_cast<size_t>(y) * pitch;
                    assert(!memcmp(out.data() + row, linear.data() + row, level.width * bpe));
                    assert(!memcmp(back.data() + row, linear.data() + row, level.width * bpe));
                    for (UINT x = 0; x < level.width; ++x) {
                        const uint64_t at = offset(computer, 0, mip, x, y, volume ? z : item, 0, nullptr);
                        assert(at >= begin && at + bpe <= begin + size);
                        if ((x + y + z) % 61 == 0) assert(touches(computer, sub, at, at + 1));
                    }
                }
        }
    }
    reinterpret_cast<Release>(vt[1])(twin);
    assert(reinterpret_cast<Release>(vt[1])(computer) == 0);
    printf("PASS official forwarded fmt=%u dim=%u %llux%ux%u mips=%u layout=%#x\n", desc.Format, desc.Dimension,
           static_cast<unsigned long long>(desc.Width), desc.Height, desc.DepthOrArraySize, l.mips, desc.Layout);
}

void official(HMODULE dll, Create create, decltype(&VispotXGDetileSubresource) detile) {
    auto available = reinterpret_cast<BOOL (*)()>(GetProcAddress(dll, "VispotXGOfficialLayouts"));
    auto compare = reinterpret_cast<int (*)(const D3D12_RESOURCE_DESC *, char *, size_t)>(
        GetProcAddress(dll, "VispotXGCompareLayouts"));
    auto span = reinterpret_cast<decltype(&VispotXGSubresourceSpan)>(GetProcAddress(dll, "VispotXGSubresourceSpan"));
    auto touches = reinterpret_cast<decltype(&VispotXGSubresourceTouches)>(
        GetProcAddress(dll, "VispotXGSubresourceTouches"));
    auto same = reinterpret_cast<decltype(&VispotXGSameLayout)>(GetProcAddress(dll, "VispotXGSameLayout"));
    assert(available && compare && span && touches && same);
    if (!available()) {
        printf("SKIP official XG: VISPOT_XG_DLL unset or not loadable\n");
        return;
    }
    // Differential matrix: official layout vs clean-room layout. Differences
    // are reported, not asserted (the official library is the reference).
    const UINT formats[] = {2, 6, 10, 16, 24, 26, 28, 29, 35, 41, 49, 54, 56, 61, 65, 85, 87, 71, 74, 77, 80,
                            83, 95, 98, 40, 55, 45, 20, 19, 44, 118, 119, 120};
    struct Shape { UINT dimension, width, height, depth, mips, flags; } shapes[] = {
        {2, 193, 1, 3, 0, 0},           {3, 1, 1, 1, 1, 0},             {3, 37, 29, 1, 4, 0},
        {3, 256, 256, 1, 0, 0},         {3, 1024, 512, 6, 0, 0},        {3, 1920, 1080, 1, 1, 1},
        {3, 2560, 1440, 1, 1, 2},       {3, 2560, 1440, 1, 1, 0x300002}, {3, 640, 360, 1, 1, 4},
        {3, 4096, 4096, 1, 13, 0},      {4, 39, 21, 9, 4, 0},           {4, 128, 128, 64, 0, 4},
    };
    const UINT layouts[] = {0, 1, 2, 0x100, 0x101, 0x102, 0x105, 0x106, 0x109, 0x10a, 0x118, 0x119, 0x11a};
    UINT total = 0, differ = 0, rejected = 0;
    char text[900];
    for (UINT format : formats)
        for (const Shape &s : shapes)
            for (UINT layout : layouts) {
                D3D12_RESOURCE_DESC d = make_desc(s.dimension, format, s.width, s.height, s.depth, s.mips, layout,
                                                  s.flags);
                const int n = compare(&d, text, sizeof text);
                assert(n >= 0);
                ++total;
                if (strstr(text, "both rejected")) ++rejected;
                if (n) {
                    ++differ;
                    printf("DIFF %s\n", text);
                }
            }
    printf("differential: %u descs, %u differ, %u rejected by both\n", total, differ, rejected);

    const D3D12_RESOURCE_DESC cases[] = {
        make_desc(3, 28, 37, 29, 1, 4, 0x102, 0),   make_desc(3, 71, 257, 135, 2, 7, 0x109, 0),
        make_desc(3, 98, 259, 133, 3, 7, 0x11a, 0), make_desc(3, 77, 1024, 1024, 1, 0, 0, 0),
        make_desc(3, 61, 256, 128, 1, 1, 0, 0x300000), make_desc(3, 10, 300, 200, 6, 0, 0, 0),
        make_desc(4, 28, 39, 21, 9, 4, 0x105, 0),   make_desc(3, 28, 77, 33, 1, 3, 0x100, 0),
        make_desc(3, DXGI_FORMAT_R16_UNORM, 64, 64, 32, 1, 0x105, 0x300000),
    };
    for (const D3D12_RESOURCE_DESC &d : cases) forwarded(d, create, detile, span, touches, same);
}

} // namespace

int main(int argc, char **argv) {
    // Official and clean-room paths share VISPOT_XG_HARDWARE: argv[1] (default
    // 5, Anaconda; 4 = Lockhart). The AddrLib reference below models Anaconda.
    const char *hardware = argc > 1 ? argv[1] : "5";
    SetEnvironmentVariableA("VISPOT_XG_HARDWARE", hardware);
    const bool anaconda = strcmp(hardware, "5") == 0;
    HMODULE dll = LoadLibraryW(L"xg_xs.dll");
    assert(dll);
    auto suggest = reinterpret_cast<Suggest>(GetProcAddress(dll, "XGSuggestSwizzleMode"));
    auto create = reinterpret_cast<Create>(GetProcAddress(dll, "XGCreateTextureComputer"));
    // AddrLib comparisons always exercise the clean-room path, official XG or not.
    auto clean = reinterpret_cast<Create>(GetProcAddress(dll, "VispotXGCreateCleanRoomComputer"));
    auto detile = reinterpret_cast<decltype(&VispotXGDetileSubresource)>(
        GetProcAddress(dll, "VispotXGDetileSubresource"));
    assert(suggest && create && clean && detile);

    ADDR_CREATE_INPUT ci = {};
    ci.size = sizeof ci;
    ci.chipEngine = 0x0d;
    ci.chipFamily = 0x8f;
    ci.chipRevision = 0x28;
    ci.regValue.gbAddrConfig = 0x3c5;
    ci.callbacks.allocSysMem = allocate;
    ci.callbacks.freeSysMem = deallocate;
    ci.createFlags.fillSizeFields = 1;
    ADDR_CREATE_OUTPUT co = {};
    co.size = sizeof co;
    assert(AddrCreate(&ci, &co) == ADDR_OK);

    const Case cases[] = {
        {"1D R8 linear array", D3D12_RESOURCE_DIMENSION_TEXTURE1D, DXGI_FORMAT_R8_UNORM,
         ADDR_FMT_8, ADDR_SW_LINEAR, 193, 1, 2, 5, 1, 1},
        {"2D RGBA8 256B_D", D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM,
         ADDR_FMT_32, ADDR_SW_256B_D, 37, 29, 1, 4, 1, 4},
        {"2D BC1 64KB_S array", D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_BC1_UNORM,
         ADDR_FMT_BC1, ADDR_SW_64KB_S, 257, 135, 2, 7, 4, 8},
        {"2D BC7 64KB_D_X array", D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_BC7_UNORM,
         ADDR_FMT_BC7, ADDR_SW_64KB_D_X, 259, 133, 3, 7, 4, 16},
        {"3D R32 4KB_S", D3D12_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R32_FLOAT,
         ADDR_FMT_32, ADDR_SW_4KB_S, 39, 21, 9, 4, 1, 4},
        {"3D RGBA8 linear", D3D12_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_UNORM,
         ADDR_FMT_32, ADDR_SW_LINEAR, 29, 15, 5, 4, 1, 4},
    };
    if (anaconda)
        for (const Case &test : cases) check(co.hLib, test, clean, detile);

    D3D12_RESOURCE_DESC boot = {};
    boot.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    boot.Width = 256;
    boot.Height = 128;
    boot.DepthOrArraySize = boot.MipLevels = 1;
    boot.Format = DXGI_FORMAT_R8_UNORM;
    boot.SampleDesc.Count = 1;
    boot.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x300000);
    UINT chosen = 0;
    assert(suggest(&boot, 0, &chosen) == S_OK && chosen > XG_LAYOUT_SWIZZLED);
    boot.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(chosen);
    VispotXGComputer *computer = nullptr;
    assert(create(&boot, &computer) == S_OK);
    auto vtable = *reinterpret_cast<void ***>(computer);
    assert(reinterpret_cast<Release>(vtable[1])(computer) == 0);
    printf("PASS boot XGSuggestSwizzleMode -> %#x\n", chosen);

    // Clean-room depth/stencil (title: 2560x1440 D32_FLOAT_S8X24, DSV|UAV): depth plane plus
    // a separate 8-bit stencil plane, so larger than the 32-bit depth plane alone.
    D3D12_RESOURCE_DESC ds = boot;
    ds.Width = 2560;
    ds.Height = 1440;
    ds.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ds.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    using Size = uint64_t(WINAPI *)(const VispotXGComputer *);
    for (DXGI_FORMAT f : {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT}) {
        ds.Format = f;
        VispotXGComputer *dc = nullptr;
        assert(clean(&ds, &dc) == S_OK);
        void **dvt = *reinterpret_cast<void ***>(dc);
        const uint64_t with_stencil = reinterpret_cast<Size>(dvt[3])(dc);
        reinterpret_cast<Release>(dvt[1])(dc);
        ds.Format = DXGI_FORMAT_R32_FLOAT;
        assert(clean(&ds, &dc) == S_OK);
        dvt = *reinterpret_cast<void ***>(dc);
        const uint64_t depth_only = reinterpret_cast<Size>(dvt[3])(dc);
        reinterpret_cast<Release>(dvt[1])(dc);
        assert(with_stencil > depth_only && with_stencil <= depth_only * 2);
        printf("PASS depth-stencil format %u: %llu bytes (depth plane %llu)\n", f,
               static_cast<unsigned long long>(with_stencil), static_cast<unsigned long long>(depth_only));
    }

    official(dll, create, detile);
    assert(AddrDestroy(co.hLib) == ADDR_OK);
    FreeLibrary(dll);
}
