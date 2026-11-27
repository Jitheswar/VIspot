/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vspv_shaders.h"

#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #call, (unsigned long)hr, __LINE__); return 1; \
} } while (0)
#define REQUIRE(expr) do { if (!(expr)) { \
    printf("FAIL %s (line %d)\n", #expr, __LINE__); return 1; \
} } while (0)

enum { WIDTH = 16, HEIGHT = 16 };

static HRESULT make_buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size,
        D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES heap = {.Type = type};
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags,
    };
    return ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
            state, NULL, &IID_ID3D12Resource, (void **)out);
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after},
    };
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

int main(void)
{
    ID3D12Device *dev;
    ID3D12RootSignature *root;
    ID3DBlob *root_blob;
    ID3D12PipelineState *graphics, *compute;
    ID3D12Resource *input, *output, *rt, *readback;
    ID3D12DescriptorHeap *resources, *rtvs;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    UINT32 *data;
    uint8_t *pixels;
    UINT64 texture_size;

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device, (void **)&dev));

    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 2, 2},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 7, 2, 4},
    };
    const D3D12_ROOT_PARAMETER parameters[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 1}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {2, ranges}},
    };
    D3D12_ROOT_SIGNATURE_DESC root_desc = {.NumParameters = 2, .pParameters = parameters};
    CHECK(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, NULL));
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(root_blob),
            ID3D10Blob_GetBufferSize(root_blob), &IID_ID3D12RootSignature, (void **)&root));
    ID3D10Blob_Release(root_blob);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics_desc = {
        .pRootSignature = root,
        .VS = {vs_bytecode, sizeof(vs_bytecode)},
        .PS = {ps_bytecode, sizeof(ps_bytecode)},
        .BlendState.RenderTarget[0] = {
            .SrcBlend = D3D12_BLEND_ONE, .DestBlend = D3D12_BLEND_ZERO,
            .BlendOp = D3D12_BLEND_OP_ADD,
            .SrcBlendAlpha = D3D12_BLEND_ONE, .DestBlendAlpha = D3D12_BLEND_ZERO,
            .BlendOpAlpha = D3D12_BLEND_OP_ADD,
            .LogicOp = D3D12_LOGIC_OP_NOOP, .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL,
        },
        .SampleMask = ~0u,
        .RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE,
                            .DepthClipEnable = TRUE},
        .DepthStencilState = {.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS},
        .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
        .NumRenderTargets = 1, .RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1,
    };
    CHECK(ID3D12Device_CreateGraphicsPipelineState(dev, &graphics_desc,
            &IID_ID3D12PipelineState, (void **)&graphics));
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc = {
        .pRootSignature = root, .CS = {vs_bytecode, sizeof(vs_bytecode)},
    };
    /* A SPIR-V Vertex entry point is invalid in a compute PSO. */
    REQUIRE(ID3D12Device_CreateComputePipelineState(dev, &compute_desc,
            &IID_ID3D12PipelineState, (void **)&compute) == E_INVALIDARG);
    uint8_t bad_binding[sizeof(cs_bytecode)];
    memcpy(bad_binding, cs_bytecode, sizeof(bad_binding));
    bad_binding[44 + 8 + 3 * sizeof(UINT32)] = 99; /* First relocation's register space. */
    compute_desc.CS = (D3D12_SHADER_BYTECODE){bad_binding, sizeof(bad_binding)};
    REQUIRE(ID3D12Device_CreateComputePipelineState(dev, &compute_desc,
            &IID_ID3D12PipelineState, (void **)&compute) == E_INVALIDARG);
    compute_desc.CS = (D3D12_SHADER_BYTECODE){cs_bytecode, sizeof(cs_bytecode)};
    CHECK(ID3D12Device_CreateComputePipelineState(dev, &compute_desc,
            &IID_ID3D12PipelineState, (void **)&compute));

    D3D12_DESCRIPTOR_HEAP_DESC resource_heap = {
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0,
    };
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &resource_heap,
            &IID_ID3D12DescriptorHeap, (void **)&resources));
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(resources);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(resources);
    UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(dev, resource_heap.Type);

    CHECK(make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT32), D3D12_RESOURCE_FLAG_NONE,
            D3D12_RESOURCE_STATE_GENERIC_READ, &input));
    const D3D12_RANGE no_read = {0, 0};
    CHECK(ID3D12Resource_Map(input, 0, &no_read, (void **)&data));
    *data = 1;
    ID3D12Resource_Unmap(input, 0, NULL);
    CHECK(make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT32),
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &output));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = DXGI_FORMAT_R32_UINT, .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Buffer.NumElements = 1,
    };
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {
        .Format = DXGI_FORMAT_R32_UINT, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
        .Buffer.NumElements = 1,
    };
    const UINT table_base = 1;
    ID3D12Device_CreateShaderResourceView(dev, input, &srv_desc,
            (D3D12_CPU_DESCRIPTOR_HANDLE){cpu.ptr + (table_base + 2) * stride});
    ID3D12Device_CreateUnorderedAccessView(dev, output, NULL, &uav_desc,
            (D3D12_CPU_DESCRIPTOR_HANDLE){cpu.ptr + (table_base + 4) * stride});
    gpu.ptr += table_base * stride;

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0, 0};
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &rtv_heap,
            &IID_ID3D12DescriptorHeap, (void **)&rtvs));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtvs);
    D3D12_HEAP_PROPERTIES rt_heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rt_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = WIDTH, .Height = HEIGHT,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    CHECK(ID3D12Device_CreateCommittedResource(dev, &rt_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&rt));
    ID3D12Device_CreateRenderTargetView(dev, rt, NULL, rtv);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    ID3D12Device_GetCopyableFootprints(dev, &rt_desc, 0, 1, 0, &footprint, NULL, NULL, &texture_size);
    UINT64 compute_offset = (texture_size + sizeof(UINT32) - 1) & ~(UINT64)(sizeof(UINT32) - 1);
    CHECK(make_buffer(dev, D3D12_HEAP_TYPE_READBACK, compute_offset + sizeof(UINT32),
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &readback));

    const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, queue_desc.Type,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, queue_desc.Type, allocator, graphics,
            &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));

    const D3D12_VIEWPORT viewport = {0, 0, WIDTH, HEIGHT, 0, 1};
    const D3D12_RECT scissor = {0, 0, WIDTH, HEIGHT};
    const float clear[] = {0, 0, 1, 1};
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &resources);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstant(list, 0, 0x3e800000, 0); /* 0.25f */
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 1, gpu);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
    ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, clear, 0, NULL);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
    transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_TEXTURE_COPY_LOCATION src = {
        .pResource = rt, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0,
    };
    const D3D12_TEXTURE_COPY_LOCATION dst = {
        .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprint,
    };
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);

    const UINT32 key = 0x10491ac0;
    ID3D12GraphicsCommandList_SetPipelineState(list, compute);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(list, 0, key, 0);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 1, gpu);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, compute_offset, output, 0, sizeof(UINT32));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    REQUIRE(event != NULL);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    REQUIRE(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CloseHandle(event);

    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&pixels));
    const uint8_t *center = pixels + (HEIGHT / 2) * footprint.Footprint.RowPitch + (WIDTH / 2) * 4;
    const uint8_t clear_pixel[] = {0, 0, 255, 255};
    printf("center RGBA=(%u,%u,%u,%u) corner RGBA=(%u,%u,%u,%u)\n",
            center[0], center[1], center[2], center[3], pixels[0], pixels[1], pixels[2], pixels[3]);
    REQUIRE((center[0] == 63 || center[0] == 64) && center[1] == 255 && center[2] == 0 && center[3] == 255);
    REQUIRE(!memcmp(pixels, clear_pixel, sizeof(clear_pixel)));
    printf("PASS VSPV offscreen graphics\n");
    UINT32 result;
    memcpy(&result, pixels + compute_offset, sizeof(result));
    printf("compute readback=%#x\n", (unsigned int)result);
    REQUIRE(result == (key ^ 1));
    printf("PASS VSPV compute\n");

    ID3D12Resource_Unmap(readback, 0, &no_read);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(rt);
    ID3D12Resource_Release(output);
    ID3D12Resource_Release(input);
    ID3D12DescriptorHeap_Release(rtvs);
    ID3D12DescriptorHeap_Release(resources);
    ID3D12PipelineState_Release(compute);
    ID3D12PipelineState_Release(graphics);
    ID3D12RootSignature_Release(root);
    ID3D12Device_Release(dev);
    return 0;
}
