/* d3d12_xs RDNA2 executor end-to-end test, Windows side (MIT OR Apache-2.0).
 *
 * Drives one FidelityFX ACCC compute shader through d3d12_xs exactly as a
 * title would: D3D12XboxCreateDevice, CreateComputePipelineStateX (+0x1f0),
 * a title descriptor heap with UAV/SRV buffer views, root tables + root CBVs,
 * SetPipelineState, Dispatch, readback. Inputs, the root-signature layout and
 * the container's location come from `vkexec_e2e prepare` (Linux); the shader
 * container is read from the game's DLL (opened read-only) at test time, and
 * the readbacks are compared by `vkexec_e2e compare`.
 *
 * Usage: vkexec_e2e.exe <spec dir> <fidelityfx dll path>
 * Orchestrated by shims/d3d12_xs/tests/run.sh. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include "vs_xbox_list.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } while (0)
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) FAILF("%s -> %#lx (line %d)", #x, (unsigned long)hr_, __LINE__); } while (0)

typedef HRESULT(WINAPI *PFN_XboxCreate)(void *, const void *, REFIID, void **);
typedef HRESULT(WINAPI *PFN_ComputePsoX)(void *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, void *, void *,
                                         REFIID, void **);
typedef UINT64 (*PFN_TitleHandle)(void *); /* title ABI: 8-byte aggregate in RAX */

#define MAX_PARAMS 16
#define MAX_RANGES 8
#define MAX_BUFS 8

static struct {
    uint64_t off, len, fnv;
    UINT groups[3];
    UINT nparams;
    D3D12_ROOT_PARAMETER params[MAX_PARAMS];
    D3D12_DESCRIPTOR_RANGE ranges[MAX_PARAMS][MAX_RANGES];
    UINT table_base[MAX_PARAMS];
    int is_table[MAX_PARAMS];
    UINT nbufs;
    struct { char kind[8]; UINT param, slot; UINT64 bytes; } buf[MAX_BUFS];
} spec;

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static void *read_file(const char *path, uint64_t off, uint64_t len) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    uint8_t *p = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)len);
    LARGE_INTEGER o = {.QuadPart = (LONGLONG)off};
    DWORD got = 0, total = 0;
    if (p && SetFilePointerEx(f, o, NULL, FILE_BEGIN))
        while (total < len && ReadFile(f, p + total, (DWORD)(len - total), &got, NULL) && got) total += got;
    CloseHandle(f);
    if (total != len) { HeapFree(GetProcessHeap(), 0, p); return NULL; }
    return p;
}

static int write_file(const char *path, const void *p, uint64_t len) {
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD put = 0;
    int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, p, (DWORD)len, &put, NULL) && put == len;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    return ok;
}

static int parse_spec(const char *dir) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\spec.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    int cur = -1;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b, c;
        unsigned p, n, base, t, num, reg, space, off, k, slot;
        char kind[8];
        if (sscanf(line, "container %llu %llu %llx", &a, &b, &c) == 3) { spec.off = a; spec.len = b; spec.fnv = c; }
        else if (sscanf(line, "groups %u %u %u", &spec.groups[0], &spec.groups[1], &spec.groups[2]) == 3) {}
        else if (sscanf(line, "params %u", &spec.nparams) == 1 && spec.nparams <= MAX_PARAMS) {}
        else if (sscanf(line, "table %u %u %u", &p, &n, &base) == 3 && p < MAX_PARAMS && n <= MAX_RANGES) {
            cur = (int)p;
            spec.is_table[p] = 1;
            spec.table_base[p] = base;
            spec.params[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            spec.params[p].DescriptorTable.pDescriptorRanges = spec.ranges[p];
        } else if (sscanf(line, "range %u %u %u %u %u", &t, &num, &reg, &space, &off) == 5 && cur >= 0) {
            D3D12_ROOT_DESCRIPTOR_TABLE *dt = &spec.params[cur].DescriptorTable;
            if (dt->NumDescriptorRanges >= MAX_RANGES) return 0;
            spec.ranges[cur][dt->NumDescriptorRanges++] =
                (D3D12_DESCRIPTOR_RANGE){(D3D12_DESCRIPTOR_RANGE_TYPE)t, num, reg, space, off};
        } else if (sscanf(line, "cbv %u %u %u", &p, &reg, &space) == 3 && p < MAX_PARAMS) {
            spec.params[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            spec.params[p].Descriptor.ShaderRegister = reg;
            spec.params[p].Descriptor.RegisterSpace = space;
        } else if (sscanf(line, "buffer %u %3s %u %u %llu", &k, kind, &p, &slot, &a) == 5 && k < MAX_BUFS) {
            snprintf(spec.buf[k].kind, sizeof spec.buf[k].kind, "%s", kind);
            spec.buf[k].param = p;
            spec.buf[k].slot = slot;
            spec.buf[k].bytes = a;
            if (k + 1 > spec.nbufs) spec.nbufs = k + 1;
        }
    }
    fclose(f);
    return spec.len && spec.nparams && spec.nbufs;
}

static ID3D12Resource *buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS fl,
                              D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp = {.Type = type};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = fl};
    ID3D12Resource *r = NULL;
    return SUCCEEDED(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, st, NULL,
                                                          &IID_ID3D12Resource, (void **)&r)) ? r : NULL;
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

int main(int argc, char **argv) {
    vs_xbox_list = 1; /* the list under test is a d3d12_xs Xbox wrapper */
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 3 && argc != 4) FAILF("usage: vkexec_e2e.exe <spec dir> <fidelityfx dll> [native]");
    const int native = argc == 4 && !strcmp(argv[3], "native");
    const char *dir = argv[1];
    if (!parse_spec(dir)) FAILF("cannot parse %s\\spec.txt", dir);
    uint8_t *code = read_file(argv[2], spec.off, spec.len); /* read-only open, memory only */
    if (!code) FAILF("cannot read shader container from %s", argv[2]);
    if (fnv1a(code, spec.len) != spec.fnv || memcmp(code, "DXBC", 4)) FAILF("shader container mismatch");

    HMODULE x = LoadLibraryA("d3d12_xs.dll");
    PFN_XboxCreate create = x ? (PFN_XboxCreate)(void *)GetProcAddress(x, "D3D12XboxCreateDevice") : NULL;
    if (!create) FAILF("load d3d12_xs");
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    ID3D12Device *dev = NULL;
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));

    /* Root signature (desktop 1.0 layout of the container's RTS0). */
    D3D12_ROOT_SIGNATURE_DESC rsd = {spec.nparams, spec.params, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = NULL, *err = NULL;
    CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err));
    ID3D12RootSignature *rs = NULL;
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                           &IID_ID3D12RootSignature, (void **)&rs));

    /* Xbox CreateComputePipelineStateX (+0x1f0, device slot 62). */
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {.pRootSignature = rs, .CS = {code, (SIZE_T)spec.len}};
    ID3D12PipelineState *pso = NULL;
    if (native) {
        /* Xbox-native compute PSO (+0x218, device slot 67): the FSPX section
         * bodies of the container's ACCC chunk handed over separately, as the
         * title does (analysis/native-pso.md). */
        const uint8_t *fspx = NULL;
        uint32_t nchunks = *(const uint32_t *)(code + 28);
        for (uint32_t i = 0; i < nchunks && !fspx; i++) {
            uint32_t off = *(const uint32_t *)(code + 32 + 4 * i);
            if (!memcmp(code + off, "ACCC", 4)) fspx = code + off + 8;
        }
        if (!fspx || memcmp(fspx, "FSPX", 4)) FAILF("no ACCC/FSPX chunk");
        uint64_t desc[9] = {(uint64_t)(uintptr_t)rs};
        static const uint32_t kinds[4] = {0, 1, 6, 7}; /* HwState, ShaderId, code, bindings */
        for (uint32_t k = 0; k < 4; k++)
            for (uint32_t i = 0; i < *(const uint32_t *)(fspx + 8); i++) {
                const uint32_t *e = (const uint32_t *)(fspx + 16 + 16 * i);
                if (e[0] != kinds[k]) continue;
                desc[1 + 2 * k] = (uint64_t)(uintptr_t)(fspx + e[1]);
                desc[2 + 2 * k] = e[2];
            }
        typedef HRESULT(WINAPI * PFN_NativePso)(ID3D12Device *, const uint64_t *, const GUID *, void **);
        CHECK(((PFN_NativePso)(*(void ***)dev)[67])(dev, desc, &IID_ID3D12PipelineState, (void **)&pso));
    } else {
        CHECK(((PFN_ComputePsoX)(*(void ***)dev)[62])(dev, &pd, NULL, NULL, &IID_ID3D12PipelineState, (void **)&pso));
    }

    /* Title descriptor heap (VIspot-owned memory; title ABI getters). */
    UINT ntables = 0;
    for (UINT p = 0; p < spec.nparams; p++) ntables += spec.is_table[p];
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32 * (ntables ? ntables : 1),
                                     D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap *heap = NULL;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
    UINT64 cpu0 = ((PFN_TitleHandle)(*(void ***)heap)[9])(heap), gpu0 = ((PFN_TitleHandle)(*(void ***)heap)[10])(heap);

    ID3D12CommandQueue *q = NULL;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
    ID3D12CommandAllocator *alloc = NULL;
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
                                              (void **)&alloc));
    ID3D12GraphicsCommandList *l = NULL;
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
                                         &IID_ID3D12GraphicsCommandList, (void **)&l));

    ID3D12Resource *gpu[MAX_BUFS] = {0}, *up[MAX_BUFS] = {0}, *rb[MAX_BUFS] = {0};
    D3D12_RESOURCE_BARRIER pre[MAX_BUFS], post[MAX_BUFS];
    UINT npre = 0;
    UINT64 cbv_va = 0;
    for (UINT k = 0; k < spec.nbufs; k++) {
        char path[MAX_PATH];
        snprintf(path, sizeof path, "%s\\in_%u.bin", dir, k);
        uint8_t *data = read_file(path, 0, spec.buf[k].bytes);
        if (!data) FAILF("read %s", path);
        int is_cbv = !strcmp(spec.buf[k].kind, "cbv"), is_uav = !strcmp(spec.buf[k].kind, "uav");
        UINT64 n = spec.buf[k].bytes;
        up[k] = buffer(dev, D3D12_HEAP_TYPE_UPLOAD, n, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        void *m = NULL;
        if (!up[k] || FAILED(ID3D12Resource_Map(up[k], 0, NULL, &m))) FAILF("upload buffer %u", k);
        memcpy(m, data, n);
        HeapFree(GetProcessHeap(), 0, data);
        if (is_cbv) { /* root CBV straight from the upload heap */
            cbv_va = ID3D12Resource_GetGPUVirtualAddress(up[k]);
            continue;
        }
        gpu[k] = buffer(dev, D3D12_HEAP_TYPE_DEFAULT, n, is_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : 0,
                        D3D12_RESOURCE_STATE_COPY_DEST);
        rb[k] = buffer(dev, D3D12_HEAP_TYPE_READBACK, n, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!gpu[k] || !rb[k]) FAILF("buffers for %u", k);
        D3D12_RESOURCE_STATES use = is_uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                           : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        pre[npre] = transition(gpu[k], D3D12_RESOURCE_STATE_COPY_DEST, use);
        post[npre++] = transition(gpu[k], use, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_CPU_DESCRIPTOR_HANDLE h = {(SIZE_T)(cpu0 + (UINT64)spec.buf[k].slot * 32)};
        if (is_uav) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u = {.Format = DXGI_FORMAT_R32_TYPELESS,
                                                  .ViewDimension = D3D12_UAV_DIMENSION_BUFFER};
            u.Buffer.NumElements = (UINT)(n / 4);
            u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            ID3D12Device_CreateUnorderedAccessView(dev, gpu[k], NULL, &u, h);
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC s = {.Format = DXGI_FORMAT_R32_TYPELESS,
                                                 .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
                                                 .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
            s.Buffer.NumElements = (UINT)(n / 4);
            s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            ID3D12Device_CreateShaderResourceView(dev, gpu[k], &s, h);
        }
        ID3D12GraphicsCommandList_CopyBufferRegion(l, gpu[k], 0, up[k], 0, n);
    }
    if (!cbv_va) FAILF("spec has no root CBV");

    ID3D12GraphicsCommandList_ResourceBarrier(l, npre, pre);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &heap);
    ID3D12GraphicsCommandList_SetComputeRootSignature(l, rs);
    for (UINT p = 0; p < spec.nparams; p++) {
        if (spec.is_table[p])
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(
                l, p, (D3D12_GPU_DESCRIPTOR_HANDLE){gpu0 + (UINT64)spec.table_base[p] * 32});
        else /* every root CBV gets the test constants (the shader reads the ones it binds) */
            ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(l, p, cbv_va);
    }
    ID3D12GraphicsCommandList_SetPipelineState(l, pso);
    ID3D12GraphicsCommandList_Dispatch(l, spec.groups[0], spec.groups[1], spec.groups[2]);
    ID3D12GraphicsCommandList_ResourceBarrier(l, npre, post);
    for (UINT k = 0; k < spec.nbufs; k++)
        if (gpu[k]) ID3D12GraphicsCommandList_CopyBufferRegion(l, rb[k], 0, gpu[k], 0, spec.buf[k].bytes);
    CHECK(ID3D12GraphicsCommandList_Close(l));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)l};
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    ID3D12Fence *fence = NULL;
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    CHECK(ID3D12CommandQueue_Signal(q, fence, 1));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, ev));
    if (WaitForSingleObject(ev, 30000) != WAIT_OBJECT_0) FAILF("GPU timeout (device removed: %#lx)",
                                                               (unsigned long)ID3D12Device_GetDeviceRemovedReason(dev));

    for (UINT k = 0; k < spec.nbufs; k++) {
        ID3D12Resource *src = rb[k] ? rb[k] : up[k];
        void *m = NULL;
        D3D12_RANGE r = {0, (SIZE_T)spec.buf[k].bytes};
        CHECK(ID3D12Resource_Map(src, 0, &r, &m));
        char path[MAX_PATH];
        snprintf(path, sizeof path, "%s\\out_%u.bin", dir, k);
        if (!write_file(path, m, spec.buf[k].bytes)) FAILF("write %s", path);
    }
    printf("PASS vkexec e2e: dispatched %ux%ux%u through d3d12_xs, %u buffers read back\n", spec.groups[0],
           spec.groups[1], spec.groups[2], spec.nbufs);
    return 0;
}
