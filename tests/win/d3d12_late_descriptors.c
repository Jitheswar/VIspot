/* d3d12_xs: descriptors are read when the GPU executes, not when the work is
 * recorded (MIT OR Apache-2.0).
 *
 * D3D12 reads a root descriptor table's descriptors when the GPU executes the
 * work, so a title may write them after recording the dispatch and before
 * ExecuteCommandLists (story-loading.md 12.15-12.16). This test records an
 * RDNA2 dispatch through d3d12_xs (a synthetic Xbox-native compute PSO, device
 * slot 67 / +0x218), then writes or changes the descriptor it stores through,
 * then executes, and checks which buffer the GPU wrote:
 *
 *   heap-create  heap slot empty at record; CreateUnorderedAccessView after.
 *   heap-copy    heap slot holds view A at record; the title copies view B's
 *                32-byte record over it with a plain store after recording
 *                (Xbox "direct manipulation of descriptors").
 *   raw-before   raw table (title memory, bound at CPU + heap delta as the
 *                title does) written before recording (baseline).
 *   raw-late     raw table holds view A at record; view B's record is copied
 *                over it after recording.
 *
 * The program (wave32, 64 threads, llvm-mc gfx1030 encodings):
 *   s_mov_b32 s8, s4 ; s_mov_b32 s9, 0 ; s_load_dwordx4 s[8:11], s[8:9], 0
 *   s_waitcnt lgkmcnt(0) ; v_mov_b32 v1, MAGIC
 *   buffer_store_dword v1, off, s[8:11], 0 ; s_endpgm
 * with one hardware binding: UAV u0 in root table 0, table dword 0, user SGPR 4. */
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
#define MAGIC 0x600df00du
#define BYTES 256u

typedef HRESULT(WINAPI *PFN_XboxCreate)(void *, const void *, REFIID, void **);
typedef HRESULT(WINAPI *PFN_NativePso)(ID3D12Device *, const uint64_t *, const GUID *, void **);
typedef UINT64 (*PFN_TitleHandle)(void *); /* title ABI: 8-byte aggregate in RAX */

static const uint32_t hw[7] = {0x4005cf00, 0x6c090102, 0, 0x00010040, 1 | 0x10u << 16, 0x402c0349, 0x00018190};
static const uint32_t shader_id[5] = {0x1a7ede5c, 3, 0, 0, 0};
static const uint32_t code[] = {
    0xbe880304, 0xbe890380, 0xf4080204, 0xfa000000, 0xbf8cc07f, 0x7e0202ff, MAGIC, 0xe0700000, 0x80020100, 0xbf810000,
};
/* Header {version, payload bytes, code dwords, 0, 0, records << 15 | format},
 * then a hardware binding (0x41: UAV in table, dword 0, u0, buffer, 4 dwords
 * from user SGPR 4, root parameter 0), its declaration (0x42) and a digest (0x43). */
static const uint32_t bindings[6 + 3 * 8] = {
    0x403, (6 + 3 * 8) * 4 - 20, sizeof code / 4, 0, 0, 3u << 15 | 0x440,
    0x41, 0x303, 0, 0, 1, 0x0404, UINT32_MAX, 0,
    0x42, 0, 0x000b0101, 0, 0, 0, UINT32_MAX, 0,
    0x43, 0x6c61746e, 0x64657365, 0x63736564, 0x00000031, 0, 0, 0,
};

/* VA-map variant (llvm-mc gfx1030, wave32). SMEM reads a title VA
 * from root CBV b0, then reads the first dword through that VA. A GLOBAL x2
 * load begins four bytes before the end and must return zero for both
 * dwords. The BVH instruction with reserved type 7 marks this as a
 * traversal module. Store the OR of the three loads through table UAV u0. */
static const uint32_t va_code[] = {
    0xf4040280, 0xfa000000, 0xbf8cc07f, 0xf4000305, 0xfa000000,
    0xbe880304, 0xbe890380, 0xf4080104, 0xfa000000, 0xbf8cc07f,
    0x7e020280, 0xdc3480fc, 0x020a0001, 0xbf8c3f70, 0x38040702,
    0xd51c0002, 0x02001902, 0x7e280287, 0xf1989f01, 0x00041014,
    0xbf8c3f70, 0xe0700000, 0x80010200, 0xbf810000,
};
static const uint32_t va_bindings[6 + 4 * 8] = {
    0x403, (6 + 4 * 8) * 4 - 20, sizeof va_code / 4, 0, 0, 4u << 15 | 0x440,
    0x41, 0x303, 0, 0, 1, 0x0404, UINT32_MAX, 0,
    0x41, 0x102, 0, 0, 1, 0x010002, UINT32_MAX, 0,
    0x42, 0, 0x000b0101, 0, 0, 0, UINT32_MAX, 0,
    0x43, 0x7469746c, 0x2d76616d, 0x61702d31, 0, 0, 0, 0,
};

static ID3D12Device *dev;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc, *clear_alloc;
static ID3D12GraphicsCommandList *list, *clear_list;
static ID3D12RootSignature *root;
static ID3D12PipelineState *pso;
static ID3D12DescriptorHeap *heap, *cpu_heap;
static UINT64 heap_cpu, heap_gpu, staging_cpu;
static ID3D12Fence *fence;
static UINT64 fence_value;
static ID3D12Resource *buf[2], *readback[2];

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = {.Type = type};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = BYTES, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags};
    ID3D12Resource *r = NULL;
    return SUCCEEDED(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, NULL,
                                                          &IID_ID3D12Resource, (void **)&r)) ? r : NULL;
}

static void uav(ID3D12Resource *r, UINT64 cpu) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER};
    u.Buffer.NumElements = BYTES / 4;
    u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    ID3D12Device_CreateUnorderedAccessView(dev, r, NULL, &u, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)cpu});
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

static int wait_gpu(void) {
    CHECK(ID3D12CommandQueue_Signal(queue, fence, ++fence_value));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, ev));
    DWORD w = WaitForSingleObject(ev, 30000);
    CloseHandle(ev);
    if (w != WAIT_OBJECT_0) FAILF("GPU timeout (device removed: %#lx)", (unsigned long)ID3D12Device_GetDeviceRemovedReason(dev));
    return 0;
}

/* Zeroes both buffers (ClearUnorderedAccessView needs a shader-visible slot,
 * so copy from a zeroed upload buffer instead). */
static ID3D12Resource *zeros, *address_cb;
static int clear_buffers(void) {
    ID3D12GraphicsCommandList *l = clear_list;
    CHECK(ID3D12CommandAllocator_Reset(clear_alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(l, clear_alloc, NULL));
    D3D12_RESOURCE_BARRIER b[2];
    for (int i = 0; i < 2; i++) b[i] = transition(buf[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_ResourceBarrier(l, 2, b);
    for (int i = 0; i < 2; i++) ID3D12GraphicsCommandList_CopyBufferRegion(l, buf[i], 0, zeros, 0, BYTES);
    for (int i = 0; i < 2; i++) b[i] = transition(buf[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12GraphicsCommandList_ResourceBarrier(l, 2, b);
    CHECK(ID3D12GraphicsCommandList_Close(l));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&l);
    return wait_gpu();
}

/* Executes the recorded `list` and reads the first dword of each buffer back. */
static int execute_and_read(const char *name, uint32_t out[2]) {
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
    if (wait_gpu()) return 1;
    for (int i = 0; i < 2; i++) {
        uint32_t *m = NULL;
        D3D12_RANGE r = {0, BYTES};
        CHECK(ID3D12Resource_Map(readback[i], 0, &r, (void **)&m));
        out[i] = m[0];
        ID3D12Resource_Unmap(readback[i], 0, NULL);
    }
    printf("%-12s A %08x B %08x\n", name, out[0], out[1]);
    return 0;
}

/* Records the dispatch with root table 0 at `table`, runs `late` between
 * recording and execution, executes, and returns the first dword of each buffer. */
static int run_case(const char *name, UINT64 table, void (*late)(void *), void *arg, uint32_t out[2]) {
    if (clear_buffers()) return 1;
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &heap);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){table});
    if (address_cb)
        ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(list, 1, ID3D12Resource_GetGPUVirtualAddress(address_cb));
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    D3D12_RESOURCE_BARRIER b[2];
    for (int i = 0; i < 2; i++) b[i] = transition(buf[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 2, b);
    for (int i = 0; i < 2; i++) ID3D12GraphicsCommandList_CopyBufferRegion(list, readback[i], 0, buf[i], 0, BYTES);
    for (int i = 0; i < 2; i++) b[i] = transition(buf[i], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 2, b);
    if (late) late(arg); /* after recording the dispatch, before Close / ExecuteCommandLists */
    CHECK(ID3D12GraphicsCommandList_Close(list));
    return execute_and_read(name, out);
}

/* Late writers. */
static void late_create(void *slot) { uav(buf[1], *(UINT64 *)slot); }
static void late_copy(void *dst) { memcpy(dst, (const void *)(uintptr_t)staging_cpu, 32); } /* view B's record */

struct va_source {
    ID3D12Resource *resource;
    uint64_t *address;
};

static void late_va_source(void *arg) {
    struct va_source *source = arg;
    source->resource = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *map = NULL;
    if (!source->resource || FAILED(ID3D12Resource_Map(source->resource, 0, NULL, &map))) return;
    ((uint32_t *)map)[0] = MAGIC;
    ((uint32_t *)map)[BYTES / 4 - 1] = 0xffffffffu;
    *source->address = ID3D12Resource_GetGPUVirtualAddress(source->resource);
}

int main(int argc, char **argv) {
    BOOL va_test = argc > 1 && !strcmp(argv[1], "--va-map");
    vs_xbox_list = 1; /* the list under test is a d3d12_xs Xbox wrapper */
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE x = LoadLibraryA("d3d12_xs.dll");
    PFN_XboxCreate create = x ? (PFN_XboxCreate)(void *)GetProcAddress(x, "D3D12XboxCreateDevice") : NULL;
    if (!create) FAILF("load d3d12_xs");
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));

    D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8, 0, 0, 0};
    D3D12_ROOT_PARAMETER params_rs[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {0, 0}},
    };
    D3D12_ROOT_SIGNATURE_DESC rsd = {va_test ? 2 : 1, params_rs, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = NULL, *err = NULL;
    CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err));
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                           &IID_ID3D12RootSignature, (void **)&root));
    /* Xbox-native compute PSO (+0x218): {root signature, HwState, 0x1c, ShaderId, 0x14, code, size, bindings, size}. */
    uint64_t desc[9] = {(uint64_t)(uintptr_t)root, (uint64_t)(uintptr_t)hw, sizeof hw, (uint64_t)(uintptr_t)shader_id,
                        sizeof shader_id, (uint64_t)(uintptr_t)code, sizeof code, (uint64_t)(uintptr_t)bindings,
                        sizeof bindings};
    if (va_test) {
        desc[5] = (uintptr_t)va_code;
        desc[6] = sizeof va_code;
        desc[7] = (uintptr_t)va_bindings;
        desc[8] = sizeof va_bindings;
    }
    CHECK(((PFN_NativePso)(*(void ***)dev)[67])(dev, desc, &IID_ID3D12PipelineState, (void **)&pso));

    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
    heap_cpu = ((PFN_TitleHandle)(*(void ***)heap)[9])(heap);
    heap_gpu = ((PFN_TitleHandle)(*(void ***)heap)[10])(heap);
    D3D12_DESCRIPTOR_HEAP_DESC cd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &cd, &IID_ID3D12DescriptorHeap, (void **)&cpu_heap));
    const UINT64 cpu_heap_start = ((PFN_TitleHandle)(*(void ***)cpu_heap)[9])(cpu_heap);

    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
                                              (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
                                         &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
                                              (void **)&clear_alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, clear_alloc, NULL,
                                         &IID_ID3D12GraphicsCommandList, (void **)&clear_list));
    CHECK(ID3D12GraphicsCommandList_Close(clear_list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    for (int i = 0; i < 2; i++) {
        buf[i] = buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        readback[i] = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!buf[i] || !readback[i]) FAILF("buffers");
    }
    zeros = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *zm = NULL;
    if (!zeros || FAILED(ID3D12Resource_Map(zeros, 0, NULL, &zm))) FAILF("zero buffer");
    memset(zm, 0, BYTES);
    /* Views A and B in a CPU-only heap: their 32-byte records are what a title copies around. */
    const UINT64 staging_a = cpu_heap_start;
    staging_cpu = cpu_heap_start + 32;
    uav(buf[0], staging_a);
    uav(buf[1], staging_cpu);

    int fail = 0;
    uint32_t out[2];
    if (va_test) {
        address_cb = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        void *map = NULL;
        if (!address_cb) FAILF("address CBV");
        CHECK(ID3D12Resource_Map(address_cb, 0, NULL, &map));
        struct va_source source = {NULL, map};
        uav(buf[1], heap_cpu);
        if (run_case("va-added-after-record", heap_gpu, late_va_source, &source, out)) return 1;
        if (!source.resource || !*source.address || out[0] || out[1] != MAGIC)
            FAILF("late VA snapshot did not resolve the source or contain the boundary read");
        ID3D12Resource_Release(source.resource);
        if (clear_buffers() || execute_and_read("va-removed", out)) return 1;
        if (out[0] || out[1]) FAILF("resubmission used a released title VA");
        /* Give the fence watcher time to retire and print the debug record. */
        if (GetEnvironmentVariableA("VISPOT_BVH_VA_CHECK", NULL, 0)) Sleep(200);
        printf("PASS d3d12 title VA map\n");
        return 0;
    }
#define EXPECT(name, a, b) do { if (out[0] != (a) || out[1] != (b)) { \
    printf("FAIL %s: want A %08x B %08x\n", name, (unsigned)(a), (unsigned)(b)); fail = 1; } } while (0)

    /* Baseline: view B in heap slot 0 before recording. */
    uav(buf[1], heap_cpu);
    if (run_case("heap-before", heap_gpu, NULL, NULL, out)) return 1;
    EXPECT("heap-before", 0, MAGIC);

    /* Heap slot 8 empty at record; the view is created after recording. */
    UINT64 slot8 = heap_cpu + 8 * 32;
    if (run_case("heap-create", heap_gpu + 8 * 32, late_create, &slot8, out)) return 1;
    EXPECT("heap-create", 0, MAGIC);

    /* Heap slot 16 holds A at record; B's record is stored over it afterwards. */
    memcpy((void *)(uintptr_t)(heap_cpu + 16 * 32), (const void *)(uintptr_t)staging_a, 32);
    if (run_case("heap-copy", heap_gpu + 16 * 32, late_copy, (void *)(uintptr_t)(heap_cpu + 16 * 32), out)) return 1;
    EXPECT("heap-copy", 0, MAGIC);

    /* Raw tables in title memory, bound at CPU address + (heap GPU start - CPU
     * start), as the title binds its descriptor rings (vkexec.c raw_cpu_of). */
    uint8_t *raw = VirtualAlloc(NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!raw) FAILF("raw table memory");
    const UINT64 delta = heap_gpu - heap_cpu;
    memcpy(raw, (const void *)(uintptr_t)staging_cpu, 32);
    if (run_case("raw-before", (UINT64)(uintptr_t)raw + delta, NULL, NULL, out)) return 1;
    EXPECT("raw-before", 0, MAGIC);

    memcpy(raw + 4096, (const void *)(uintptr_t)staging_a, 32);
    if (run_case("raw-late", (UINT64)(uintptr_t)(raw + 4096) + delta, late_copy, raw + 4096, out)) return 1;
    EXPECT("raw-late", 0, MAGIC);

    /* Executing the same closed list again reads the table again: A this time. */
    memcpy(raw + 4096, (const void *)(uintptr_t)staging_a, 32);
    if (clear_buffers() || execute_and_read("raw-again", out)) return 1;
    EXPECT("raw-again", MAGIC, 0);

    if (fail) return 1;
    printf("PASS d3d12 late descriptors: heap and raw-table descriptors written after recording reach the GPU\n");
    return 0;
}
