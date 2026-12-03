/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include "../../shims/d3d12_xs/vkexec.h"

#define CHECK(condition) do { if (!(condition)) { \
    printf("FAIL line %d: %s\n", __LINE__, #condition); return 1; \
} } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *create_pso_fn)(ID3D12Device *, const uint64_t *, REFIID, void **);
typedef void (WINAPI *stats_fn)(vkx_compute_stats *);
typedef HRESULT (WINAPI *queue_fence_fn)(void *, ID3D12Fence *, UINT64);

static HRESULT create_pso(ID3D12Device *dev, ID3D12PipelineState **out) {
    /* Synthetic compute fixture from the native-parts translator test:
     * s_mov_b32 s0, 0; s_endpgm. The program uses no resources. */
    static const uint32_t hw[] = {0x4005cf00, 0x6c090102, 0, 0x00010040, 1, 0x402c0343, 2 << 1};
    static const uint32_t id[] = {0x1234, 3, 0, 0, 0};
    static const uint32_t code[] = {0xbe800380, 0xbf810000, 0xbf9f0000, 0xbf9f0000};
    static const uint32_t bind[] = {0x403, 4, 4, 0, 0, 0x440};
    const uint64_t desc[] = {0, (uintptr_t)hw, sizeof hw, (uintptr_t)id, sizeof id,
                             (uintptr_t)code, sizeof code, (uintptr_t)bind, sizeof bind};
    return ((create_pso_fn)(*(void ***)dev)[67])(dev, desc, &IID_ID3D12PipelineState, (void **)out);
}

int main(void) {
    char path[1024];
    DWORD len = GetEnvironmentVariableA("VISPOT_COMPUTE_LIFETIME_CACHE", path, sizeof path);
    CHECK(len && len < sizeof path);
    CHECK(SetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", path));
    CHECK(SetEnvironmentVariableA("VISPOT_VKEXEC_PCACHE", "1"));
    CHECK(SetEnvironmentVariableA("VISPOT_VKEXEC_PCACHE_MIN_MS", "0"));
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    CHECK(dll);
    create_device_fn create = (void *)GetProcAddress(dll, "D3D12XboxCreateDevice");
    stats_fn stats = (void *)GetProcAddress(dll, "VispotD3D12ComputePipelineStats");
    CHECK(create && stats);
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev = NULL;
    CHECK(SUCCEEDED(create(NULL, params, &IID_ID3D12Device, (void **)&dev)));

    vkx_compute_stats before, sample;
    stats(&before);
    ID3D12PipelineState *pso = NULL;
    CHECK(SUCCEEDED(create_pso(dev, &pso)) && pso);
    stats(&sample);
    CHECK(sample.live == before.live + 1 && sample.retained == before.retained);
    CHECK(ID3D12PipelineState_Release(pso) == 0);
    stats(&sample);
    CHECK(sample.live == before.live && sample.retained == before.retained);

    CHECK(SUCCEEDED(create_pso(dev, &pso)) && pso);
    stats(&sample);
    CHECK(sample.live == before.live + 1 && sample.cache_loads == before.cache_loads + 1);
    ID3D12CommandAllocator *alloc, *next;
    ID3D12GraphicsCommandList *list;
    ID3D12CommandQueue *queue;
    ID3D12Fence *gate, *done;
    D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(dev, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(dev, queue_desc.Type, &IID_ID3D12CommandAllocator, (void **)&alloc)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(dev, queue_desc.Type, &IID_ID3D12CommandAllocator, (void **)&next)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(dev, 0, queue_desc.Type, alloc, NULL,
                                                   &IID_ID3D12GraphicsCommandList, (void **)&list)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&gate)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&done)));
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    CHECK(ID3D12PipelineState_Release(pso) == 0);
    stats(&sample);
    CHECK(sample.live == before.live && sample.retained == before.retained + 1);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));

    /* Hold GPU execution while Reset releases the list's recording refs. */
    CHECK(SUCCEEDED(((queue_fence_fn)(*(void ***)queue)[17])(queue, gate, 1)));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, next, NULL)));
    stats(&sample);
    CHECK(sample.live == before.live && sample.retained == before.retained + 1);
    CHECK(SUCCEEDED(((queue_fence_fn)(*(void ***)queue)[16])(queue, done, 1)));
    CHECK(SUCCEEDED(ID3D12Fence_Signal(gate, 1)));
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(event && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(done, 1, event)));
    CHECK(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    /* The fence watcher may already have removed the batch and be releasing it. */
    ULONGLONG deadline = GetTickCount64() + 2000;
    do {
        stats(&sample);
        if (sample.retained == before.retained) break;
        Sleep(1);
    } while (GetTickCount64() < deadline);
    CHECK(sample.live == before.live && sample.retained == before.retained);
    CHECK(sample.untracked == before.untracked);

    /* Destroying an unsubmitted recording drops its last references too. */
    CHECK(SUCCEEDED(create_pso(dev, &pso)) && pso);
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    CHECK(ID3D12PipelineState_Release(pso) == 0);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    ID3D12GraphicsCommandList_Release(list);
    stats(&sample);
    CHECK(sample.live == before.live && sample.retained == before.retained);
    ID3D12CommandAllocator_Release(next);
    ID3D12CommandAllocator_Release(alloc);
    ID3D12Fence_Release(done);
    ID3D12Fence_Release(gate);
    ID3D12CommandQueue_Release(queue);
    CloseHandle(event);
    ID3D12Device_Release(dev);
    puts("PASS d3d12 compute pipeline lifetime: release, cached recreation and fenced execution");
    return 0;
}
