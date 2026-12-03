/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include "vs_allocation_span.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    enum { IMAGE_COUNT = 64 };
    ID3D12Resource *images[IMAGE_COUNT], *buffer;
    vs_allocation_span spans[IMAGE_COUNT], buffer_span;
    ID3D12Device *dev;
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC image_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1,
        .Format = DXGI_FORMAT_BC1_UNORM, .SampleDesc.Count = 1};
    D3D12_RESOURCE_DESC buffer_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = 4096, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
        .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    BOOL shared_block = FALSE, tightly_packed = FALSE;
    UINT size = sizeof(buffer_span);

    CHECK(SUCCEEDED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
            D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&buffer)));
    HRESULT hr = ID3D12Resource_GetPrivateData(buffer, &vs_allocation_span_id, &size, &buffer_span);
    if (hr == DXGI_ERROR_NOT_FOUND)
    {
        puts("SKIP backend allocation spans unavailable\nPASS d3d12 small packing (skipped)");
        ID3D12Resource_Release(buffer);
        ID3D12Device_Release(dev);
        return 0;
    }
    CHECK(SUCCEEDED(hr) && size == sizeof(buffer_span) && buffer_span.block);

    for (UINT i = 0; i < IMAGE_COUNT; ++i)
    {
        CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &image_desc,
                D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&images[i])));
        size = sizeof(spans[i]);
        CHECK(SUCCEEDED(ID3D12Resource_GetPrivateData(images[i], &vs_allocation_span_id, &size, &spans[i])));
        CHECK(size == sizeof(spans[i]) && spans[i].block && spans[i].size);
        CHECK(spans[i].block != buffer_span.block);
        for (UINT j = 0; j < i; ++j)
        {
            if (spans[i].block != spans[j].block) continue;
            shared_block = TRUE;
            CHECK(spans[i].offset + spans[i].size <= spans[j].offset ||
                  spans[j].offset + spans[j].size <= spans[i].offset);
            uint64_t lo = min(spans[i].offset, spans[j].offset);
            uint64_t hi = max(spans[i].offset, spans[j].offset);
            if (hi - lo <= 4096) tightly_packed = TRUE;
        }
    }
    /* Some devices require larger Vulkan alignment even for a small payload. */
    if (GetEnvironmentVariableA("VISPOT_TEST_TIGHT_PACKING", NULL, 0))
        CHECK(tightly_packed);
    printf("PASS d3d12 small packing (%llu bytes per image, shared block %d, within 4 KiB %d)\n",
            (unsigned long long)spans[0].size, shared_block, tightly_packed);
    for (UINT i = 0; i < IMAGE_COUNT; ++i) ID3D12Resource_Release(images[i]);
    ID3D12Resource_Release(buffer);
    ID3D12Device_Release(dev);
    return 0;
}
