/* D3D12 host-stack smoke test (MIT OR Apache-2.0).
 * Verifies vkd3d-proton under the VIspot sandbox: device creation on the
 * selected adapter, queue + fence, and a GPU buffer copy with readback.
 * Build: tests/win/build.sh   Run: scripts/run.sh --headless -- target/win-tests/d3d12_smoke.exe */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 1; } } while (0)

static ID3D12Resource *make_buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size,
                                   D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = { .Type = type };
    D3D12_RESOURCE_DESC rd = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size,
        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    ID3D12Resource *r = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state,
                                                    NULL, &IID_ID3D12Resource, (void **)&r)))
        return NULL;
    return r;
}

typedef HRESULT(WINAPI *PFN_XboxCreate)(void *, const void *, REFIID, void **);

int main(int argc, char **argv) {
    int xbox = argc > 1 && !strcmp(argv[1], "--xbox");
    IDXGIFactory4 *fac = NULL;
    CHECK(CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&fac));
    IDXGIAdapter1 *ad = NULL;
    for (UINT i = 0; IDXGIFactory4_EnumAdapters1(fac, i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d;
        IDXGIAdapter1_GetDesc1(ad, &d);
        printf("adapter %u: %ls vendor=%04x device=%04x vram=%llu MiB\n", i, d.Description,
               d.VendorId, d.DeviceId, (unsigned long long)(d.DedicatedVideoMemory >> 20));
        IDXGIAdapter1_Release(ad);
    }
    ID3D12Device *dev = NULL;
    if (xbox) {
        /* Exercise d3d12_xs: Xbox wrapper device whose desktop-compatible slots forward. */
        HMODULE x = LoadLibraryA("d3d12_xs.dll");
        PFN_XboxCreate create = x ? (PFN_XboxCreate)(void *)GetProcAddress(x, "D3D12XboxCreateDevice") : NULL;
        if (!create) { printf("FAIL load d3d12_xs\n"); return 1; }
        uint32_t params[20] = { 0x00020004, 0, 0x00100000 };
        CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));
        ID3D12Device *again = NULL;
        CHECK(ID3D12Device_QueryInterface(dev, &IID_ID3D12Device, (void **)&again));
        if (again != dev) { printf("FAIL QI did not return wrapper\n"); return 1; }
    } else {
        CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device, (void **)&dev));
    }
    D3D12_COMMAND_QUEUE_DESC qd = { .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
    ID3D12CommandQueue *q; ID3D12CommandAllocator *al; ID3D12GraphicsCommandList *cl; ID3D12Fence *f;
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&al));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, al, NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&f));
    const UINT64 N = 1 << 20;
    ID3D12Resource *up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, N, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *gpu = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, N, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, N, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!up || !gpu || !rb) { printf("FAIL buffer creation\n"); return 1; }
    UINT32 *p; D3D12_RANGE none = {0, 0};
    CHECK(ID3D12Resource_Map(up, 0, &none, (void **)&p));
    for (UINT32 i = 0; i < N / 4; i++) p[i] = i * 2654435761u;
    ID3D12Resource_Unmap(up, 0, NULL);
    ID3D12GraphicsCommandList_CopyBufferRegion(cl, gpu, 0, up, 0, N);
    D3D12_RESOURCE_BARRIER b = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = { .pResource = gpu, .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        .StateBefore = D3D12_RESOURCE_STATE_COPY_DEST,
                        .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE } };
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    ID3D12GraphicsCommandList_CopyBufferRegion(cl, rb, 0, gpu, 0, N);
    CHECK(ID3D12GraphicsCommandList_Close(cl));
    ID3D12CommandList *lists[] = { (ID3D12CommandList *)cl };
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(q, f, 1));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(f, 1, ev));
    if (WaitForSingleObject(ev, 10000) != WAIT_OBJECT_0) { printf("FAIL fence timeout\n"); return 1; }
    D3D12_RANGE all = {0, N};
    CHECK(ID3D12Resource_Map(rb, 0, &all, (void **)&p));
    for (UINT32 i = 0; i < N / 4; i++)
        if (p[i] != i * 2654435761u) { printf("FAIL mismatch at %u\n", i); return 1; }
    printf("PASS d3d12 smoke%s: ", xbox ? " (d3d12_xs wrapper)" : "");
    printf("device+queue+fence+copy/readback of %llu bytes\n", (unsigned long long)N);
    return 0;
}
