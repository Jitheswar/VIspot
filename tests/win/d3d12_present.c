/* D3D12.X frame-event and DXGI swapchain integration test (MIT OR Apache-2.0). */
#define COBJMACROS
#include <stdio.h>
#include <string.h>
#include "../../shims/d3d12_xs/present.h"

#define CHECK(expr) do { HRESULT hr = (expr); if (hr != S_OK) { \
    printf("FAIL %s -> %#lx (line %d)\n", #expr, (unsigned long)hr, __LINE__); return 1; } } while (0)
#define REQUIRE(cond) do { if (!(cond)) { \
    printf("FAIL %s (line %d)\n", #cond, __LINE__); return 1; } } while (0)

/* The shim logs to stderr. Forward it through a pipe and keep the last
 * "present probe" line (VISPOT_PRESENT_PROBE=1 readback of the presented image). */
static HANDLE real_stderr;
static SRWLOCK probe_lock = SRWLOCK_INIT;
static unsigned long long probe_frame;
static unsigned probe_centre;

static DWORD WINAPI stderr_pump(void *pipe) {
    char buf[4096], line[1024];
    size_t used = 0;
    DWORD n, w;
    while (ReadFile(pipe, buf, sizeof buf, &n, NULL) && n) {
        WriteFile(real_stderr, buf, n, &w, NULL);
        for (DWORD i = 0; i < n; i++) {
            if (buf[i] != '\n') { if (used < sizeof line - 1) line[used++] = buf[i]; continue; }
            line[used] = 0;
            used = 0;
            const char *at = strstr(line, "present probe #"), *c = strstr(line, "centre=");
            unsigned long long frame;
            unsigned centre;
            if (at && c && sscanf(at, "present probe #%llu", &frame) == 1 && sscanf(c, "centre=%x", &centre) == 1) {
                AcquireSRWLockExclusive(&probe_lock);
                probe_frame = frame;
                probe_centre = centre;
                ReleaseSRWLockExclusive(&probe_lock);
            }
        }
    }
    return 0;
}

static void capture_stderr(void) {
    HANDLE r, w;
    real_stderr = GetStdHandle(STD_ERROR_HANDLE);
    if (!CreatePipe(&r, &w, NULL, 1 << 16)) return;
    SetStdHandle(STD_ERROR_HANDLE, w);
    CloseHandle(CreateThread(NULL, 0, stderr_pump, r, 0, NULL));
}

static int pixel_close(unsigned a, unsigned b) {
    for (int i = 0; i < 32; i += 8) {
        int d = (int)((a >> i) & 0xff) - (int)((b >> i) & 0xff);
        if (d < -2 || d > 2) return 0;
    }
    return 1;
}

static int test_page_mappings(ID3D12Device *device) {
    enum { page = 65536, pool_pages = 3, destination_pages = 6 };
    typedef void *(WINAPI *alloc_fn)(void *, UINT64, UINT, UINT64, UINT);
    typedef struct { UINT kind, first, count; } range;
    typedef struct { UINT64 va; UINT count, pad; const range *ranges; } record;
    typedef HRESULT (WINAPI *update_fn)(ID3D12CommandQueue *, UINT, const record *, BYTE *, UINT, UINT);
    HMODULE xmem = LoadLibraryW(L"xmem.dll");
    REQUIRE(xmem);
    alloc_fn alloc = (alloc_fn)(void *)GetProcAddress(xmem, "XMemVirtualAlloc");
    REQUIRE(alloc);
    BYTE *pool = alloc(NULL, pool_pages * page, 0x20403000, 0x181, PAGE_READWRITE);
    BYTE *destination = alloc(NULL, destination_pages * page, 0x20403000, 0x181, PAGE_READWRITE);
    REQUIRE(pool && destination);
    pool[0] = 11;
    pool[page] = 22;
    pool[2 * page] = 33;
    destination[4 * page] = 44;
    destination[5 * page] = 55;

    const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue *queue = NULL;
    CHECK(ID3D12Device_CreateCommandQueue(device, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    update_fn update = (update_fn)(*(void ***)queue)[31];
    const range ranges[] = {{0, 0, 2}, {1, 2, 2}, {3, 0, 1}, {2, 0, 1}};
    const record batch = {(UINT64)(uintptr_t)destination, ARRAYSIZE(ranges), 0, ranges};
    CHECK(update(queue, 1, &batch, pool, pool_pages, 0));
    REQUIRE(destination[0] == 11 && destination[page] == 22);
    REQUIRE(destination[2 * page] == 33 && destination[3 * page] == 33);
    /* The same physical byte has different virtual addresses. Reload each
     * alias after writing it instead of reusing a previous C load. */
    volatile BYTE *shared_destination = destination;
    const volatile BYTE *shared_pool = pool;
    shared_destination[2 * page] = 66;
    REQUIRE(shared_pool[2 * page] == 66 && shared_destination[3 * page] == 66);
    REQUIRE(destination[4 * page] == 44);
    MEMORY_BASIC_INFORMATION unmapped;
    REQUIRE(VirtualQuery(destination + 5 * page, &unmapped, sizeof unmapped) && unmapped.State == MEM_RESERVE);

    const range invalid_ranges[] = {{0, 1, 1}, {0, 2, 2}};
    const record invalid = {(UINT64)(uintptr_t)destination, ARRAYSIZE(invalid_ranges), 0, invalid_ranges};
    REQUIRE(update(queue, 1, &invalid, pool, pool_pages, 0) == E_INVALIDARG);
    REQUIRE(destination[0] == 11);
    ID3D12CommandQueue_Release(queue);
    printf("PASS D3D12.X queue page mappings\n");
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const BOOL timing_only = argc > 1 && !strcmp(argv[1], "--timing-only");
    HMODULE shim = LoadLibraryW(L"d3d12_xs.dll");
    REQUIRE(shim);
    typedef HRESULT (WINAPI *create_fn)(void *, const void *, REFIID, void **);
    create_fn create = (create_fn)(void *)GetProcAddress(shim, "D3D12XboxCreateDevice");
    REQUIRE(create);

    const UINT device_params[20] = {0x20004};
    ID3D12Device *device = NULL;
    CHECK(create(NULL, device_params, &IID_ID3D12Device, (void **)&device));
    void **slots = *(void ***)device;
    xs_set_frame_interval_fn set_interval = (xs_set_frame_interval_fn)slots[XS_SET_FRAME_INTERVAL];
    xs_schedule_frame_event_fn schedule = (xs_schedule_frame_event_fn)slots[XS_SCHEDULE_FRAME_EVENT];
    xs_wait_frame_event_fn wait = (xs_wait_frame_event_fn)slots[XS_WAIT_FRAME_EVENT];

    const HRESULT timeout = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    UINT64 token = 0;
    REQUIRE(wait(device, 0, 0, NULL, 0, &token) == timeout && token == 0);
    CHECK(set_interval(device, NULL, 33333, 2, 0));
    CHECK(schedule(device, 0, 0, NULL, 0));
    CHECK(schedule(device, 2, 200000, NULL, 0));
    REQUIRE(wait(device, 2, 1, NULL, 0, &token) == timeout && token == 0);
    CHECK(wait(device, 0, 1000, NULL, 0, &token));
    REQUIRE(token != 0);
    UINT64 previous = token;
    CHECK(wait(device, 0, 1000, NULL, 0, &token));
    REQUIRE(token > previous);
    previous = token;
    CHECK(wait(device, 2, INFINITE, NULL, 0, &token));
    REQUIRE(token > previous);
    printf("PASS D3D12.X frame events\n");
    if (timing_only) {
        int result = test_page_mappings(device);
        ID3D12Device_Release(device);
        return result;
    }

    WNDCLASSW wc = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL),
                    .lpszClassName = L"VispotPresentTest"};
    REQUIRE(RegisterClassW(&wc));
    HWND window = CreateWindowW(wc.lpszClassName, L"VIspot PresentX test", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, 640, 360, NULL, NULL, wc.hInstance, NULL);
    REQUIRE(window);
    ShowWindow(window, SW_SHOW);
    SetEnvironmentVariableW(L"VISPOT_OUTPUT_WIDTH", L"640");
    SetEnvironmentVariableW(L"VISPOT_OUTPUT_HEIGHT", L"360");
    SetEnvironmentVariableW(L"VISPOT_PRESENT_PROBE", L"1");
    capture_stderr();

    const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 320, .Height = 180,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12Resource *source = NULL, *hud = NULL;
    ID3D12DescriptorHeap *rtv = NULL, *hud_rtv = NULL;
    CHECK(ID3D12Device_CreateCommandQueue(device, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                              D3D12_RESOURCE_STATE_RENDER_TARGET, NULL,
                                              &IID_ID3D12Resource, (void **)&source));
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&rtv));
    typedef SIZE_T (WINAPI *xbox_cpu_handle_fn)(ID3D12DescriptorHeap *);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = {((xbox_cpu_handle_fn)(*(void ***)rtv)[9])(rtv)};
    ID3D12Device_CreateRenderTargetView(device, source, NULL, cpu);
    /* Interface plane at twice the game plane's size (as on Series S). */
    D3D12_RESOURCE_DESC hud_desc = desc;
    hud_desc.Width *= 2;
    hud_desc.Height *= 2;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &hud_desc,
                                              D3D12_RESOURCE_STATE_RENDER_TARGET, NULL,
                                              &IID_ID3D12Resource, (void **)&hud));
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&hud_rtv));
    D3D12_CPU_DESCRIPTOR_HANDLE hud_cpu = {((xbox_cpu_handle_fn)(*(void ***)hud_rtv)[9])(hud_rtv)};
    ID3D12Device_CreateRenderTargetView(device, hud, NULL, hud_cpu);
    CHECK(ID3D12Device_CreateCommandAllocator(device, qd.Type, &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, qd.Type, allocator, NULL,
                                        &IID_ID3D12GraphicsCommandList, (void **)&list));
    typedef void (WINAPI *clear_rtv_fn)(void *, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT *, UINT, const RECT *);
    typedef void (WINAPI *barrier_fn)(void *, UINT, const D3D12_RESOURCE_BARRIER *);
    const FLOAT color[] = {0.125f, 0.625f, 0.875f, 1.0f};
    /* Premultiplied half-transparent red (alpha 128/255). */
    const FLOAT hud_color[] = {128 / 255.0f, 0.0f, 0.0f, 128 / 255.0f};
    ((clear_rtv_fn)(*(void ***)list)[52])(list, cpu, color, 0, NULL);
    ((clear_rtv_fn)(*(void ***)list)[52])(list, hud_cpu, hud_color, 0, NULL);
    const D3D12_RESOURCE_BARRIER barriers[] = {
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {source, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT}},
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {hud, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT}},
    };
    ((barrier_fn)(*(void ***)list)[26])(list, 2, barriers); /* ResourceBarrier (official slot 26) */
    CHECK(ID3D12GraphicsCommandList_Close(list));
    void *lists[] = {list};
    typedef void (WINAPI *execute_fn)(void *, UINT, void *const *, UINT64, UINT);
    ((execute_fn)(*(void ***)queue)[XS_EXECUTE_WITH_TOKEN])(queue, 1, lists, token, 0);

    RECT crop = {16, 8, 304, 172};
    const xs_present_bounds display = {0, 0, 1, 1};
    xs_present_plane plane = {.resource_count = 1, .resources = &source, .destination = &display};
    xs_present_fn present = (xs_present_fn)(*(void ***)queue)[XS_PRESENT];
    REQUIRE(present(queue, 1, NULL, NULL) == E_INVALIDARG);
    CHECK(present(queue, 0, NULL, NULL));
    const UINT frames = 120;
    for (UINT i = 0; i < frames; i++) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        CHECK(wait(device, 0, 1000, NULL, 0, &plane.token));
        plane.source = i >= frames / 2 ? &crop : NULL;
        CHECK(present(queue, 1, &plane, NULL));
    }
    /* Two planes: HUD (plane 1) premultiplied over the game (plane 0),
     * downscaled 2:1 into a game-plane-sized image. */
    xs_present_plane planes[2] = {plane, {.resource_count = 1, .resources = &hud, .destination = &display}};
    planes[0].source = NULL;
    const UINT composed_frames = 130;
    for (UINT i = 0; i < composed_frames; i++) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        CHECK(wait(device, 0, 1000, NULL, 0, &planes[0].token));
        planes[1].token = planes[0].token;
        CHECK(present(queue, 2, planes, NULL));
    }
    /* 32/255 etc. composited: rgb = hud + (1 - 128/255) * game. */
    const unsigned expected = 0xff000000u | (unsigned)(0.4980392f * 224 + 0.5f) << 16 |
                              (unsigned)(0.4980392f * 160 + 0.5f) << 8 | (unsigned)(128 + 0.4980392f * 32 + 0.5f);
    AcquireSRWLockExclusive(&probe_lock);
    const unsigned long long seen_frame = probe_frame;
    const unsigned seen = probe_centre;
    ReleaseSRWLockExclusive(&probe_lock);
    printf("two-plane probe #%llu centre=%#x expected=%#x\n", seen_frame, seen, expected);
    REQUIRE(seen_frame >= frames && pixel_close(seen, expected));
    RECT client;
    REQUIRE(GetClientRect(window, &client));
    /* The compositor may move/resize the window at any time (runs are placed on a
     * background workspace); presenting must keep it alive and drawable. */
    REQUIRE(IsWindow(window) && client.right > 0 && client.bottom > 0);

    ID3D12CommandQueue_Release(queue);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Resource_Release(source);
    ID3D12Resource_Release(hud);
    ID3D12DescriptorHeap_Release(rtv);
    ID3D12DescriptorHeap_Release(hud_rtv);
    ID3D12Device_Release(device);
    DestroyWindow(window);
    printf("PASS D3D12.X PresentX (%u presents, crop and resize; %u two-plane)\n", frames, composed_frames);
    return 0;
}
