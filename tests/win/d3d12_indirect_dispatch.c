/* d3d12_xs: ExecuteIndirect with a translated RDNA2 compute PSO (MIT OR Apache-2.0).
 *
 * GPU-driven titles size compute passes from argument buffers that earlier
 * GPU passes write (culling, compaction, draw-argument builders). Until
 * 2026-12-02 d3d12_xs skipped every ExecuteIndirect whose bound PSO was a
 * translated Xbox-native compute PSO (device slot 67), so those producers
 * never ran and later indirect draws consumed stale argument records
 * (story-loading.md 12.19). This test binds a synthetic slot-67 PSO and
 * checks that ExecuteIndirect dispatches exactly the recorded group counts:
 *
 *   single      DISPATCH signature, one command at a nonzero offset (3x2x1).
 *   count-0     same, with a count buffer holding 0: nothing runs.
 *   count-5     count buffer 5 with MaxCommandCount 1: one command runs.
 *   two         stride 16, MaxCommandCount 2: (1x1x1) + (2x1x1).
 *   dispatch-l2 Xbox DISPATCH_L2 signature (type 105, flags 0; the backend
 *               rejects it): same layout as DISPATCH (2x1x1).
 *   dispatch-x  list slot 80 DispatchX(3, 2, 1, W32 | ENABLE_OUT_OF_ORDER):
 *               hint flags only, so it dispatches like Dispatch. Until
 *               2026-12-02 slot 80 was unimplemented and XboxBvhBuilder.dll's
 *               dispatches were dropped.
 *   threads-*   DispatchX with D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS:
 *               the counts are total threads (GDKX), so exactly that many
 *               lanes run: ceil(n / 64) groups with the tail lanes masked
 *               (abi.rs ABI 10). 64 (exact), 100 and 1 (partial groups),
 *               70x3 (2D) and 0 (nothing). Until 2026-12-04 these were
 *               skipped (story-loading 12.28).
 *
 * It also checks list slot 148 AllocateFromCommandAllocatorX: aligned,
 * writable title memory (the unimplemented trace had returned 0x80004001 as
 * the pointer), a fresh block per call, large requests, and rewinding when
 * the allocator is Reset.
 *
 * The program (wave32, 64 threads per group, llvm-mc gfx1030 encodings):
 *   s_mov_b32 s8, s4 ; s_mov_b32 s9, 0 ; s_load_dwordx4 s[8:11], s[8:9], 0
 *   s_waitcnt lgkmcnt(0) ; v_mov_b32 v1, 1
 *   buffer_atomic_add v1, off, s[8:11], 0 ; s_endpgm
 * so the counter ends at 64 x (groups dispatched). One hardware binding: UAV u0
 * in root table 0, table dword 0, user SGPR 4. */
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
#define BYTES 256u
#define LANES 64u

typedef HRESULT(WINAPI *PFN_XboxCreate)(void *, const void *, REFIID, void **);
typedef HRESULT(WINAPI *PFN_NativePso)(ID3D12Device *, const uint64_t *, const GUID *, void **);
typedef UINT64 (*PFN_TitleHandle)(void *); /* title ABI: 8-byte aggregate in RAX */
/* Xbox list slot 61 = desktop ExecuteIndirect (59). */
/* Xbox list slot 80 = DispatchX, slot 148 = AllocateFromCommandAllocatorX (GDKX tables). */
typedef void(WINAPI *PFN_DispatchX)(void *, UINT, UINT, UINT, UINT);
typedef void *(WINAPI *PFN_AllocateX)(void *, UINT, UINT);
typedef void(WINAPI *PFN_ExecuteIndirect)(void *, ID3D12CommandSignature *, UINT, ID3D12Resource *, UINT64,
                                          ID3D12Resource *, UINT64);

static const uint32_t hw[7] = {0x4005cf00, 0x6c090102, 0, 0x00010040, 1 | 0x10u << 16, 0x402c0349, 0x00018190};
static const uint32_t shader_id[5] = {0x1a7ede5c, 4, 0, 0, 0};
static const uint32_t code[] = {
    0xbe880304, 0xbe890380, 0xf4080204, 0xfa000000, 0xbf8cc07f, 0x7e020281, 0xe0c80000, 0x80020100, 0xbf810000,
};
/* Header {version, payload bytes, code dwords, 0, 0, records << 15 | format},
 * then a hardware binding (0x41: UAV in table, dword 0, u0, buffer, 4 dwords
 * from user SGPR 4, root parameter 0), its declaration (0x42) and a digest (0x43). */
static const uint32_t bindings[6 + 3 * 8] = {
    0x403, (6 + 3 * 8) * 4 - 20, sizeof code / 4, 0, 0, 3u << 15 | 0x440,
    0x41, 0x303, 0, 0, 1, 0x0404, UINT32_MAX, 0,
    0x42, 0, 0x000b0101, 0, 0, 0, UINT32_MAX, 0,
    0x43, 0x6c61746e, 0x64657365, 0x63736564, 0x00000032, 0, 0, 0,
};

static ID3D12Device *dev;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12RootSignature *root;
static ID3D12PipelineState *pso;
static ID3D12DescriptorHeap *heap;
static UINT64 heap_gpu;
static ID3D12Fence *fence;
static UINT64 fence_value;
static ID3D12Resource *counter, *readback, *zeros, *args;

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = {.Type = type};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = BYTES, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags};
    ID3D12Resource *r = NULL;
    return SUCCEEDED(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, NULL,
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

static int wait_gpu(void) {
    CHECK(ID3D12CommandQueue_Signal(queue, fence, ++fence_value));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, ev));
    DWORD w = WaitForSingleObject(ev, 30000);
    CloseHandle(ev);
    if (w != WAIT_OBJECT_0) FAILF("GPU timeout (device removed: %#lx)", (unsigned long)ID3D12Device_GetDeviceRemovedReason(dev));
    return 0;
}

static ID3D12CommandSignature *signature(UINT type, UINT stride) {
    D3D12_INDIRECT_ARGUMENT_DESC a;
    memset(&a, 0, sizeof a);
    a.Type = (D3D12_INDIRECT_ARGUMENT_TYPE)type; /* DispatchL2.Flags (the union) stays 0 */
    D3D12_COMMAND_SIGNATURE_DESC d = {.ByteStride = stride, .NumArgumentDescs = 1, .pArgumentDescs = &a};
    ID3D12CommandSignature *s = NULL;
    return SUCCEEDED(ID3D12Device_CreateCommandSignature(dev, &d, NULL, &IID_ID3D12CommandSignature, (void **)&s)) ? s : NULL;
}

/* DispatchX arguments of a run_case without a signature. */
static UINT dx_x = 3, dx_y = 2, dx_z = 1, dx_flags = 0x8000 | 0x40;
/* Zeroes the counter, runs one ExecuteIndirect, returns the counter. */
static int run_case(const char *name, ID3D12CommandSignature *sig, UINT max, UINT64 off, ID3D12Resource *count,
                    UINT64 coff, uint32_t want) {
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    D3D12_RESOURCE_BARRIER b = transition(counter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, counter, 0, zeros, 0, BYTES);
    b = transition(counter, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &heap);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){heap_gpu});
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    if (sig)
        ((PFN_ExecuteIndirect)(*(void ***)list)[61])(list, sig, max, args, off, count, coff);
    else /* default DispatchX(3, 2, 1, D3D12XBOX_DISPATCH_FLAG_W32 | ENABLE_OUT_OF_ORDER) */
        ((PFN_DispatchX)(*(void ***)list)[80])(list, dx_x, dx_y, dx_z, dx_flags);
    b = transition(counter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, counter, 0, BYTES);
    b = transition(counter, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
    if (wait_gpu()) return 1;
    uint32_t *m = NULL;
    D3D12_RANGE r = {0, 4};
    CHECK(ID3D12Resource_Map(readback, 0, &r, (void **)&m));
    uint32_t got = m[0];
    ID3D12Resource_Unmap(readback, 0, NULL);
    printf("%s %-12s counter %u want %u\n", got == want ? "ok  " : "FAIL", name, got, want);
    return got != want;
}

int main(void) {
    vs_xbox_list = 1; /* the list under test is a d3d12_xs Xbox wrapper */
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE x = LoadLibraryA("d3d12_xs.dll");
    PFN_XboxCreate create = x ? (PFN_XboxCreate)(void *)GetProcAddress(x, "D3D12XboxCreateDevice") : NULL;
    if (!create) FAILF("load d3d12_xs");
    uint32_t params[20] = {0x00020004, 0, 0x00100000};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&dev));

    D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8, 0, 0, 0};
    D3D12_ROOT_PARAMETER param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
                                  .DescriptorTable = {1, &range}};
    D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = NULL, *err = NULL;
    CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err));
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                           &IID_ID3D12RootSignature, (void **)&root));
    /* Xbox-native compute PSO (+0x218): {root signature, HwState, 0x1c, ShaderId, 0x14, code, size, bindings, size}. */
    uint64_t desc[9] = {(uint64_t)(uintptr_t)root, (uint64_t)(uintptr_t)hw, sizeof hw, (uint64_t)(uintptr_t)shader_id,
                        sizeof shader_id, (uint64_t)(uintptr_t)code, sizeof code, (uint64_t)(uintptr_t)bindings,
                        sizeof bindings};
    CHECK(((PFN_NativePso)(*(void ***)dev)[67])(dev, desc, &IID_ID3D12PipelineState, (void **)&pso));

    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
    const UINT64 heap_cpu = ((PFN_TitleHandle)(*(void ***)heap)[9])(heap);
    heap_gpu = ((PFN_TitleHandle)(*(void ***)heap)[10])(heap);

    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
                                              (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
                                         &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    counter = buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    readback = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    zeros = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    args = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!counter || !readback || !zeros || !args) FAILF("buffers");
    uint32_t *zm = NULL, *am = NULL;
    CHECK(ID3D12Resource_Map(zeros, 0, NULL, (void **)&zm));
    CHECK(ID3D12Resource_Map(args, 0, NULL, (void **)&am));
    memset(zm, 0, BYTES);
    memset(am, 0, BYTES);
    am[4] = 3, am[5] = 2, am[6] = 1;                 /* +0x10: 3x2x1 */
    am[16] = 1, am[17] = 1, am[18] = 1;              /* +0x40: 1x1x1 (stride 16 record 0) */
    am[20] = 2, am[21] = 1, am[22] = 1;              /* +0x50: 2x1x1 (record 1; also the DISPATCH_L2 record) */
    am[32] = 0;                                      /* +0x80: count 0 */
    am[33] = 5;                                      /* +0x84: count 5 */

    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER};
    u.Buffer.NumElements = BYTES / 4;
    u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    ID3D12Device_CreateUnorderedAccessView(dev, counter, NULL, &u, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)heap_cpu});

    ID3D12CommandSignature *s12 = signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, 12);
    ID3D12CommandSignature *s16 = signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, 16);
    ID3D12CommandSignature *l2 = signature(105 /* D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_L2 */, 12);
    if (!s12 || !s16 || !l2) FAILF("command signatures");

    int fail = 0;
    fail |= run_case("single", s12, 1, 0x10, NULL, 0, 6 * LANES);
    fail |= run_case("count-0", s12, 1, 0x10, args, 0x80, 0);
    fail |= run_case("count-5", s12, 1, 0x10, args, 0x84, 6 * LANES);
    fail |= run_case("two", s16, 2, 0x40, NULL, 0, 3 * LANES);
    fail |= run_case("dispatch-l2", l2, 1, 0x50, NULL, 0, 2 * LANES);
    fail |= run_case("dispatch-x", NULL, 0, 0, NULL, 0, 6 * LANES);
    static const struct { const char *name; UINT x, y, z; uint32_t want; } thr[] = {
        {"threads-64", 64, 1, 1, 64}, {"threads-100", 100, 1, 1, 100}, {"threads-1", 1, 1, 1, 1},
        {"threads-2d", 70, 3, 1, 210}, {"threads-0", 0, 1, 1, 0}};
    dx_flags = 0x20 | 0x8000; /* USE_THREAD_DIMENSIONS | W32 */
    for (unsigned i = 0; i < sizeof thr / sizeof *thr; i++) {
        dx_x = thr[i].x, dx_y = thr[i].y, dx_z = thr[i].z;
        fail |= run_case(thr[i].name, NULL, 0, 0, NULL, 0, thr[i].want);
    }
    if (fail) return 1;

    /* AllocateFromCommandAllocatorX on an open list. */
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    PFN_AllocateX allocate = (PFN_AllocateX)(*(void ***)list)[148];
    uint8_t *a0 = allocate(list, 0xa8, 0x10), *a1 = allocate(list, 0x30, 0x100), *big = allocate(list, 3u << 20, 0x10);
    if (!a0 || !a1 || !big || ((uintptr_t)a0 & 0xf) || ((uintptr_t)a1 & 0xff)) FAILF("allocate %p %p %p", a0, a1, big);
    if (a1 < a0 + 0xa8 && a1 + 0x30 > a0) FAILF("allocations overlap: %p+0xa8, %p+0x30", a0, a1);
    memset(a0, 0x5a, 0xa8), memset(a1, 0xa5, 0x30), memset(big, 1, 3u << 20);
    if (a0[0xa7] != 0x5a) FAILF("first block overwritten");
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12CommandAllocator_Reset(alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
    uint8_t *again = allocate(list, 0xa8, 0x10);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    if (again != a0) FAILF("allocator Reset did not rewind: %p then %p", a0, again);
    printf("ok   allocate-x   %p %p %p, rewound on Reset\n", a0, a1, big);
    printf("PASS d3d12 indirect dispatch: ExecuteIndirect and DispatchX run translated RDNA2 compute with the recorded group counts\n");
    return 0;
}
