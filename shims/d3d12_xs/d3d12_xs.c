/* d3d12_xs.dll shim (MIT OR Apache-2.0), clean-room.
 *
 * D3D12.X -> desktop D3D12 (vkd3d-proton) translation layer.
 *
 * Evidence (analysis/d3d12x-surface.md, analysis/boot-trace.md):
 *  - D3D12XboxCreateDevice(NULL, params*, IID_ID3D12Device11, out) is called once.
 *  - The Xbox device vtable matches desktop ID3D12Device through slot 41
 *    (+0x40 CreateCommandQueue, +0x48 CreateCommandAllocator, +0x80
 *    CreateRootSignature, +0x148 CreateCommandSignature); later slots diverge.
 *  - Command lists record inline through a cursor at +0x18 bounded by +0x28/+0x30
 *    with vtable fallbacks when "full"; lists must therefore be Xbox-layout
 *    objects (vs_xobj.h) whose bounds force the fallback paths.
 *
 * Phase 1 (this file): real vkd3d-proton device wrapped in an Xbox-layout
 * object; desktop-compatible slots forward, Xbox-specific slots trace.
 */
#define COBJMACROS
#include "vispot_shim.h"
#include <d3d12.h>
#include "vs_xobj.h"
#include "d3d12_xs_internal.h"

/* Struct-returning slots: Xbox titles pass (ret, this, ...); see abi.c. */
VS_FWDSWAP(18) VS_FWDSWAP(25) VS_FWDSWAP(26) VS_FWDRET8(43)

typedef HRESULT(WINAPI *PFN_CreateDevice)(void *adapter, int fl, const GUID *riid, void **out);
typedef HRESULT(WINAPI *PFN_Serialize)(const void *desc, void **blob, void **err);
typedef HRESULT(WINAPI *PFN_CreateDeserializer)(const void *data, SIZE_T size, const GUID *riid,
                                                void **out);

static HMODULE backend;
static PFN_CreateDevice p_create_device;
static PFN_Serialize p_serialize_versioned;
static PFN_CreateDeserializer p_create_deserializer;

/* Loads the desktop D3D12 backend (vkd3d-proton's d3d12.dll in the prefix). */
static int load_backend(void) {
    static volatile LONG done;
    if (InterlockedCompareExchange(&done, 1, 0) == 0) {
        backend = LoadLibraryA("d3d12.dll");
        if (backend) {
            p_create_device = (PFN_CreateDevice)(void *)GetProcAddress(backend, "D3D12CreateDevice");
            p_serialize_versioned = (PFN_Serialize)(void *)GetProcAddress(
                backend, "D3D12SerializeVersionedRootSignature");
            p_create_deserializer = (PFN_CreateDeserializer)(void *)GetProcAddress(
                backend, "D3D12CreateRootSignatureDeserializer");
        }
        vs_log("d3d12_xs: backend d3d12.dll %p (CreateDevice=%p)", (void *)backend,
               (void *)p_create_device);
        InterlockedExchange(&done, 2);
    }
    while (done != 2) Sleep(0);
    return p_create_device != NULL;
}

/* Desktop device IIDs answered with the wrapper itself (ID3D12Device .. Device12). */
static const GUID device_iids[] = {
    {0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}}, /* Device */
    {0x77acce80, 0x638e, 0x4e65, {0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e}}, /* Device1 */
    {0x30baa41e, 0xb15b, 0x475c, {0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28}}, /* Device2 */
    {0x81dadc15, 0x2bad, 0x4392, {0x93, 0xc5, 0x10, 0x13, 0x45, 0xc4, 0xaa, 0x98}}, /* Device3 */
    {0xe865df17, 0xa9ee, 0x46f9, {0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5}}, /* Device4 */
    {0x8b4f173b, 0x2fea, 0x4b80, {0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d}}, /* Device5 */
    {0xc70b221b, 0x40e4, 0x4a17, {0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc}}, /* Device6 */
    {0x5c014b53, 0x68a1, 0x4b9b, {0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b}}, /* Device7 */
    {0x9218e6bb, 0xf944, 0x4f7e, {0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3}}, /* Device8 */
    {0x4c80e962, 0xf032, 0x4f60, {0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c}}, /* Device9 */
    {0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}}, /* Device10 */
    {0x5405c344, 0xd457, 0x444e, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}}, /* Device11 */
};

static int is_device_iid(const GUID *iid) {
    for (size_t i = 0; i < sizeof device_iids / sizeof device_iids[0]; i++)
        if (IsEqualGUID(iid, &device_iids[i])) return 1;
    return 0;
}

typedef HRESULT(WINAPI *PFN_QI)(void *self, const GUID *iid, void **out);
typedef ULONG(WINAPI *PFN_Release)(void *self);

static HRESULT WINAPI dev_query_interface(void *obj, const GUID *iid, void **out) {
    void *real = vs_real(obj);
    void **rv = *(void ***)real;
    void *res = NULL;
    HRESULT hr = ((PFN_QI)rv[0])(real, iid, &res);
    char g[40];
    vs_fmt_guid_ext(iid, g, sizeof g);
    if (SUCCEEDED(hr) && is_device_iid(iid)) {
        ((PFN_Release)(*(void ***)res)[2])(res);
        InterlockedIncrement(&vs_meta(obj)->refs);
        *out = obj;
        VS_INFO("d3d12_xs: device QI {%s} -> Xbox wrapper", g);
        return S_OK;
    }
    vs_log("d3d12_xs: device QI {%s} -> %#lx (real object %p)", g, (unsigned long)hr, res);
    *out = res;
    return hr;
}

/* ---- Command queues and lists ---------------------------------------------- */

/* Desktop ID3D12CommandQueue ends at slot 18 (GetDesc); Xbox adds slots
 * (+0xb8/+0xc0/+0x100 observed) which trace. */
#define QUEUE_FORWARD_SLOTS 19
/* Desktop ID3D12GraphicsCommandList8 ends at slot 81 (OMSetFrontAndBackStencilRef). */
#define LIST_FORWARD_SLOTS 82
/* Xbox command lists record inline at cursor +0x18 bounded by +0x28/+0x30, with
 * per-root-parameter headers at +0x344 and state copies up to ~+0x564. A zeroed
 * body makes cursor == bound == 0, so every inline writer takes its vtable
 * fallback. Body is generous so stray field writes stay inside our allocation. */
#define LIST_BODY 0x4000

static const char *list_type_name(int type) {
    switch (type) {
    case 0: return "ID3D12GraphicsCommandListX(direct)";
    case 1: return "ID3D12GraphicsCommandListX(bundle)";
    case 2: return "ID3D12GraphicsCommandListX(compute)";
    case 3: return "ID3D12GraphicsCommandListX(copy)";
    default: return "ID3D12GraphicsCommandListX";
    }
}

/* Wrapped lists are recognised by their vtable pointing into our own metadata. */
static int is_xlist(void *obj) {
    if (!obj) return 0;
    vs_xmeta *m = vs_meta(obj);
    return *(void ***)obj == m->slots && m->user == (void *)list_type_name;
}

typedef void(WINAPI *PFN_Execute)(void *q, UINT n, void *const *lists);

static void WINAPI queue_execute(void *obj, UINT n, void *const *lists) {
    void *real = vs_real(obj);
    void *stack[64] = {0};
    void **unwrapped = n <= 64 ? stack : HeapAlloc(GetProcessHeap(), 0, n * sizeof(void *));
    if (!unwrapped) return;
    for (UINT i = 0; i < n; i++) unwrapped[i] = is_xlist(lists[i]) ? vs_real(lists[i]) : lists[i];
    ((PFN_Execute)(*(void ***)real)[10])(real, n, unwrapped);
    if (unwrapped != stack) HeapFree(GetProcessHeap(), 0, unwrapped);
}

static void *wrap_queue(void *real) {
    void *q = vs_xobj_new("d3d12_xs.dll", "ID3D12CommandQueueX", real, QUEUE_FORWARD_SLOTS, 0x1000);
    if (q) {
        vs_meta(q)->slots[10] = (void *)queue_execute;
        vs_meta(q)->slots[18] = (void *)vs_fwdswap_18; /* GetDesc */
    }
    return q;
}

static void *wrap_list(void *real, int type) {
    void *l = vs_xobj_new("d3d12_xs.dll", list_type_name(type), real, LIST_FORWARD_SLOTS, LIST_BODY);
    if (l) vs_meta(l)->user = (void *)list_type_name; /* tag for is_xlist */
    return l;
}

typedef HRESULT(WINAPI *PFN_CreateQueue)(void *dev, const void *desc, const GUID *iid, void **out);
typedef HRESULT(WINAPI *PFN_CreateList)(void *dev, UINT mask, int type, void *alloc, void *pso,
                                        const GUID *iid, void **out);

static HRESULT WINAPI dev_create_queue(void *obj, const void *desc, const GUID *iid, void **out) {
    void *real = vs_real(obj), *q = NULL;
    HRESULT hr = ((PFN_CreateQueue)(*(void ***)real)[8])(real, desc, iid, &q);
    if (FAILED(hr) || !out) { if (out) *out = NULL; return hr; }
    *out = wrap_queue(q);
    VS_INFO("d3d12_xs: CreateCommandQueue(type=%d) -> %p", desc ? *(const int *)desc : -1, *out);
    return *out ? S_OK : E_OUTOFMEMORY;
}

static HRESULT WINAPI dev_create_list(void *obj, UINT mask, int type, void *alloc, void *pso,
                                      const GUID *iid, void **out) {
    void *real = vs_real(obj), *l = NULL;
    HRESULT hr = ((PFN_CreateList)(*(void ***)real)[12])(real, mask, type, alloc, pso, iid, &l);
    if (FAILED(hr) || !out) { if (out) *out = NULL; return hr; }
    *out = wrap_list(l, type);
    return *out ? S_OK : E_OUTOFMEMORY;
}

void *xobj_real(void *obj) { return vs_real(obj); }

static void hexlog(const char *what, const void *p, size_t n) {
    char line[3 * 64 + 1];
    size_t m = n > 64 ? 64 : n;
    for (size_t i = 0; i < m; i++) snprintf(line + 3 * i, 4, "%02x ", ((const uint8_t *)p)[i]);
    vs_log("d3d12_xs: %s [%zu]: %s", what, m, m ? line : "");
}

/* Xbox device +0x180 (slot 48): (desc, riid, out) with IID_ID3D12CommandQueue -
 * an extended CreateCommandQueue. The leading 16 bytes are assumed to be the
 * desktop D3D12_COMMAND_QUEUE_DESC (Type, Priority, Flags, NodeMask); the raw
 * descriptor is logged until its Xbox extension is understood. */
static HRESULT WINAPI dev_create_queue_x(void *obj, const uint8_t *desc, const GUID *iid, void **out) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 4) hexlog("CreateCommandQueueX desc", desc, 32);
    D3D12_COMMAND_QUEUE_DESC qd;
    memcpy(&qd, desc, sizeof qd);
    qd.NodeMask = 0;
    if ((unsigned)qd.Type > 3) qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Flags &= D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    return dev_create_queue(obj, &qd, &IID_ID3D12CommandQueue, out);
}

/* Xbox device +0x248 (slot 73): (desc, allocator, initialState, riid, out),
 * riid = c3827890-4024-474c-98cf-645b51dc4874 (Xbox graphics command list).
 * Type is assumed at +0 of the descriptor (logged). */
static HRESULT WINAPI dev_create_list_x(void *obj, const uint8_t *desc, void *alloc, void *pso,
                                        const GUID *iid, void **out) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 4) hexlog("CreateCommandListX desc", desc, 32);
    uint32_t type;
    memcpy(&type, desc, 4);
    if (type > 3) type = 0;
    void *real = vs_real(obj), *l = NULL;
    HRESULT hr = ID3D12Device_CreateCommandList((ID3D12Device *)real, 0, (D3D12_COMMAND_LIST_TYPE)type,
                                                alloc, pso, &IID_ID3D12GraphicsCommandList, &l);
    if (FAILED(hr) || !out) {
        vs_log("d3d12_xs: CreateCommandListX(type=%u) backend failed %#lx", type, (unsigned long)hr);
        if (out) *out = NULL;
        return hr;
    }
    *out = wrap_list(l, (int)type);
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* ---- Xbox frame pacing ------------------------------------------------------
 * Device +0x270 (slot 78) SetFrameIntervalX(output, intervalUs, period, flags):
 *   observed (NULL, 33333, 2|>=3, 0) -> 30 Hz frame interval.
 * Device +0x278 (slot 78+1) ScheduleFrameEventX(type, offsetUs, flags, ...):
 *   observed (2, 0, 0, 0). Accepted and recorded; the present path drives
 *   pacing from these values (frame events are signalled by the presenter). */
static volatile LONG frame_interval_us = 16667, frame_period = 1;

static HRESULT WINAPI dev_set_frame_interval_x(void *obj, void *output, UINT interval_us,
                                               UINT period, UINT flags) {
    InterlockedExchange(&frame_interval_us, (LONG)interval_us);
    InterlockedExchange(&frame_period, (LONG)period);
    vs_log("d3d12_xs: SetFrameIntervalX(output=%p, %u us, period=%u, flags=%#x)", output,
           interval_us, period, flags);
    return S_OK;
}

static HRESULT WINAPI dev_schedule_frame_event_x(void *obj, UINT type, UINT offset_us, UINT flags,
                                                 void *extra) {
    vs_log("d3d12_xs: ScheduleFrameEventX(type=%u, offset=%u us, flags=%#x, %p)", type, offset_us,
           flags, extra);
    return S_OK;
}

/* ---- Probe: who writes into backend descriptor-heap memory? -------------
 * VISPOT_PROBE_DESC_WRITES=1 write-protects the host memory behind the large
 * shader-visible heap and logs the first writing instructions (then restores
 * access for that page and continues). Diagnostic only. */
static uint8_t *probe_lo, *probe_hi;
static LONG CALLBACK probe_handler(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
    if (a < probe_lo || a >= probe_hi) return EXCEPTION_CONTINUE_SEARCH;
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 16) {
        HMODULE m = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)er->ExceptionAddress, &m);
        char name[MAX_PATH] = "?";
        if (m) GetModuleFileNameA(m, name, sizeof name);
        vs_log("d3d12_xs: PROBE descriptor-heap write %p by %p (%s+%#llx)", (void *)a,
               er->ExceptionAddress, strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name,
               (unsigned long long)((uintptr_t)er->ExceptionAddress - (uintptr_t)m));
    }
    DWORD old;
    VirtualProtect((void *)((uintptr_t)a & ~(uintptr_t)0xfff), 0x1000, PAGE_READWRITE, &old);
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void probe_desc_writes(uint64_t cpu) {
    char v[4];
    if (GetEnvironmentVariableA("VISPOT_PROBE_DESC_WRITES", v, sizeof v) != 1 || v[0] != '1') return;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)(uintptr_t)cpu, &mbi, sizeof mbi)) return;
    probe_lo = mbi.BaseAddress;
    probe_hi = (uint8_t *)mbi.BaseAddress + mbi.RegionSize;
    AddVectoredExceptionHandler(1, probe_handler);
    DWORD old;
    VirtualProtect(probe_lo, (SIZE_T)(probe_hi - probe_lo), PAGE_READONLY, &old);
    vs_log("d3d12_xs: PROBE write-protecting %p..%p (alloc base %p)", (void *)probe_lo, (void *)probe_hi,
           mbi.AllocationBase);
}

/* Device +0x70 (slot 14) CreateDescriptorHeap: logged with its result. */
static HRESULT WINAPI dev_create_descriptor_heap(void *obj, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
                                                 const GUID *iid, void **out) {
    void *real = vs_real(obj);
    D3D12_DESCRIPTOR_HEAP_DESC d = *desc;
    /* Xbox permits larger shader-visible heaps than desktop D3D12 (1,000,000).
     * Clamp to the backend maximum; indices beyond it would be invalid. */
    const UINT desktop_max = 1000000;
    if (d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && d.NumDescriptors > desktop_max) {
        vs_log("d3d12_xs: WARNING shader-visible CBV/SRV/UAV heap of %u descriptors clamped to %u",
               d.NumDescriptors, desktop_max);
        d.NumDescriptors = desktop_max;
    }
    d.NodeMask = 0;
    HRESULT hr = ID3D12Device_CreateDescriptorHeap((ID3D12Device *)real, &d, iid, out);
    uint64_t cpu = 0, gpu = 0;
    if (SUCCEEDED(hr) && out && *out) {
        /* Backend (desktop) convention: (this, &ret). Called via the original
         * implementation because the vtable slots are patched for the title. */
        void **v = *(void ***)*out;
        typedef void *(*PFN)(void *, uint64_t *);
        if (abi_original(v, 9)) ((PFN)abi_original(v, 9))(*out, &cpu);
        if ((d.Flags & 1) && abi_original(v, 10)) ((PFN)abi_original(v, 10))(*out, &gpu);
    }
    if (cpu && d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (d.Flags & 1)) probe_desc_writes(cpu);
    vs_log("d3d12_xs: CreateDescriptorHeap(type=%d n=%u flags=%#x node=%#x) -> %#lx cpu=%#llx gpu=%#llx inc=%u",
           desc->Type, desc->NumDescriptors, desc->Flags, desc->NodeMask, (unsigned long)hr,
           (unsigned long long)cpu, (unsigned long long)gpu,
           ID3D12Device_GetDescriptorHandleIncrementSize((ID3D12Device *)real, d.Type));
    return hr;
}

/* ---- Views ----------------------------------------------------------------
 * Device slots 17..20 (CBV, SRV, UAV, RTV). CBV BufferLocation is a GPU
 * virtual address: title VAs are translated to backend addresses. The first
 * calls are logged with raw descriptors to confirm Xbox layouts match. */
static void *const *backend_resource_vtbl;
static int is_backend_resource(void *r) {
    return r && backend_resource_vtbl && *(void *const **)r == backend_resource_vtbl;
}

static void WINAPI dev_create_cbv(void *obj, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_CONSTANT_BUFFER_VIEW_DESC d;
    if (desc) {
        d = *desc;
        d.BufferLocation = mem_translate_va(d.BufferLocation);
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 4)
            vs_log("d3d12_xs: CreateConstantBufferView(va=%#llx -> %#llx, size=%u, h=%#llx)",
                   (unsigned long long)desc->BufferLocation, (unsigned long long)d.BufferLocation,
                   d.SizeInBytes, (unsigned long long)h.ptr);
    }
    ID3D12Device_CreateConstantBufferView((ID3D12Device *)vs_real(obj), desc ? &d : NULL, h);
}

static void WINAPI dev_create_srv(void *obj, ID3D12Resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 6) {
        vs_log("d3d12_xs: CreateShaderResourceView(res=%p backend=%d desc=%p h=%#llx)", (void *)res,
               is_backend_resource(res), (const void *)desc, (unsigned long long)h.ptr);
        if (desc) hexlog("  SRV desc", desc, sizeof *desc);
    }
    if (res && !is_backend_resource(res)) {
        vs_log("d3d12_xs: CreateShaderResourceView with non-backend resource %p skipped", (void *)res);
        return;
    }
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)vs_real(obj), res, desc, h);
}

/* Creates one object of each backend type the title receives unwrapped and
 * patches the struct-returning slots of their vtables (abi.c). */
static void patch_backend_abi(void *real) {
    ID3D12Device *d = (ID3D12Device *)real;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 0x10000,
                              .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
                              .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_DESC hd = {.SizeInBytes = 0x10000, .Properties = hp};
    D3D12_DESCRIPTOR_HEAP_DESC dd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                     .NumDescriptors = 16,
                                     .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    void *res = NULL, *heap = NULL, *dheap = NULL;
    ID3D12Device_CreateCommittedResource(d, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                         D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, &res);
    ID3D12Device_CreateHeap(d, &hd, &IID_ID3D12Heap, &heap);
    ID3D12Device_CreateDescriptorHeap(d, &dd, &IID_ID3D12DescriptorHeap, &dheap);
    static const abi_slot res_slots[] = {{10, 0} /* GetDesc */};
    static const abi_slot heap_slots[] = {{8, 0} /* GetDesc */};
    static const abi_slot dheap_slots[] = {{8, 0} /* GetDesc (16 B) */,
                                           {9, 1} /* GetCPUDescriptorHandleForHeapStart (8 B) */,
                                           {10, 1} /* GetGPUDescriptorHandleForHeapStart (8 B) */};
    if (res) {
        backend_resource_vtbl = *(void *const **)res;
        abi_patch_object(res, res_slots, 1, "ID3D12Resource");
    }
    else vs_log("d3d12_xs: ABI probe resource creation failed");
    if (heap) abi_patch_object(heap, heap_slots, 1, "ID3D12Heap");
    else vs_log("d3d12_xs: ABI probe heap creation failed");
    if (dheap) abi_patch_object(dheap, dheap_slots, 3, "ID3D12DescriptorHeap");
    else vs_log("d3d12_xs: ABI probe descriptor heap creation failed");
    /* Probe objects are kept: their vtables stay patched for the process lifetime. */
}

/* Device slots that are layout-identical to desktop ID3D12Device (0..41). */
#define DEVICE_FORWARD_SLOTS 42
#define XOBJ_BODY 0x2000

__declspec(dllexport) HRESULT D3D12XboxCreateDevice(void *adapter, const uint32_t *params,
                                                    const GUID *riid, void **out) {
    char g[40];
    vs_fmt_guid_ext(riid, g, sizeof g);
    vs_log("d3d12_xs: D3D12XboxCreateDevice(adapter=%p, params=%p [ver=%#x +8=%#x +20=%#x "
           "+24=%#x +28=%#x +3c=%#x], iid={%s})",
           adapter, (const void *)params, params ? params[0] : 0, params ? params[2] : 0,
           params ? params[8] : 0, params ? params[9] : 0, params ? params[10] : 0,
           params ? params[15] : 0, g);
    if (!out) return E_POINTER;
    *out = NULL;
    if (!load_backend()) return E_FAIL;
    void *real = NULL;
    HRESULT hr = p_create_device(NULL, 0xc100 /* D3D_FEATURE_LEVEL_12_1 */, riid, &real);
    if (FAILED(hr)) {
        vs_log("d3d12_xs: backend D3D12CreateDevice({%s}) failed %#lx", g, (unsigned long)hr);
        return hr;
    }
    void *dev = vs_xobj_new("d3d12_xs.dll", "ID3D12DeviceX", real, DEVICE_FORWARD_SLOTS, XOBJ_BODY);
    if (!dev) return E_OUTOFMEMORY;
    vs_meta(dev)->slots[0] = (void *)dev_query_interface;
    vs_meta(dev)->slots[25] = (void *)vs_fwdswap_25; /* GetResourceAllocationInfo */
    vs_meta(dev)->slots[26] = (void *)vs_fwdswap_26; /* GetCustomHeapProperties */
    vs_meta(dev)->slots[43] = (void *)vs_fwdret8_43; /* GetAdapterLuid (LUID, 8 B in RAX) */
    vs_meta(dev)->slots[48] = (void *)dev_create_queue_x;  /* +0x180 */
    vs_meta(dev)->slots[73] = (void *)dev_create_list_x;   /* +0x248 */
    vs_meta(dev)->slots[78] = (void *)dev_set_frame_interval_x;   /* +0x270 */
    vs_meta(dev)->slots[79] = (void *)dev_schedule_frame_event_x; /* +0x278 */
    patch_backend_abi(real);
    mem_init(real);
    vs_meta(dev)->slots[133] = (void *)dev_create_placed_resource_x; /* +0x428 */
    vs_meta(dev)->slots[14] = (void *)dev_create_descriptor_heap;    /* +0x70 */
    vs_meta(dev)->slots[17] = (void *)dev_create_cbv;                /* +0x88 */
    vs_meta(dev)->slots[18] = (void *)dev_create_srv;                /* +0x90 */
    vs_meta(dev)->slots[8] = (void *)dev_create_queue;
    vs_meta(dev)->slots[12] = (void *)dev_create_list;
    vs_log("d3d12_xs: device %p wraps backend device %p", dev, real);
    *out = dev;
    return S_OK;
}

/* Observed: titles pass a 32-byte config whose +4 is a page-count-derived value
 * before reserving the GPU VA range with XMemVirtualAlloc. vkd3d-proton manages
 * its own VA space, so the configuration is accepted and logged. */
__declspec(dllexport) HRESULT D3D12ConfigureVirtualMemoryX(const uint32_t *cfg) {
    vs_log("d3d12_xs: D3D12ConfigureVirtualMemoryX(%p) [+0=%#x +4=%#x +8=%#x +c=%#x]",
           (const void *)cfg, cfg ? cfg[0] : 0, cfg ? cfg[1] : 0, cfg ? cfg[2] : 0,
           cfg ? cfg[3] : 0);
    return S_OK;
}

/* D3D12_VERSIONED_ROOT_SIGNATURE_DESC: Flags at +0x28 for both 1.0 and 1.1.
 * Xbox titles OR in console-only bits (e.g. 0x03000000); strip bits unknown to
 * desktop D3D12 before forwarding. */
#define DESKTOP_ROOT_FLAGS_MASK 0x0000ffffu

__declspec(dllexport) HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc, ID3DBlob **blob, ID3DBlob **err) {
    if (!load_backend() || !p_serialize_versioned) return E_FAIL;
    if (!desc) return E_INVALIDARG;
    uint8_t copy[0x30];
    memcpy(copy, desc, sizeof copy);
    uint32_t flags;
    memcpy(&flags, copy + 0x28, 4);
    if (flags & ~DESKTOP_ROOT_FLAGS_MASK) {
        static volatile LONG once;
        if (InterlockedExchange(&once, 1) == 0)
            vs_log("d3d12_xs: stripping Xbox root signature flags %#x", flags & ~DESKTOP_ROOT_FLAGS_MASK);
        flags &= DESKTOP_ROOT_FLAGS_MASK;
        memcpy(copy + 0x28, &flags, 4);
    }
    return p_serialize_versioned(copy, (void **)blob, (void **)err);
}

__declspec(dllexport) HRESULT WINAPI D3D12CreateRootSignatureDeserializer(const void *data, SIZE_T size,
                                                                         REFIID riid, void **out) {
    if (!load_backend() || !p_create_deserializer) return E_FAIL;
    return p_create_deserializer(data, size, riid, out);
}
