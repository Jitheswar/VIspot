/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Bounded pipeline LRU (story-loading 12.25): a compute pipeline that a
 * recorded list or an in-flight submission still uses is never evicted; an
 * unused one is, and the next dispatch re-creates it from its corpus record
 * and the pipeline store, then runs. A graphics/mesh PSO creation out of
 * driver resources evicts idle pipelines and is retried (12.29). */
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
typedef int (WINAPI *sweep_fn)(void);
typedef HRESULT (WINAPI *queue_fence_fn)(void *, ID3D12Fence *, UINT64);
typedef HRESULT (WINAPI *relief_fn)(LONG);

static HRESULT create_pso(ID3D12Device *dev, ID3D12PipelineState **out) {
    /* The d3d12_compute_lifetime fixture: s_mov_b32 s0, 0; s_endpgm. */
    static const uint32_t hw[] = {0x4005cf00, 0x6c090102, 0, 0x00010040, 1, 0x402c0343, 2 << 1};
    static const uint32_t id[] = {0x1234, 3, 0, 0, 0};
    static const uint32_t code[] = {0xbe800380, 0xbf810000, 0xbf9f0000, 0xbf9f0000};
    static const uint32_t bind[] = {0x403, 4, 4, 0, 0, 0x440};
    const uint64_t desc[] = {0, (uintptr_t)hw, sizeof hw, (uintptr_t)id, sizeof id,
                             (uintptr_t)code, sizeof code, (uintptr_t)bind, sizeof bind};
    return ((create_pso_fn)(*(void ***)dev)[67])(dev, desc, &IID_ID3D12PipelineState, (void **)out);
}

static int wait_fence(ID3D12Fence *f, UINT64 v, HANDLE ev) {
    return SUCCEEDED(ID3D12Fence_SetEventOnCompletion(f, v, ev)) && WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0;
}

int main(void) {
    char path[1024];
    DWORD len = GetEnvironmentVariableA("VISPOT_COMPUTE_LIFETIME_CACHE", path, sizeof path);
    CHECK(len && len < sizeof path);
    CHECK(SetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", path));
    CHECK(SetEnvironmentVariableA("VISPOT_CS_PSTORE", "1"));
    CHECK(SetEnvironmentVariableA("VISPOT_CS_ASYNC", "0"));
    CHECK(SetEnvironmentVariableA("VISPOT_PSO_LRU", "1"));
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    CHECK(dll);
    create_device_fn create = (void *)GetProcAddress(dll, "D3D12XboxCreateDevice");
    stats_fn stats = (void *)GetProcAddress(dll, "VispotD3D12ComputePipelineStats");
    sweep_fn sweep = (void *)GetProcAddress(dll, "VispotPipelineLruSweep");
    relief_fn relief = (void *)GetProcAddress(dll, "VispotTestPsoRelief");
    CHECK(create && stats && sweep && relief);
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev = NULL;
    CHECK(SUCCEEDED(create(NULL, params, &IID_ID3D12Device, (void **)&dev)));

    ID3D12PipelineState *pso = NULL;
    CHECK(SUCCEEDED(create_pso(dev, &pso)) && pso);
    vkx_compute_stats base, st;
    stats(&base);

    ID3D12CommandAllocator *alloc, *next;
    ID3D12GraphicsCommandList *list;
    ID3D12CommandQueue *queue;
    ID3D12Fence *gate, *done;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&next)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList,
                                                   (void **)&list)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&gate)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&done)));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ev);

    /* Recorded: not evictable. */
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    CHECK(sweep() == 0);

    /* In flight behind a gate, recording reset: still not evictable. */
    CHECK(SUCCEEDED(((queue_fence_fn)(*(void ***)queue)[17])(queue, gate, 1)));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    CHECK(SUCCEEDED(((queue_fence_fn)(*(void ***)queue)[16])(queue, done, 1)));
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, next, NULL)));
    CHECK(sweep() == 0);
    stats(&st);
    CHECK(st.lru_evicted == base.lru_evicted);

    /* Completed: evicted. */
    CHECK(SUCCEEDED(ID3D12Fence_Signal(gate, 1)));
    CHECK(wait_fence(done, 1, ev));
    int evicted = 0;
    ULONGLONG deadline = GetTickCount64() + 2000;
    while (!(evicted = sweep()) && GetTickCount64() < deadline) Sleep(1);
    CHECK(evicted == 1);
    stats(&st);
    CHECK(st.lru_evicted == base.lru_evicted + 1 && st.live == base.live);

    /* The next dispatch re-creates it and runs. */
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    stats(&st);
    CHECK(st.lru_restored == base.lru_restored + 1 && st.lru_failed == base.lru_failed);
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    CHECK(SUCCEEDED(((queue_fence_fn)(*(void ***)queue)[16])(queue, done, 2)));
    CHECK(wait_fence(done, 2, ev));
    CHECK(ID3D12Device_GetDeviceRemovedReason(dev) == S_OK);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, alloc, NULL)));
    deadline = GetTickCount64() + 2000;
    while (!(evicted = sweep()) && GetTickCount64() < deadline) Sleep(1);
    CHECK(evicted == 1);

    /* A graphics/mesh creation out of driver resources (story-loading 12.29)
     * evicts the idle pipeline and is retried; with nothing left to evict it
     * gives up. */
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    CHECK(SUCCEEDED(((queue_fence_fn)(*(void ***)queue)[16])(queue, done, 3)));
    CHECK(wait_fence(done, 3, ev));
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, next, NULL)));
    stats(&base);
    Sleep(1200); /* idle for 1 s or more */
    CHECK(relief(1) == S_OK);
    stats(&st);
    CHECK(st.lru_evicted == base.lru_evicted + 1);
    CHECK(relief(5) == E_OUTOFMEMORY);
    stats(&st);
    CHECK(st.lru_evicted == base.lru_evicted + 1);

    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    ID3D12GraphicsCommandList_Release(list);
    CHECK(ID3D12PipelineState_Release(pso) == 0);
    stats(&st);
    CHECK(st.live == base.live - 1);
    ID3D12CommandAllocator_Release(next);
    ID3D12CommandAllocator_Release(alloc);
    ID3D12Fence_Release(done);
    ID3D12Fence_Release(gate);
    ID3D12CommandQueue_Release(queue);
    CloseHandle(ev);
    ID3D12Device_Release(dev);
    puts("PASS d3d12 compute pipeline LRU: fenced eviction, re-creation from corpus and store, relief of failed PSO creation");
    return 0;
}
