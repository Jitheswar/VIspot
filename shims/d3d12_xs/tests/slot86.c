/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Offscreen draw and readback using two unmodified title shaders. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include "vs_xbox_list.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(ok) do { if (!(ok)) { printf("FAIL %s (line %d)\n", #ok, __LINE__); return 1; } } while (0)
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #call, (unsigned long)hr, __LINE__); return 1; \
} } while (0)

typedef HRESULT(WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT(WINAPI *create_pso_fn)(void *, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **);
typedef int (*inflate_fn)(const void *, size_t, size_t, void *);

static D3D12_SHADER_BYTECODE read_stage(FILE *archive, uint64_t offset, inflate_fn inflate) {
    uint32_t header[3];
    if (_fseeki64(archive, offset, SEEK_SET) || fread(header, sizeof header, 1, archive) != 1 ||
        header[0] != 0x000ddce7 || !header[1] || !header[2] || header[1] > (1u << 20) || header[2] > (1u << 20))
        return (D3D12_SHADER_BYTECODE){0};
    uint8_t *packed = malloc(header[1]), *dxbc = malloc(header[2]);
    int ok = packed && dxbc && fread(packed, header[1], 1, archive) == 1 &&
        inflate(packed, header[1], header[2], dxbc);
    free(packed);
    if (!ok) {
        free(dxbc);
        return (D3D12_SHADER_BYTECODE){0};
    }
    return (D3D12_SHADER_BYTECODE){dxbc, header[2]};
}

static HRESULT create_graphics(ID3D12Device *dev, ID3D12RootSignature *root, D3D12_SHADER_BYTECODE vs,
                               D3D12_SHADER_BYTECODE ps, DXGI_FORMAT format, ID3D12PipelineState **out) {
    uint64_t aligned[0x2b0 / 8] = {0};
    uint8_t *stream = (uint8_t *)aligned;
    const struct { UINT offset, tag; } tags[] = {
        {0x00, 0x00}, {0x10, 0x01}, {0x28, 0x02}, {0x40, 0x03}, {0x58, 0x04},
        {0x70, 0x05}, {0x88, 0x08}, {0x1d8, 0x09}, {0x1e0, 0x0a}, {0x210, 0x15},
        {0x250, 0x11}, {0x260, 0x0c}, {0x278, 0x0e}, {0x280, 0x0f}, {0x2a8, 0x10},
    };
    for (unsigned i = 0; i < sizeof tags / sizeof *tags; ++i)
        memcpy(stream + tags[i].offset, &tags[i].tag, sizeof(UINT));
    const D3D12_BLEND_DESC blend = {.RenderTarget[0] = {.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL}};
    const D3D12_RASTERIZER_DESC raster = {
        .FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE, .DepthClipEnable = TRUE,
    };
    const D3D12_DEPTH_STENCIL_DESC depth = {.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS};
    const DXGI_SAMPLE_DESC samples = {1, 0};
    const UINT mask = UINT32_MAX, topo = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, count = 1;
#define PUT(off, val) memcpy(stream + (off), &(val), sizeof(val))
    PUT(0x08, root);
    PUT(0x18, vs);
    PUT(0x30, ps);
    PUT(0x8c, blend);
    PUT(0x1dc, mask);
    PUT(0x1e4, raster);
    PUT(0x214, depth);
    PUT(0x254, samples);
    PUT(0x27c, topo);
    PUT(0x284, format);
    PUT(0x2a4, count);
#undef PUT
    const D3D12_PIPELINE_STATE_STREAM_DESC desc = {sizeof aligned, stream};
    return ((create_pso_fn)(*(void ***)dev)[86])(dev, &desc, &IID_ID3D12PipelineState, (void **)out);
}

int main(int argc, char **argv) {
    vs_xbox_list = 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    REQUIRE(argc == 10);
    UINT width = strtoul(argv[4], NULL, 10), height = strtoul(argv[5], NULL, 10);
    REQUIRE(width && height && width <= 64 && height <= 64);
    float expected[4];
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t bits = strtoul(argv[6 + i], NULL, 10);
        memcpy(&expected[i], &bits, sizeof bits);
    }

    HMODULE translator = LoadLibraryA("vispot_rdna2.dll");
    REQUIRE(translator);
    inflate_fn inflate = (void *)GetProcAddress(translator, "vr2_inflate_record");
    REQUIRE(inflate);
    FILE *archive = fopen(argv[1], "rb");
    REQUIRE(archive);
    D3D12_SHADER_BYTECODE vs = read_stage(archive, strtoull(argv[2], NULL, 10), inflate);
    D3D12_SHADER_BYTECODE ps = read_stage(archive, strtoull(argv[3], NULL, 10), inflate);
    fclose(archive);
    REQUIRE(vs.pShaderBytecode && ps.pShaderBytecode);

    HMODULE shim = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(shim);
    create_device_fn create = (void *)GetProcAddress(shim, "D3D12XboxCreateDevice");
    REQUIRE(create);
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev;
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));

    const D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    ID3DBlob *blob;
    ID3D12RootSignature *root;
    CHECK(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL));
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob),
        ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&root));
    ID3D10Blob_Release(blob);
    ID3D12PipelineState *pso;
    const DXGI_FORMAT format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    CHECK(create_graphics(dev, root, vs, ps, format, &pso));
    ID3D12PipelineState *again;
    CHECK(create_graphics(dev, root, vs, ps, format, &again));
    REQUIRE(pso != again);
    ID3D12PipelineState_Release(again);
    free((void *)vs.pShaderBytecode);
    free((void *)ps.pShaderBytecode);

    const D3D12_HEAP_PROPERTIES gpu = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC texture = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc.Count = 1,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    ID3D12Resource *rt;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &gpu, D3D12_HEAP_FLAG_NONE, &texture,
        D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&rt));
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
    ID3D12DescriptorHeap *rtvs;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&rtvs));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = {((UINT64 (*)(void *))(*(void ***)rtvs)[9])(rtvs)};
    ID3D12Device_CreateRenderTargetView(dev, rt, NULL, rtv);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 bytes;
    ID3D12Device_GetCopyableFootprints(dev, &texture, 0, 1, 0, &footprint, NULL, NULL, &bytes);
    const D3D12_HEAP_PROPERTIES cpu = {.Type = D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC buffer = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
    };
    ID3D12Resource *readback;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &cpu, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));

    const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    CHECK(ID3D12Device_CreateCommandQueue(dev, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, queue_desc.Type, &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, queue_desc.Type, allocator, NULL,
        &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));

    const D3D12_VIEWPORT viewport = {0, 0, (float)width, (float)height, 0, 1};
    const D3D12_RECT scissor = {1, 1, (LONG)width, (LONG)height};
    const float clear[4] = {-4, -5, -6, -7};
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ((void(WINAPI *)(void *, void *))vs_xl_fn(list, 30))(list, root);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
    ((void(WINAPI *)(void *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL,
        const D3D12_CPU_DESCRIPTOR_HANDLE *))vs_xl_fn(list, 46))(list, 1, &rtv, FALSE, NULL);
    ((void(WINAPI *)(void *, D3D12_CPU_DESCRIPTOR_HANDLE, const float *, UINT,
        const D3D12_RECT *))vs_xl_fn(list, 48))(list, rtv, clear, 0, NULL);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
    const D3D12_TEXTURE_BARRIER barrier = {
        .SyncBefore = D3D12_BARRIER_SYNC_RENDER_TARGET,
        .SyncAfter = D3D12_BARRIER_SYNC_COPY,
        .AccessBefore = D3D12_BARRIER_ACCESS_RENDER_TARGET,
        .AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE,
        .LayoutBefore = D3D12_BARRIER_LAYOUT_RENDER_TARGET,
        .LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE,
        .pResource = rt,
        .Subresources = {.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES},
    };
    const D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_TEXTURE, 1, {.pTextureBarriers = &barrier}};
    ((void(WINAPI *)(void *, UINT32, const D3D12_BARRIER_GROUP *))(*(void ***)list)[146])(list, 1, &group);
    const D3D12_TEXTURE_COPY_LOCATION src = {.pResource = rt, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_TEXTURE_COPY_LOCATION dst = {
        .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprint,
    };
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *const lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CloseHandle(event);

    uint8_t *pixels;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&pixels));
    const float *pixel = (const float *)(pixels + (height / 2) * footprint.Footprint.RowPitch) + 4 * (width / 2);
    printf("center (%g, %g, %g, %g) expected (%g, %g, %g, %g)\n",
        pixel[0], pixel[1], pixel[2], pixel[3], expected[0], expected[1], expected[2], expected[3]);
    REQUIRE(memcmp(pixel, clear, sizeof clear) != 0);
    REQUIRE(memcmp(pixels, clear, sizeof clear) == 0);
    for (unsigned c = 0; c < 4; ++c)
        REQUIRE(fabsf(pixel[c] - expected[c]) <= 0.00001f);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12Fence_Release(fence);
    ID3D12CommandQueue_Release(queue);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(rt);
    ID3D12DescriptorHeap_Release(rtvs);
    ID3D12PipelineState_Release(pso);
    ID3D12RootSignature_Release(root);
    ID3D12Device_Release(dev);
    puts("PASS slot86 title graphics readback");
    return 0;
}
