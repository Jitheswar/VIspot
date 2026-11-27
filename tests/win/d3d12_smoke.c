/* D3D12 host-stack smoke test (MIT OR Apache-2.0).
 * Verifies vkd3d-proton under the VIspot sandbox: device creation on the
 * selected adapter, queue + fence, and a GPU buffer copy with readback.
 * Build: tests/win/build.sh   Run: scripts/run.sh --headless -- target/win-tests/d3d12_smoke.exe */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include "vs_xbox_list.h"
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

static int check_linear_texture_map(ID3D12Device *dev) {
    typedef HRESULT(WINAPI *PFN_Place)(void *, UINT64, const D3D12_RESOURCE_DESC *,
                                      UINT, const D3D12_CLEAR_VALUE *, REFIID, void **);
    UINT32 *memory = VirtualAlloc(NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory) { printf("FAIL allocate title texture memory\n"); return 1; }
    UINT64 va = (UINT64)(uintptr_t)memory;
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 4,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1, .Layout = 0x100,
    };
    ID3D12Resource *texture = NULL;
    PFN_Place place = (PFN_Place)(*(void ***)dev)[133];
    CHECK(place(dev, va, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&texture));
    D3D12_RANGE none = {0, 0};
    UINT32 *mapped = NULL;
    CHECK(ID3D12Resource_Map(texture, 0, &none, (void **)&mapped));
    if (mapped != memory || ID3D12Resource_GetGPUVirtualAddress(texture) != va) {
        printf("FAIL linear texture Map and GetGPUVirtualAddress must return the title placement\n");
        return 1;
    }
    *mapped = 0x12345678;
    ID3D12Resource_Unmap(texture, 0, NULL);
    if (*memory != 0x12345678) { printf("FAIL linear texture write\n"); return 1; }
    ID3D12Resource_Release(texture);
    VirtualFree(memory, 0, MEM_RELEASE);
    return 0;
}

static int check_pso_fallback(ID3D12Device *dev) {
    typedef HRESULT(WINAPI *PFN_Stream)(void *, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **);
    typedef HRESULT(WINAPI *PFN_Variant)(void *, void *, UINT, const void *, REFIID, void **);
    void **slots = *(void ***)dev;
    uint64_t stream[0x2b0 / sizeof(uint64_t)] = {0};
    D3D12_PIPELINE_STATE_STREAM_DESC desc = {sizeof stream, stream};
    ID3D12PipelineState *pso = NULL;
    CHECK(((PFN_Stream)slots[86])(dev, &desc, &IID_ID3D12PipelineState, (void **)&pso));
    const uint8_t empty[32] = {0};
    if (!pso || ((uintptr_t)pso & 15) || memcmp((const char *)pso + 0x10, empty, sizeof empty)) {
        printf("FAIL Xbox PSO fallback state alignment or contents\n"); return 1;
    }
    void *variant = pso;
    HRESULT hr = ((PFN_Variant)slots[55])(dev, pso, 0, NULL, &IID_ID3D12PipelineState, &variant);
    if (hr != E_NOTIMPL || variant) {
        printf("FAIL Xbox PSO variant must leave a null output for stream fallback\n"); return 1;
    }
    ID3D12PipelineState_Release(pso);
    return 0;
}

int main(int argc, char **argv) {
    int xbox = argc > 1 && !strcmp(argv[1], "--xbox");
    vs_xbox_list = xbox;
    setvbuf(stdout, NULL, _IONBF, 0);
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
        /* Title (Xbox C-style) struct-return convention: ret buffer in RCX, object in RDX;
         * aggregates <= 8 bytes come back in RAX with only `this` passed. */
        typedef void *(*PFN_RetThis2)(void *ret, void *self, UINT a, UINT b);
        typedef void *(*PFN_RetThis)(void *ret, void *self);
        typedef UINT64 (*PFN_Rax)(void *self);
        D3D12_HEAP_PROPERTIES hp = {0};
        ((PFN_RetThis2)(*(void ***)dev)[26])(&hp, dev, 1, D3D12_HEAP_TYPE_UPLOAD);
        /* Custom heap properties report Type=CUSTOM with a CPU-visible page property for UPLOAD. */
        if (hp.Type != D3D12_HEAP_TYPE_CUSTOM || hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN ||
            hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE) {
            printf("FAIL title GetCustomHeapProperties type=%d cpu=%d\n", hp.Type, hp.CPUPageProperty); return 1; }
        D3D12_DESCRIPTOR_HEAP_DESC dd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        ID3D12DescriptorHeap *dh = NULL;
        CHECK(ID3D12Device_CreateDescriptorHeap(dev, &dd, &IID_ID3D12DescriptorHeap, (void **)&dh));
        D3D12_DESCRIPTOR_HEAP_DESC got = {0};
        ((PFN_RetThis)(*(void ***)dh)[8])(&got, dh);
        UINT64 cpu = ((PFN_Rax)(*(void ***)dh)[9])(dh), gpu = ((PFN_Rax)(*(void ***)dh)[10])(dh);
        if (got.NumDescriptors != 8 || !cpu || !gpu) {
            printf("FAIL title descriptor heap getters (n=%u cpu=%llx gpu=%llx)\n", got.NumDescriptors,
                   (unsigned long long)cpu, (unsigned long long)gpu); return 1; }
        printf("PASS title-ABI struct returns (heap props, desc heap desc/cpu/gpu handles)\n");
        if (check_linear_texture_map(dev)) return 1;
        if (check_pso_fallback(dev)) return 1;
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
    if (xbox) {
        typedef UINT64 (*PFN_Rax)(void *self);
        /* Descriptor emulation: title-style raw memcpy of a descriptor into a
         * shader-visible heap, then a GPU clear through it. */
        D3D12_DESCRIPTOR_HEAP_DESC sv = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC cpuonly = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap *H = NULL, *Cq = NULL;
        CHECK(ID3D12Device_CreateDescriptorHeap(dev, &sv, &IID_ID3D12DescriptorHeap, (void **)&H));
        CHECK(ID3D12Device_CreateDescriptorHeap(dev, &cpuonly, &IID_ID3D12DescriptorHeap, (void **)&Cq));
        uint8_t *hcpu = (uint8_t *)(uintptr_t)((PFN_Rax)(*(void ***)H)[9])(H);
        uint8_t *ccpu = (uint8_t *)(uintptr_t)((PFN_Rax)(*(void ***)Cq)[9])(Cq);
        UINT64 hgpu = ((PFN_Rax)(*(void ***)H)[10])(H);
        for (UINT32 i = 0; i < 5; i++) *(UINT32 *)(hcpu + 32 * i) = i + 1; /* free-list scribbles */
        D3D12_HEAP_PROPERTIES dhp = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC ub = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ID3D12Resource *ubuf = NULL, *urb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, 1024, D3D12_RESOURCE_STATE_COPY_DEST);
        CHECK(ID3D12Device_CreateCommittedResource(dev, &dhp, D3D12_HEAP_FLAG_NONE, &ub, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   NULL, &IID_ID3D12Resource, (void **)&ubuf));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {.Format = DXGI_FORMAT_R32_UINT, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
                                               .Buffer = {.NumElements = 256}};
        D3D12_CPU_DESCRIPTOR_HANDLE c0 = {(SIZE_T)ccpu};
        ID3D12Device_CreateUnorderedAccessView(dev, ubuf, NULL, &uv, c0);
        memcpy(hcpu + 5 * 32, ccpu, 32); /* raw title-style descriptor copy */
        ID3D12CommandAllocator_Reset(al);
        CHECK(ID3D12GraphicsCommandList_Reset(cl, al, NULL));
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, &H);
        D3D12_GPU_DESCRIPTOR_HANDLE g5 = {hgpu + 5 * 32};
        UINT vals[4] = {0xC0FFEE11, 0, 0, 0};
        ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint(cl, g5, c0, ubuf, vals, 0, NULL);
        D3D12_RESOURCE_BARRIER ub2 = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = { .pResource = ubuf, .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            .StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE } };
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &ub2);
        ID3D12GraphicsCommandList_CopyBufferRegion(cl, urb, 0, ubuf, 0, 1024);
        CHECK(ID3D12GraphicsCommandList_Close(cl));
        ID3D12CommandList *dl[] = { (ID3D12CommandList *)cl };
        ID3D12CommandQueue_ExecuteCommandLists(q, 1, dl);
        CHECK(ID3D12CommandQueue_Signal(q, f, 2));
        HANDLE ev2 = CreateEventA(NULL, FALSE, FALSE, NULL);
        CHECK(ID3D12Fence_SetEventOnCompletion(f, 2, ev2));
        if (WaitForSingleObject(ev2, 10000) != WAIT_OBJECT_0) { printf("FAIL uav clear fence timeout\n"); return 1; }
        UINT32 *u; D3D12_RANGE ur = {0, 1024};
        CHECK(ID3D12Resource_Map(urb, 0, &ur, (void **)&u));
        for (int i = 0; i < 256; i++) if (u[i] != 0xC0FFEE11) { printf("FAIL descriptor emulation: u[%d]=%#x\n", i, u[i]); return 1; }
        printf("PASS descriptor emulation (raw memcpy into shader-visible heap -> GPU clear via shadow)\n");
    }
    printf("PASS d3d12 smoke%s: ", xbox ? " (d3d12_xs wrapper)" : "");
    printf("device+queue+fence+copy/readback of %llu bytes\n", (unsigned long long)N);
    return 0;
}
