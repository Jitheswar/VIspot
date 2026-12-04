/* D3D12.X frame pacing and one- or two-plane DXGI presentation (MIT OR Apache-2.0). */
#define COBJMACROS
#include "vispot_shim.h"
#include "vs_xobj.h"
#include "present.h"
#include "vkexec.h"
#include "d3d12_xs_internal.h"
#include <dxgi1_4.h>
#include "present_compose.h"

_Static_assert(offsetof(xs_present_plane, resources) == 0x10, "plane resource array");
_Static_assert(offsetof(xs_present_plane, source) == 0x18, "plane source");
_Static_assert(offsetof(xs_present_plane, destination) == 0x20, "plane destination");
_Static_assert(offsetof(xs_present_plane, color_space) == 0x28, "plane color space");
_Static_assert(sizeof(xs_present_plane) == 0x48, "plane stride");

enum { FRAME_ORIGIN = 0, FRAME_SECONDARY = 2, FRAME_EVENT_COUNT = 3 };
#define WAIT_TIMEOUT_HR HRESULT_FROM_WIN32(ERROR_TIMEOUT)

typedef struct {
    BOOL scheduled;
    UINT offset_us;
    UINT64 due;
    UINT64 last_token;
} frame_event;

typedef struct {
    CONDITION_VARIABLE changed;
    UINT64 frequency;
    UINT64 interval;
    UINT64 next_token;
    frame_event events[FRAME_EVENT_COUNT];
} frame_clock;

static SRWLOCK frame_lock = SRWLOCK_INIT;

/* Per-frame wait accounting (logged every 120 presents with the present
 * rate): where the title's frame time goes inside this layer. QPC ticks. */
static volatile LONG64 t_wait_frame, t_present, n_wait_frame;
static UINT64 t_last_present, t_present_gap_sum, n_present_gap;

/* Device wrappers already have zero-initialized space before the Xbox body. */
static frame_clock *device_clock(void *device) {
    _Static_assert(sizeof(vs_xmeta) + sizeof(frame_clock) <= VS_XMETA_SIZE, "frame clock fits");
    _Static_assert(sizeof(vs_xmeta) % _Alignof(frame_clock) == 0, "frame clock alignment");
    return (frame_clock *)(vs_meta(device) + 1);
}

static UINT64 ticks_now(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (UINT64)now.QuadPart;
}

static frame_clock *get_clock(void *device) {
    frame_clock *clock = device_clock(device);
    if (!clock->frequency) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        clock->frequency = (UINT64)frequency.QuadPart;
        clock->interval = (clock->frequency * 16667 + 999999) / 1000000;
    }
    return clock;
}

static void reset_due(frame_clock *clock, frame_event *event, UINT64 now) {
    const UINT64 offset = clock->frequency * event->offset_us / 1000000;
    event->due = now + clock->interval + offset;
}

static HRESULT WINAPI set_frame_interval(void *device, void *output, UINT interval_us,
                                         UINT latency, UINT flags) {
    static volatile LONG calls;
    VS_LOG_ONCE_PER_POW2(calls, "d3d12_xs: SetFrameIntervalX(output=%p, interval=%u us, latency=%u, flags=%#x)",
                        output, interval_us, latency, flags);
    if (!interval_us) return E_INVALIDARG;
    AcquireSRWLockExclusive(&frame_lock);
    frame_clock *clock = get_clock(device);
    clock->interval = (clock->frequency * interval_us + 999999) / 1000000;
    const UINT64 now = ticks_now();
    for (UINT i = 0; i < FRAME_EVENT_COUNT; i++) {
        if (clock->events[i].scheduled) reset_due(clock, &clock->events[i], now);
    }
    WakeAllConditionVariable(&clock->changed);
    ReleaseSRWLockExclusive(&frame_lock);
    return S_OK;
}

static HRESULT WINAPI schedule_frame_event(void *device, UINT type, UINT offset_us,
                                           const void *params, UINT flags) {
    static volatile LONG calls;
    VS_LOG_ONCE_PER_POW2(calls, "d3d12_xs: ScheduleFrameEventX(type=%u, offset=%u us, params=%p, flags=%#x)",
                        type, offset_us, params, flags);
    if (type != FRAME_ORIGIN && type != FRAME_SECONDARY) {
        static volatile LONG unsupported;
        VS_LOG_ONCE_PER_POW2(unsupported, "UNIMPL d3d12_xs.dll!ScheduleFrameEventX event type %u", type);
        return E_NOTIMPL;
    }

    AcquireSRWLockExclusive(&frame_lock);
    frame_clock *clock = get_clock(device);
    frame_event *event = &clock->events[type];
    if (!event->scheduled || event->offset_us != offset_us) {
        event->scheduled = TRUE;
        event->offset_us = offset_us;
        reset_due(clock, event, ticks_now());
        WakeAllConditionVariable(&clock->changed);
    }
    ReleaseSRWLockExclusive(&frame_lock);
    return S_OK;
}

static HRESULT WINAPI wait_frame_event(void *device, UINT type, UINT timeout_ms,
                                       const UINT64 *origin, UINT flags, UINT64 *token) {
    static volatile LONG calls;
    LONG call = InterlockedIncrement(&calls);
    if (!token) return E_POINTER;
    if (type != FRAME_ORIGIN && type != FRAME_SECONDARY) {
        static volatile LONG unsupported;
        VS_LOG_ONCE_PER_POW2(unsupported, "UNIMPL d3d12_xs.dll!WaitFrameEventX event type %u", type);
        return E_NOTIMPL;
    }

    AcquireSRWLockExclusive(&frame_lock);
    frame_clock *clock = get_clock(device);
    frame_event *event = &clock->events[type];
    const UINT64 start = ticks_now();
    InterlockedIncrement64(&n_wait_frame);
    const UINT64 deadline = start + clock->frequency * timeout_ms / 1000;
    HRESULT hr = WAIT_TIMEOUT_HR;
    UINT64 signaled = 0;
    for (;;) {
        UINT64 now = ticks_now();
        if (event->scheduled && now >= event->due &&
            (timeout_ms == INFINITE || event->due <= deadline)) {
            /* Skip elapsed ticks; never replay a burst after a stalled frame. */
            event->due += ((now - event->due) / clock->interval + 1) * clock->interval;
            signaled = ++clock->next_token;
            event->last_token = signaled;
            *token = signaled;
            hr = S_OK;
            break;
        }
        /* The title's origin poll carries flag 2 and no input token. Return the
         * current origin when a caller polls within the same interval. */
        if (type == FRAME_ORIGIN && timeout_ms == 0 && flags == 2 && event->last_token) {
            *token = signaled = event->last_token;
            hr = S_OK;
            break;
        }
        if (timeout_ms != INFINITE && now >= deadline) break;
        DWORD sleep_ms = INFINITE;
        if (event->scheduled || timeout_ms != INFINITE) {
            UINT64 wake = event->scheduled ? event->due : deadline;
            if (timeout_ms != INFINITE && wake > deadline) wake = deadline;
            UINT64 ms = ((wake - now) * 1000 + clock->frequency - 1) / clock->frequency;
            sleep_ms = ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
        }
        if (!SleepConditionVariableSRW(&clock->changed, &frame_lock, sleep_ms, 0) &&
            GetLastError() != ERROR_TIMEOUT) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
    }
    ReleaseSRWLockExclusive(&frame_lock);
    InterlockedAdd64(&t_wait_frame, (LONG64)(ticks_now() - start));
    if (vs_should_log(call))
        vs_log("d3d12_xs: WaitFrameEventX(type=%u, timeout=%u ms, origin=%p, flags=%#x) -> %#lx token=%llu",
               type, timeout_ms, (const void *)origin, flags, (unsigned long)hr, (unsigned long long)signaled);
    return hr;
}

typedef struct {
    HWND window;
    IDXGISwapChain3 *swapchain;
    DXGI_SWAP_CHAIN_DESC1 desc;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    HANDLE completion;
    UINT64 submitted;
    ID3D12Resource *source_in_flight;
    ID3D12Resource *target_in_flight;
    ID3D12Resource *planes_in_flight[2];
    /* Two-plane composition (compute pass into `output`, then the usual copy). */
    ID3D12RootSignature *compose_root;
    ID3D12PipelineState *compose_pso;
    ID3D12DescriptorHeap *compose_heap;
    UINT compose_stride;
    ID3D12Resource *output;
    UINT output_width, output_height;
    BOOL compose_failed;
    HRESULT submission_error;
    UINT64 first_present_ms;
    UINT64 presents;
    /* VISPOT_PRESENT_PROBE=1: every 120th present also copies the source into
     * a readback buffer; the next present logs how much of it is non-zero. */
    ID3D12Resource *probe;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT probe_fp;
    UINT probe_rows;
    BOOL probe_pending;
    /* Composite source of the present-target draw (vkx_probe_aux), probed alongside. */
    ID3D12Resource *aux, *aux_probe;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT aux_fp;
    UINT aux_rows;
    BOOL aux_pending;
    /* VISPOT_PLANE_DUMP=<seconds> (diagnosis): both planes copied to readback
     * and written as small PPM/PGM files under .cache/plane-dump/. */
    ID3D12Resource *dump[2];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT dump_fp[2];
    UINT dump_rows[2];
    BOOL dump_pending;
    UINT64 dump_last_ms;
} presenter;

volatile LONG64 d3d12_present_count;

static BOOL present_probe_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_PRESENT_PROBE", v, sizeof v);
        enabled = n && n < sizeof v && v[0] != '0';
    }
    return enabled;
}

/* Logs the non-zero fraction of the last probed source (RGBA8-class formats:
 * any byte of a pixel's RGB nonzero counts), plus a few sample pixels. */
static void probe_report(presenter *p) {
    if (!p->probe_pending) return;
    p->probe_pending = FALSE;
    BYTE *data = NULL;
    D3D12_RANGE range = {0, (SIZE_T)p->probe_fp.Footprint.RowPitch * p->probe_rows};
    if (FAILED(ID3D12Resource_Map(p->probe, 0, &range, (void **)&data)) || !data) return;
    const UINT w = p->probe_fp.Footprint.Width, h = p->probe_rows;
    UINT64 nonzero = 0, uniform = 0, total = 0;
    UINT32 first = 0, centre = 0;
    const UINT32 reference = *(const UINT32 *)data & 0x00ffffffu;
    for (UINT y = 0; y < h; y += 4) {
        const UINT32 *row = (const UINT32 *)(data + (SIZE_T)y * p->probe_fp.Footprint.RowPitch);
        for (UINT x = 0; x < w; x += 4) {
            total++;
            uniform += (row[x] & 0x00ffffffu) == reference;
            if (row[x] & 0x00ffffffu) { nonzero++; if (!first) first = row[x]; }
        }
    }
    centre = ((const UINT32 *)(data + (SIZE_T)(h / 2) * p->probe_fp.Footprint.RowPitch))[w / 2];
    D3D12_RANGE none = {0, 0};
    ID3D12Resource_Unmap(p->probe, 0, &none);
    vs_log("d3d12_xs: present probe #%llu %ux%u fmt=%u nonzero=%.3f%% uniform=%.3f%% centre=%#x first_nonzero=%#x",
           (unsigned long long)p->presents, w, h, p->probe_fp.Footprint.Format,
           total ? 100.0 * nonzero / total : 0.0, total ? 100.0 * uniform / total : 0.0, centre, first);
}

static void aux_report(presenter *p) {
    if (!p->aux_pending) return;
    p->aux_pending = FALSE;
    BYTE *data = NULL;
    D3D12_RANGE range = {0, (SIZE_T)p->aux_fp.Footprint.RowPitch * p->aux_rows};
    if (FAILED(ID3D12Resource_Map(p->aux_probe, 0, &range, (void **)&data)) || !data) return;
    const UINT w = p->aux_fp.Footprint.Width, h = p->aux_rows;
    if (p->aux_fp.Footprint.Format == DXGI_FORMAT_A8_UNORM || p->aux_fp.Footprint.Format == DXGI_FORMAT_R8_UNORM) {
        char grid[32][65];
        UINT64 nz = 0;
        UINT64 digest = 1469598103934665603ull;
        memset(grid, '.', sizeof grid);
        for (UINT y = 0; y < h; y++)
            for (UINT x = 0; x < w; x++) {
                BYTE value = data[(SIZE_T)y * p->aux_fp.Footprint.RowPitch + x];
                digest = (digest ^ value) * 1099511628211ull;
                if (value) { nz++; grid[(UINT64)y * 32 / h][(UINT64)x * 64 / w] = '#'; }
            }
        vs_log("d3d12_xs: gpu texture probe #%llu %p %ux%u fmt=%u: %llu bytes non-zero fnv=%016llx",
               (unsigned long long)p->presents, (void *)p->aux, w, h, p->aux_fp.Footprint.Format,
               (unsigned long long)nz, (unsigned long long)digest);
        for (int r = 0; r < 32; r++) { grid[r][64] = 0; vs_log("d3d12_xs:   g|%s|", grid[r]); }
        D3D12_RANGE none = {0, 0};
        ID3D12Resource_Unmap(p->aux_probe, 0, &none);
        return;
    }
    UINT64 nonzero = 0, alpha = 0, total = 0;
    for (UINT y = 0; y < h; y += 4) {
        const UINT32 *row = (const UINT32 *)(data + (SIZE_T)y * p->aux_fp.Footprint.RowPitch);
        for (UINT x = 0; x < w; x += 4) {
            total++;
            nonzero += (row[x] & 0x00ffffffu) != 0;
            alpha += (row[x] >> 24) != 0;
        }
    }
    UINT32 centre = ((const UINT32 *)(data + (SIZE_T)(h / 2) * p->aux_fp.Footprint.RowPitch))[w / 2];
    D3D12_RANGE none = {0, 0};
    ID3D12Resource_Unmap(p->aux_probe, 0, &none);
    vs_log("d3d12_xs: composite-source probe #%llu %p %ux%u fmt=%u rgb-nonzero=%.3f%% alpha-nonzero=%.3f%% centre=%#x",
           (unsigned long long)p->presents, (void *)p->aux, w, h, p->aux_fp.Footprint.Format,
           total ? 100.0 * nonzero / total : 0.0, total ? 100.0 * alpha / total : 0.0, centre);
}

/* VISPOT_PROBE_VA=va:bytes:pitch (diagnosis): occupancy of a title-memory
 * image (e.g. a linear glyph atlas) as a 64x32 grid of '#' (any non-zero byte). */
static void va_probe(UINT64 presents) {
    char v[96];
    if (!GetEnvironmentVariableA("VISPOT_PROBE_VA", v, sizeof v)) return;
    unsigned long long va = 0, bytes = 0, pitch = 0;
    if (sscanf(v, "%llx:%llu:%llu", &va, &bytes, &pitch) != 3 || !va || !bytes || !pitch) return;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)(uintptr_t)va, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return;
    const BYTE *b = (const BYTE *)(uintptr_t)va;
    UINT64 rows = bytes / pitch, nz = 0;
    UINT64 digest = 1469598103934665603ull;
    char grid[32][65];
    memset(grid, '.', sizeof grid);
    for (UINT64 y = 0; y < rows; y++)
        for (UINT64 x = 0; x < pitch; x++) {
            BYTE value = b[y * pitch + x];
            digest = (digest ^ value) * 1099511628211ull;
            if (value) {
                nz++;
                grid[y * 32 / rows][x * 64 / pitch] = '#';
            }
        }
    vs_log("d3d12_xs: va probe #%llu %#llx: %llu of %llu bytes non-zero fnv=%016llx",
           (unsigned long long)presents, va, (unsigned long long)nz, (unsigned long long)(rows * pitch),
           (unsigned long long)digest);
    for (int r = 0; r < 32; r++) {
        grid[r][64] = 0;
        vs_log("d3d12_xs:   |%s|", grid[r]);
    }
}

static ID3D12Resource *va_probe_texture(void) {
    char v[96];
    unsigned long long va = 0;
    if (!GetEnvironmentVariableA("VISPOT_PROBE_VA", v, sizeof v) || sscanf(v, "%llx", &va) != 1) return NULL;
    return mem_texture_at(va);
}
static BOOL probe_rgba8(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

static void aux_record(presenter *p) {
    ID3D12Resource *aux = va_probe_texture();
    if (!aux) aux = vkx_probe_aux;
    if (!aux) return;
    D3D12_RESOURCE_DESC desc;
    aux->lpVtbl->GetDesc(aux, &desc);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1) return;
    if (!probe_rgba8(desc.Format) && desc.Format != DXGI_FORMAT_R8_UNORM && desc.Format != DXGI_FORMAT_A8_UNORM)
        return;
    ID3D12Device *device = NULL;
    if (FAILED(ID3D12Resource_GetDevice(aux, &IID_ID3D12Device, (void **)&device))) return;
    if (p->aux_probe && (p->aux_fp.Footprint.Width != desc.Width || p->aux_fp.Footprint.Height != desc.Height ||
                         p->aux_fp.Footprint.Format != desc.Format)) {
        ID3D12Resource_Release(p->aux_probe);
        p->aux_probe = NULL;
    }
    if (!p->aux_probe) {
        UINT64 bytes = 0;
        ID3D12Device_GetCopyableFootprints(device, &desc, 0, 1, 0, &p->aux_fp, &p->aux_rows, NULL, &bytes);
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buf = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
                                   .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                   .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        if (FAILED(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                        (void **)&p->aux_probe)))
            p->aux_probe = NULL;
    }
    ID3D12Device_Release(device);
    if (!p->aux_probe) return;
    p->aux = aux;
    /* Debug readback: the composite last read it as a shader resource. */
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                .Transition = {aux, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                               D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(p->list, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {p->aux_probe, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = p->aux_fp}};
    D3D12_TEXTURE_COPY_LOCATION src = {aux, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
    ID3D12GraphicsCommandList_CopyTextureRegion(p->list, &dst, 0, 0, 0, &src, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(p->list, 1, &b);
    p->aux_pending = TRUE;
}

static void probe_record(presenter *p, ID3D12Resource *source, const D3D12_BOX *region) {
    D3D12_RESOURCE_DESC desc;
    source->lpVtbl->GetDesc(source, &desc);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        !probe_rgba8(desc.Format)) return;
    if (p->probe && (p->probe_fp.Footprint.Width != desc.Width || p->probe_fp.Footprint.Height != desc.Height ||
                     p->probe_fp.Footprint.Format != desc.Format)) {
        ID3D12Resource_Release(p->probe);
        p->probe = NULL;
    }
    if (!p->probe) {
        ID3D12Device *device = NULL;
        if (FAILED(ID3D12Resource_GetDevice(source, &IID_ID3D12Device, (void **)&device))) return;
        UINT64 bytes = 0;
        ID3D12Device_GetCopyableFootprints(device, &desc, 0, 1, 0, &p->probe_fp, &p->probe_rows, NULL, &bytes);
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buf = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
                                   .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                   .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        HRESULT hr = ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                          &IID_ID3D12Resource, (void **)&p->probe);
        ID3D12Device_Release(device);
        if (FAILED(hr)) { vs_log("d3d12_xs: present probe buffer failed %#lx", (unsigned long)hr); return; }
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {p->probe, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = p->probe_fp}};
    D3D12_TEXTURE_COPY_LOCATION src = {source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
    (void)region;
    ID3D12GraphicsCommandList_CopyTextureRegion(p->list, &dst, 0, 0, 0, &src, NULL);
    p->probe_pending = TRUE;
}

static UINT output_dimension(const char *key, UINT fallback) {
    char value[16];
    DWORD length = GetEnvironmentVariableA(key, value, sizeof value);
    if (!length || length >= sizeof value) return fallback;
    for (DWORD i = 0; i < length; ++i)
        if (value[i] < '0' || value[i] > '9') return fallback;
    unsigned long n = strtoul(value, NULL, 10);
    return n > 0 && n <= INT_MAX ? (UINT)n : fallback;
}

typedef struct { HWND hwnd; UINT64 area; } window_candidate;

static BOOL CALLBACK find_window(HWND hwnd, LPARAM param) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) ||
        (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    RECT rect;
    if (!GetClientRect(hwnd, &rect) || rect.right <= 0 || rect.bottom <= 0) return TRUE;
    window_candidate *best = (window_candidate *)param;
    const UINT64 area = (UINT64)rect.right * (UINT64)rect.bottom;
    if (area > best->area) *best = (window_candidate){ hwnd, area };
    return TRUE;
}

static void size_window(HWND window, UINT width, UINT height) {
    RECT outer;
    if (!GetWindowRect(window, &outer)) return;
    outer.right = (LONG)width;
    outer.bottom = (LONG)height;
    outer.left = outer.top = 0;
    if (AdjustWindowRectEx(&outer, GetWindowLongW(window, GWL_STYLE), GetMenu(window) != NULL,
                           GetWindowLongW(window, GWL_EXSTYLE))) {
        SetWindowPos(window, NULL, 0, 0, outer.right - outer.left, outer.bottom - outer.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
}

static HRESULT open_swapchain(presenter *p, ID3D12CommandQueue *queue, HWND window,
                              UINT width, UINT height, DXGI_FORMAT format) {
    /* Match the source dimensions for a copy. DXGI scales that buffer to the
     * client area, whose size is independent of the title's render resolution. */
    DXGI_SWAP_CHAIN_DESC1 desc = {
        .Width = width, .Height = height, .Format = format,
        .SampleDesc.Count = 1, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = 2, .Scaling = DXGI_SCALING_STRETCH,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, .AlphaMode = DXGI_ALPHA_MODE_IGNORE,
    };
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    typedef HRESULT (WINAPI *create_factory_fn)(REFIID, void **);
    create_factory_fn create_factory = dxgi ?
        (create_factory_fn)(void *)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
    if (!create_factory) return DXGI_ERROR_UNSUPPORTED;

    IDXGIFactory2 *factory = NULL;
    IDXGISwapChain1 *swapchain = NULL;
    HRESULT hr = create_factory(&IID_IDXGIFactory2, (void **)&factory);
    if (FAILED(hr)) return hr;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window, &desc,
                                             NULL, NULL, &swapchain);
    if (SUCCEEDED(hr)) {
        IDXGIFactory2_MakeWindowAssociation(factory, window, DXGI_MWA_NO_ALT_ENTER);
        hr = IDXGISwapChain1_QueryInterface(swapchain, &IID_IDXGISwapChain3, (void **)&p->swapchain);
        IDXGISwapChain1_Release(swapchain);
    }
    IDXGIFactory2_Release(factory);
    if (FAILED(hr)) return hr;
    p->window = window;
    p->desc = desc;
    const UINT output_width = output_dimension("VISPOT_OUTPUT_WIDTH", 1920);
    const UINT output_height = output_dimension("VISPOT_OUTPUT_HEIGHT", 1080);
    size_window(window, output_width, output_height);
    vs_log("d3d12_xs: PresentX swapchain hwnd=%p buffer=%ux%u format=%u requested client=%ux%u",
           window, width, height, format, output_width, output_height);
    return S_OK;
}

static HRESULT make_copy_context(presenter *p, ID3D12Device *device) {
    HRESULT hr = ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     &IID_ID3D12CommandAllocator, (void **)&p->allocator);
    if (FAILED(hr)) return hr;
    hr = ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->allocator, NULL,
                                       &IID_ID3D12GraphicsCommandList, (void **)&p->list);
    if (FAILED(hr)) return hr;
    hr = ID3D12GraphicsCommandList_Close(p->list);
    if (FAILED(hr)) return hr;
    hr = ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&p->fence);
    if (FAILED(hr)) return hr;
    p->completion = CreateEventW(NULL, FALSE, FALSE, NULL);
    return p->completion ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

static void release_copy_resources(presenter *p) {
    if (p->source_in_flight) ID3D12Resource_Release(p->source_in_flight);
    if (p->target_in_flight) ID3D12Resource_Release(p->target_in_flight);
    p->source_in_flight = p->target_in_flight = NULL;
    for (UINT i = 0; i < 2; i++) {
        if (p->planes_in_flight[i]) ID3D12Resource_Release(p->planes_in_flight[i]);
        p->planes_in_flight[i] = NULL;
    }
}

static void plane_dump_write(presenter *p);
static HRESULT wait_for_copy(presenter *p) {
    if (!p->source_in_flight) return S_OK;
    if (FAILED(p->submission_error)) return p->submission_error;
    UINT64 completed = ID3D12Fence_GetCompletedValue(p->fence);
    if (completed != UINT64_MAX) {
        DWORD waited = WaitForSingleObject(p->completion, 1000);
        if (waited == WAIT_TIMEOUT) return WAIT_TIMEOUT_HR;
        if (waited != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(GetLastError());
        completed = ID3D12Fence_GetCompletedValue(p->fence);
    }
    if (completed < p->submitted) return WAIT_TIMEOUT_HR;
    release_copy_resources(p);
    if (completed != UINT64_MAX) { probe_report(p); aux_report(p); plane_dump_write(p); }
    return completed == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}

static void destroy_presenter(presenter *p) {
    if (p->source_in_flight) {
        wait_for_copy(p);
        /* Keep the allocator and resources alive if completion is unknown. */
        if (p->source_in_flight) return;
    }
    if (p->swapchain) IDXGISwapChain3_Release(p->swapchain);
    if (p->completion) CloseHandle(p->completion);
    if (p->fence) ID3D12Fence_Release(p->fence);
    if (p->probe) ID3D12Resource_Release(p->probe);
    for (UINT i = 0; i < 2; i++)
        if (p->dump[i]) ID3D12Resource_Release(p->dump[i]);
    if (p->output) ID3D12Resource_Release(p->output);
    if (p->compose_heap) ID3D12DescriptorHeap_Release(p->compose_heap);
    if (p->compose_pso) ID3D12PipelineState_Release(p->compose_pso);
    if (p->compose_root) ID3D12RootSignature_Release(p->compose_root);
    if (p->list) ID3D12GraphicsCommandList_Release(p->list);
    if (p->allocator) ID3D12CommandAllocator_Release(p->allocator);
    HeapFree(GetProcessHeap(), 0, p);
}

/* Two planes per GDKX "Hardware overlays and swap resources": plane 0 is the
 * background, plane 1 the HUD above it; both hold premultiplied alpha and,
 * with destination [0,0,1,1], fill the display. On the Series S profile the
 * title presents a 1920x1080 game plane plus a 3840x2160 interface plane. We
 * composite both into one game-plane-sized texture (compute pass, SPIR-V
 * injected through vkd3d-proton's VSPV import), then copy that to DXGI. */
typedef struct {
    ID3D12Resource *plane[2];
    RECT rect[2];
} compose_job;

static DXGI_FORMAT srv_format(DXGI_FORMAT f) {
    switch (f) {
    /* Planes are already gamma-encoded (G22): read raw, blend as the scaler does. */
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT: return f;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

static HRESULT compose_pipeline(presenter *p, ID3D12Device *device) {
    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2},
    };
    /* No static sampler: the shader filters from texel fetches. */
    const D3D12_ROOT_PARAMETER parameters[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 8}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {2, ranges}},
    };
    const D3D12_ROOT_SIGNATURE_DESC desc = {.NumParameters = 2, .pParameters = parameters};
    HMODULE backend = GetModuleHandleA("d3d12.dll");
    typedef HRESULT (WINAPI *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    serialize_fn serialize = backend ? (void *)GetProcAddress(backend, "D3D12SerializeRootSignature") : NULL;
    if (!serialize) return E_NOTIMPL;
    ID3DBlob *blob = NULL;
    HRESULT hr = serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL);
    if (FAILED(hr)) return hr;
    hr = ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                          &IID_ID3D12RootSignature, (void **)&p->compose_root);
    ID3D10Blob_Release(blob);
    if (FAILED(hr)) return hr;
    const D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {
        .pRootSignature = p->compose_root, .CS = {present_compose_cs, sizeof present_compose_cs},
    };
    hr = ID3D12Device_CreateComputePipelineState(device, &pso, &IID_ID3D12PipelineState, (void **)&p->compose_pso);
    if (FAILED(hr)) return hr;
    const D3D12_DESCRIPTOR_HEAP_DESC heap = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
                                             D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    hr = ID3D12Device_CreateDescriptorHeap(device, &heap, &IID_ID3D12DescriptorHeap, (void **)&p->compose_heap);
    if (FAILED(hr)) return hr;
    p->compose_stride = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return S_OK;
}

static D3D12_CPU_DESCRIPTOR_HANDLE compose_slot(presenter *p, UINT slot) {
    /* D3D12XboxCreateDevice patched the shared descriptor-heap vtable to the
     * title ABI: 8-byte handles come back in RAX, no hidden return pointer. */
    typedef SIZE_T (WINAPI *handle_fn)(ID3D12DescriptorHeap *);
    D3D12_CPU_DESCRIPTOR_HANDLE h = {((handle_fn)(*(void ***)p->compose_heap)[9])(p->compose_heap)};
    h.ptr += (SIZE_T)slot * p->compose_stride;
    return h;
}

/* Creates the pipeline once and the output texture per output size. Called
 * after the previous present completed, so the descriptors are free. */
static HRESULT compose_prepare(presenter *p, ID3D12CommandQueue *queue, const compose_job *job) {
    if (p->compose_failed) return E_FAIL;
    const UINT width = job->rect[0].right - job->rect[0].left, height = job->rect[0].bottom - job->rect[0].top;
    ID3D12Device *device = NULL;
    HRESULT hr = ID3D12CommandQueue_GetDevice(queue, &IID_ID3D12Device, (void **)&device);
    if (FAILED(hr)) return hr;
    if (!p->compose_pso) {
        hr = compose_pipeline(p, device);
        vs_log("d3d12_xs: PresentX two-plane compose pipeline -> %#lx", (unsigned long)hr);
    }
    if (SUCCEEDED(hr) && (!p->output || p->output_width != width || p->output_height != height)) {
        if (p->output) ID3D12Resource_Release(p->output);
        p->output = NULL;
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc = {
            .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
            .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .SampleDesc.Count = 1, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        };
        hr = ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL,
                                                  &IID_ID3D12Resource, (void **)&p->output);
        if (SUCCEEDED(hr)) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.Format = desc.Format,
                                                    .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
            ID3D12Device_CreateUnorderedAccessView(device, p->output, NULL, &uav, compose_slot(p, 2));
            p->output_width = width;
            p->output_height = height;
            vs_log("d3d12_xs: PresentX two-plane output %ux%u", width, height);
        } else {
            p->output = NULL;
        }
    }
    for (UINT i = 0; SUCCEEDED(hr) && i < 2; i++) {
        D3D12_RESOURCE_DESC desc;
        job->plane[i]->lpVtbl->GetDesc(job->plane[i], &desc);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {
            .Format = srv_format(desc.Format), .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D = {.MipLevels = 1},
        };
        if (srv.Format == DXGI_FORMAT_UNKNOWN) {
            vs_log("d3d12_xs: UNIMPL d3d12_xs.dll!PresentX plane %u format %u for composition", i, desc.Format);
            hr = E_NOTIMPL;
            break;
        }
        ID3D12Device_CreateShaderResourceView(device, job->plane[i], &srv, compose_slot(p, i));
    }
    ID3D12Device_Release(device);
    if (FAILED(hr) && (!p->compose_pso || !p->output)) {
        p->compose_failed = TRUE; /* permanent: the pipeline or output cannot be created */
        vs_log("d3d12_xs: PresentX two-plane composition unavailable (%#lx); presenting plane 0 only",
               (unsigned long)hr);
    }
    return hr;
}


/* ---- VISPOT_PLANE_DUMP ---------------------------------------------------- */
static UINT plane_dump_seconds(void) {
    static int seconds = -1;
    if (seconds < 0) {
        char v[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_PLANE_DUMP", v, sizeof v);
        seconds = n && n < sizeof v ? atoi(v) : 0;
        if (seconds < 0) seconds = 0;
    }
    return (UINT)seconds;
}

static void plane_dump_record(presenter *p, const compose_job *job) {
    for (UINT i = 0; i < 2; i++) {
        ID3D12Resource *plane = job->plane[i];
        D3D12_RESOURCE_DESC desc;
        plane->lpVtbl->GetDesc(plane, &desc);
        if (p->dump[i] && (p->dump_fp[i].Footprint.Width != desc.Width ||
                           p->dump_fp[i].Footprint.Height != desc.Height ||
                           p->dump_fp[i].Footprint.Format != desc.Format)) {
            ID3D12Resource_Release(p->dump[i]);
            p->dump[i] = NULL;
        }
        if (!p->dump[i]) {
            ID3D12Device *device = NULL;
            if (FAILED(ID3D12Resource_GetDevice(plane, &IID_ID3D12Device, (void **)&device))) return;
            UINT64 bytes = 0;
            ID3D12Device_GetCopyableFootprints(device, &desc, 0, 1, 0, &p->dump_fp[i], &p->dump_rows[i], NULL, &bytes);
            D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC buf = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
                                       .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                       .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
            if (FAILED(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                            &IID_ID3D12Resource, (void **)&p->dump[i])))
                p->dump[i] = NULL;
            ID3D12Device_Release(device);
            if (!p->dump[i]) return;
        }
    }
    D3D12_RESOURCE_BARRIER b[2];
    for (UINT i = 0; i < 2; i++)
        b[i] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {job->plane[i], 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    const UINT planes = job->plane[0] == job->plane[1] ? 1 : 2;
    ID3D12GraphicsCommandList_ResourceBarrier(p->list, planes, b);
    for (UINT i = 0; i < 2; i++) {
        D3D12_TEXTURE_COPY_LOCATION dst = {p->dump[i], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                           {.PlacedFootprint = p->dump_fp[i]}};
        D3D12_TEXTURE_COPY_LOCATION src = {job->plane[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
        ID3D12GraphicsCommandList_CopyTextureRegion(p->list, &dst, 0, 0, 0, &src, NULL);
    }
    for (UINT i = 0; i < 2; i++) {
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b[i].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    }
    ID3D12GraphicsCommandList_ResourceBarrier(p->list, planes, b);
    p->dump_pending = TRUE;
}

/* One texel as 8-bit RGBA (premultiplied as stored). */
static void dump_texel(DXGI_FORMAT f, const BYTE *t, BYTE out[4]) {
    UINT32 v = *(const UINT32 *)t;
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        out[0] = t[2]; out[1] = t[1]; out[2] = t[0]; out[3] = t[3]; return;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        out[0] = (BYTE)((v >> 2) & 0xff); out[1] = (BYTE)((v >> 12) & 0xff);
        out[2] = (BYTE)((v >> 22) & 0xff); out[3] = (BYTE)((v >> 30) * 85); return;
    default:
        out[0] = t[0]; out[1] = t[1]; out[2] = t[2]; out[3] = t[3]; return;
    }
}

/* Present probing uses the same copies without writing image files. */
static void plane_probe_report(presenter *p) {
    for (UINT i = 0; i < 2; i++) {
        const D3D12_SUBRESOURCE_FOOTPRINT *fp = &p->dump_fp[i].Footprint;
        if (!probe_rgba8(fp->Format) && fp->Format != DXGI_FORMAT_R10G10B10A2_UNORM &&
            fp->Format != DXGI_FORMAT_R10G10B10A2_TYPELESS &&
            fp->Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && fp->Format != DXGI_FORMAT_B8G8R8A8_TYPELESS) {
            vs_log("d3d12_xs: plane probe #%llu plane %u unsupported format %u",
                   (unsigned long long)p->presents, i, fp->Format);
            continue;
        }
        BYTE *data = NULL;
        D3D12_RANGE range = {0, (SIZE_T)fp->RowPitch * p->dump_rows[i]};
        if (FAILED(ID3D12Resource_Map(p->dump[i], 0, &range, (void **)&data)) || !data) continue;
        BYTE base[4];
        dump_texel(fp->Format, data, base);
        UINT64 total = 0, uniform = 0, alpha = 0;
        for (UINT y = 0; y < p->dump_rows[i]; y += 16) {
            for (UINT x = 0; x < fp->Width; x += 16) {
                BYTE t[4];
                dump_texel(fp->Format, data + (SIZE_T)y * fp->RowPitch + (SIZE_T)x * 4, t);
                uniform += memcmp(t, base, 3) == 0;
                alpha += t[3] != 0;
                total++;
            }
        }
        const D3D12_RANGE none = {0, 0};
        ID3D12Resource_Unmap(p->dump[i], 0, &none);
        vs_log("d3d12_xs: plane probe #%llu plane %u %ux%u fmt=%u uniform=%.3f%% alpha-nonzero=%.3f%% first-rgb=%u,%u,%u",
               (unsigned long long)p->presents, i, fp->Width, p->dump_rows[i], fp->Format,
               total ? 100.0 * uniform / total : 0.0, total ? 100.0 * alpha / total : 0.0,
               base[0], base[1], base[2]);
    }
}

static void plane_dump_write(presenter *p) {
    if (!p->dump_pending) return;
    p->dump_pending = FALSE;
    if (!plane_dump_seconds()) {
        plane_probe_report(p);
        return;
    }
    char dir[MAX_PATH], path[MAX_PATH + 96];
    DWORD n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", dir, sizeof dir);
    if (!n || n >= sizeof dir - 96 || dir[0] != '/') return;
    snprintf(path, sizeof path, "Z:%s/../plane-dump", dir);
    CreateDirectoryA(path, NULL);
    const UINT64 seconds = (GetTickCount64() - p->first_present_ms) / 1000;
    for (UINT i = 0; i < 2; i++) {
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp = &p->dump_fp[i];
        const UINT bpp = fp->Footprint.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
        BYTE *data = NULL;
        D3D12_RANGE range = {0, (SIZE_T)fp->Footprint.RowPitch * p->dump_rows[i]};
        if (bpp != 4 || FAILED(ID3D12Resource_Map(p->dump[i], 0, &range, (void **)&data)) || !data) continue;
        const UINT w = fp->Footprint.Width, h = p->dump_rows[i];
        const UINT step = (w + 959) / 960, ow = w / step, oh = h / step;
        BYTE *rgb = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)ow * oh * 4);
        UINT64 rgb_nonzero = 0, alpha_nonzero = 0;
        if (rgb) {
            for (UINT y = 0; y < oh; y++)
                for (UINT x = 0; x < ow; x++) {
                    BYTE t[4];
                    dump_texel(fp->Footprint.Format, data + (SIZE_T)y * step * fp->Footprint.RowPitch + (SIZE_T)x * step * 4, t);
                    BYTE *o = rgb + ((SIZE_T)y * ow + x) * 4;
                    o[0] = t[0]; o[1] = t[1]; o[2] = t[2]; o[3] = t[3];
                    rgb_nonzero += (t[0] | t[1] | t[2]) != 0;
                    alpha_nonzero += t[3] != 0;
                }
            for (UINT a = 0; a < (i ? 2u : 1u); a++) {
                snprintf(path, sizeof path, "Z:%s/../plane-dump/%05llu-p%u%s.%s", dir,
                         (unsigned long long)seconds, i, a ? "-alpha" : "", a ? "pgm" : "ppm");
                HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (f == INVALID_HANDLE_VALUE) continue;
                char header[64];
                int hl = snprintf(header, sizeof header, "%s\n%u %u\n255\n", a ? "P5" : "P6", ow, oh);
                DWORD written;
                WriteFile(f, header, (DWORD)hl, &written, NULL);
                BYTE *line = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)ow * 3);
                for (UINT y = 0; line && y < oh; y++) {
                    UINT k = 0;
                    for (UINT x = 0; x < ow; x++) {
                        const BYTE *o = rgb + ((SIZE_T)y * ow + x) * 4;
                        if (a) line[k++] = o[3];
                        else { line[k++] = o[0]; line[k++] = o[1]; line[k++] = o[2]; }
                    }
                    WriteFile(f, line, k, &written, NULL);
                }
                if (line) HeapFree(GetProcessHeap(), 0, line);
                CloseHandle(f);
            }
            HeapFree(GetProcessHeap(), 0, rgb);
        }
        D3D12_RANGE none = {0, 0};
        ID3D12Resource_Unmap(p->dump[i], 0, &none);
        vs_log("d3d12_xs: plane dump t=%llus present #%llu plane %u %ux%u fmt=%u rgb-nonzero=%.2f%% alpha-nonzero=%.2f%%",
               (unsigned long long)seconds, (unsigned long long)p->presents, i, w, h, fp->Footprint.Format,
               ow && oh ? 100.0 * rgb_nonzero / ((double)ow * oh) : 0.0,
               ow && oh ? 100.0 * alpha_nonzero / ((double)ow * oh) : 0.0);
    }
}

static void compose_record(presenter *p, const compose_job *job) {
    ID3D12GraphicsCommandList *l = p->list;
    const UINT planes = job->plane[0] == job->plane[1] ? 1 : 2;
    D3D12_RESOURCE_BARRIER b[2];
    for (UINT i = 0; i < planes; i++)
        b[i] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {job->plane[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(l, planes, b);
    UINT constants[8];
    for (UINT i = 0; i < 2; i++) {
        constants[4 * i + 0] = job->rect[i].left;
        constants[4 * i + 1] = job->rect[i].top;
        constants[4 * i + 2] = job->rect[i].right - job->rect[i].left;
        constants[4 * i + 3] = job->rect[i].bottom - job->rect[i].top;
    }
    ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &p->compose_heap);
    ID3D12GraphicsCommandList_SetComputeRootSignature(l, p->compose_root);
    ID3D12GraphicsCommandList_SetPipelineState(l, p->compose_pso);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, 8, constants, 0);
    typedef UINT64 (WINAPI *handle_fn)(ID3D12DescriptorHeap *); /* title ABI, see compose_slot */
    const D3D12_GPU_DESCRIPTOR_HANDLE table = {((handle_fn)(*(void ***)p->compose_heap)[10])(p->compose_heap)};
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(l, 1, table);
    ID3D12GraphicsCommandList_Dispatch(l, (p->output_width + 7) / 8, (p->output_height + 7) / 8, 1);
    for (UINT i = 0; i < planes; i++) {
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b[i].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    }
    ID3D12GraphicsCommandList_ResourceBarrier(l, planes, b);
}

static HRESULT copy_and_present(presenter *p, ID3D12CommandQueue *queue, ID3D12Resource *source,
                                const D3D12_BOX *region, const compose_job *job) {
    HRESULT hr = ID3D12CommandAllocator_Reset(p->allocator);
    if (FAILED(hr)) return hr;
    ID3D12Resource *target = NULL;
    UINT index = IDXGISwapChain3_GetCurrentBackBufferIndex(p->swapchain);
    hr = IDXGISwapChain3_GetBuffer(p->swapchain, index, &IID_ID3D12Resource, (void **)&target);
    if (FAILED(hr)) return hr;
    hr = ID3D12GraphicsCommandList_Reset(p->list, p->allocator, NULL);
    if (SUCCEEDED(hr)) {
        /* A composed frame's source is our output texture, kept in UAV state. */
        const D3D12_RESOURCE_STATES source_state =
            job ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_PRESENT;
        if (job) compose_record(p, job);
        const BOOL sample = present_probe_enabled() && (p->presents % 120 == 119 || p->presents < 3);
        if (job && plane_dump_seconds()) {
            const UINT64 now_ms = GetTickCount64();
            if (now_ms - p->dump_last_ms >= plane_dump_seconds() * 1000ull) {
                p->dump_last_ms = now_ms;
                plane_dump_record(p, job);
            }
        } else if (job && sample) {
            plane_dump_record(p, job);
        }
        D3D12_RESOURCE_BARRIER barriers[] = {
            {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
             .Transition = {source, 0, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE}},
            {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
             .Transition = {target, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST}},
        };
        ID3D12GraphicsCommandList_ResourceBarrier(p->list, 2, barriers);
        D3D12_TEXTURE_COPY_LOCATION dst = {target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
        D3D12_TEXTURE_COPY_LOCATION src = {source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
        ID3D12GraphicsCommandList_CopyTextureRegion(p->list, &dst, 0, 0, 0, &src, region);
        if (sample) {
            probe_record(p, source, region);
            aux_record(p);
            if (p->presents % 1200 == 1199) va_probe(p->presents);
        }
        for (UINT i = 0; i < 2; i++) {
            barriers[i].Transition.StateBefore = barriers[i].Transition.StateAfter;
            barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        }
        barriers[0].Transition.StateAfter = source_state;
        ID3D12GraphicsCommandList_ResourceBarrier(p->list, 2, barriers);
        hr = ID3D12GraphicsCommandList_Close(p->list);
    }
    if (FAILED(hr)) {
        ID3D12Resource_Release(target);
        return hr;
    }

    ID3D12Resource_AddRef(source);
    p->source_in_flight = source;
    p->target_in_flight = target;
    for (UINT i = 0; job && i < 2; i++) {
        ID3D12Resource_AddRef(job->plane[i]);
        p->planes_in_flight[i] = job->plane[i];
    }
    ID3D12CommandList *list = (ID3D12CommandList *)p->list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &list);
    hr = ID3D12CommandQueue_Signal(queue, p->fence, ++p->submitted);
    if (SUCCEEDED(hr)) hr = ID3D12Fence_SetEventOnCompletion(p->fence, p->submitted, p->completion);
    if (FAILED(hr)) {
        p->submission_error = hr;
        return hr;
    }
    hr = IDXGISwapChain3_Present(p->swapchain, 0, 0);
    InterlockedIncrement64(&d3d12_present_count);
    { /* stall monitor (xmem): thread stacks when presents stop */
        static void (WINAPI *beat)(void);
        static int looked;
        if (!looked) {
            HMODULE xm = GetModuleHandleA("xmem.dll");
            beat = xm ? (void *)GetProcAddress(xm, "VispotXMemHeartbeat") : NULL;
            looked = 1;
        }
        if (beat) beat();
    }
    if (hr == S_OK && ++p->presents == 1) {
        p->first_present_ms = GetTickCount64();
        vs_log("d3d12_xs: PresentX submitted first DXGI present");
    } else if (hr == S_OK && p->presents % 120 == 0) {
        const UINT64 elapsed = GetTickCount64() - p->first_present_ms;
        if (elapsed)
            vs_log("d3d12_xs: PresentX submitted %llu DXGI presents (%.1f/s since first)",
                   (unsigned long long)p->presents, (p->presents - 1) * 1000.0 / elapsed);
        tex_report();
        if (p->presents % 600 == 0) d3d12_xs_stats();
    }
    /* Loading can run at a few presents per second: memory every 10 s too. */
    static UINT64 last_memory_ms;
    UINT64 now = GetTickCount64();
    if (hr == S_OK && now - last_memory_ms >= 10000) {
        if (last_memory_ms) {
            mem_log_budget();
            tex_residency_brief();
        }
        last_memory_ms = now;
    }
    return hr;
}

static void *volatile present_sources[4];
int present_is_source(const void *res) {
    for (int i = 0; i < 4; i++)
        if (res && present_sources[i] == res) return 1;
    return 0;
}
static void note_present_source(ID3D12Resource *source) {
    if (present_is_source(source)) return;
    for (int i = 0; i < 4; i++)
        if (!InterlockedCompareExchangePointer((void *volatile *)&present_sources[i], source, NULL)) {
            desc_log_views_of(source);
            return;
        }
}

/* Validates a plane's source rectangle against its resource (empty or absent:
 * the whole resource). */
static HRESULT plane_rect(ID3D12Resource *source, const RECT *rect, D3D12_RESOURCE_DESC *desc, RECT *out) {
    source->lpVtbl->GetDesc(source, desc);
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->SampleDesc.Count != 1 ||
        desc->DepthOrArraySize != 1 || desc->Width > INT_MAX || desc->Height > INT_MAX) return E_INVALIDARG;
    RECT rect_full = {0, 0, (LONG)desc->Width, (LONG)desc->Height};
    if (!rect || (!rect->left && !rect->top && !rect->right && !rect->bottom)) rect = &rect_full;
    if (IsRectEmpty(rect) || rect->left < 0 || rect->top < 0 || rect->right > rect_full.right ||
        rect->bottom > rect_full.bottom) return E_INVALIDARG;
    *out = *rect;
    return S_OK;
}

static BOOL single_plane_forced(void) {
    static int forced = -1;
    if (forced < 0) {
        char v[4];
        DWORD n = GetEnvironmentVariableA("VISPOT_PRESENT_PLANES", v, sizeof v);
        forced = n == 1 && v[0] == '1';
        if (forced) vs_log("d3d12_xs: VISPOT_PRESENT_PLANES=1: presenting plane 0 only");
    }
    return forced;
}

/* hud/hud_rect: optional plane 1, composited over plane 0. */
static HRESULT present_plane(void *obj, ID3D12Resource *source, const RECT *rect,
                             ID3D12Resource *hud, const RECT *hud_rect) {
    note_present_source(source);
    D3D12_RESOURCE_DESC desc;
    compose_job job = {.plane = {source, hud}};
    HRESULT hr = plane_rect(source, rect, &desc, &job.rect[0]);
    if (FAILED(hr)) return hr;
    if (hud) {
        D3D12_RESOURCE_DESC hud_desc;
        note_present_source(hud);
        hr = plane_rect(hud, hud_rect, &hud_desc, &job.rect[1]);
        if (FAILED(hr)) return hr;
    }

    ID3D12CommandQueue *queue = vs_real(obj);
    presenter *p = vs_meta(obj)->user;
    if (!p) {
        ID3D12Device *device = NULL;
        hr = ID3D12CommandQueue_GetDevice(queue, &IID_ID3D12Device, (void **)&device);
        if (FAILED(hr)) return hr;
        p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p);
        hr = p ? make_copy_context(p, device) : E_OUTOFMEMORY;
        ID3D12Device_Release(device);
        if (FAILED(hr)) {
            if (p) destroy_presenter(p);
            return hr;
        }
        vs_meta(obj)->user = p;
    }
    hr = wait_for_copy(p);
    if (FAILED(hr)) return hr;

    const compose_job *compose = NULL;
    if (hud && !single_plane_forced() && SUCCEEDED(compose_prepare(p, queue, &job))) compose = &job;
    const RECT *r = &job.rect[0];
    D3D12_BOX region = {r->left, r->top, 0, r->right, r->bottom, 1};
    UINT width = r->right - r->left, height = r->bottom - r->top;
    DXGI_FORMAT format = desc.Format;
    if (compose) {
        source = p->output;
        region = (D3D12_BOX){0, 0, 0, p->output_width, p->output_height, 1};
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    if (p->swapchain && !IsWindow(p->window)) {
        IDXGISwapChain3_Release(p->swapchain);
        p->swapchain = NULL;
    }
    if (!p->swapchain) {
        window_candidate best = {0};
        EnumWindows(find_window, (LPARAM)&best);
        if (!best.hwnd) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        hr = open_swapchain(p, queue, best.hwnd, width, height, format);
        if (FAILED(hr)) return hr;
    } else if (width != p->desc.Width || height != p->desc.Height || format != p->desc.Format) {
        hr = IDXGISwapChain3_ResizeBuffers(p->swapchain, 0, width, height, format, 0);
        if (FAILED(hr)) return hr;
        p->desc.Width = width;
        p->desc.Height = height;
        p->desc.Format = format;
    }
    return copy_and_present(p, queue, source, &region, compose);
}

static SRWLOCK present_lock = SRWLOCK_INIT;

static HRESULT WINAPI queue_present_inner(void *obj, UINT count, const xs_present_plane *planes,
                                          const void *params);
static HRESULT WINAPI queue_present(void *obj, UINT count, const xs_present_plane *planes,
                                    const void *params) {
    const UINT64 start = ticks_now();
    HRESULT hr = queue_present_inner(obj, count, planes, params);
    const UINT64 end = ticks_now();
    InterlockedAdd64(&t_present, (LONG64)(end - start));
    AcquireSRWLockExclusive(&frame_lock);
    if (t_last_present) { t_present_gap_sum += start - t_last_present; n_present_gap++; }
    t_last_present = start;
    if (n_present_gap == 120) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        double ms = 1000.0 / (double)f.QuadPart, frames = 120.0;
        LONG64 nw = InterlockedExchange64(&n_wait_frame, 0);
        vs_log("d3d12_xs: frame timing (avg/frame over %u presents): present-to-present %.2f ms, in WaitFrameEventX %.2f ms (%lld calls), in PresentX %.2f ms",
               (unsigned)frames, t_present_gap_sum * ms / frames, InterlockedExchange64(&t_wait_frame, 0) * ms / frames,
               (long long)nw, InterlockedExchange64(&t_present, 0) * ms / frames);
        t_present_gap_sum = 0;
        n_present_gap = 0;
    }
    ReleaseSRWLockExclusive(&frame_lock);
    return hr;
}

static HRESULT WINAPI queue_present_inner(void *obj, UINT count, const xs_present_plane *planes,
                                          const void *params) {
    static volatile LONG calls, failures, unsupported;
    LONG call = InterlockedIncrement(&calls);
    xs_present_plane plane[2] = {0};
    RECT rect[2] = {0};
    xs_present_bounds dest[2] = {0};
    ID3D12Resource *source[2] = {0};
    HRESULT hr = S_OK;
    if (count > 2) {
        VS_LOG_ONCE_PER_POW2(unsupported, "UNIMPL d3d12_xs.dll!PresentX plane count=%u", count);
        hr = E_NOTIMPL;
    }
    HANDLE process = GetCurrentProcess();
    for (UINT i = 0; SUCCEEDED(hr) && i < count; i++) {
        xs_present_plane *pl = &plane[i];
        if (!ReadProcessMemory(process, planes + i, pl, sizeof *pl, NULL) ||
            (pl->resource_count == 1 &&
             !ReadProcessMemory(process, pl->resources, &source[i], sizeof source[i], NULL)) ||
            (pl->source && !ReadProcessMemory(process, pl->source, &rect[i], sizeof rect[i], NULL)) ||
            (pl->destination && !ReadProcessMemory(process, pl->destination, &dest[i], sizeof dest[i], NULL))) {
            hr = E_INVALIDARG;
        } else if (pl->resource_count > 1) {
            VS_LOG_ONCE_PER_POW2(unsupported, "UNIMPL d3d12_xs.dll!PresentX plane resource count=%u", pl->resource_count);
            hr = E_NOTIMPL;
        } else if (pl->color_space || (pl->destination &&
                   (dest[i].left != 0.0f || dest[i].top != 0.0f || dest[i].right != 1.0f || dest[i].bottom != 1.0f))) {
            VS_LOG_ONCE_PER_POW2(unsupported, "UNIMPL d3d12_xs.dll!PresentX destination or color conversion");
            hr = E_NOTIMPL;
        } else if (!source[i]) {
            hr = E_INVALIDARG;
        }
    }
    if (SUCCEEDED(hr) && count) {
        AcquireSRWLockExclusive(&present_lock);
        hr = present_plane(obj, source[0], plane[0].source ? &rect[0] : NULL,
                           count == 2 ? source[1] : NULL, plane[1].source ? &rect[1] : NULL);
        ReleaseSRWLockExclusive(&present_lock);
    }
    if (vs_should_log(call) || (FAILED(hr) && vs_should_log(InterlockedIncrement(&failures)))) {
        UINT params_word = 0;
        if (params) ReadProcessMemory(process, (const BYTE *)params + 0x18, &params_word, sizeof params_word, NULL);
        for (UINT i = 0; i < (count ? (count > 2 ? 2 : count) : 1); i++)
            vs_log("d3d12_xs: PresentX #%ld(count=%u, params=%p, params[+0x18]=%#x) plane %u: token=%llu, resources=%u "
                   "resource=%p src=[%ld,%ld,%ld,%ld] dst=[%g,%g,%g,%g] color=%u -> %#lx",
                   call, count, params, params_word, i, (unsigned long long)plane[i].token,
                   plane[i].resource_count, source[i], rect[i].left, rect[i].top, rect[i].right, rect[i].bottom,
                   dest[i].left, dest[i].top, dest[i].right, dest[i].bottom, plane[i].color_space, (unsigned long)hr);
    }
    return hr;
}

static void WINAPI queue_execute_with_token(void *obj, UINT count, void *const *lists,
                                            UINT64 token, UINT flags) {
    static volatile LONG calls;
    VS_LOG_ONCE_PER_POW2(calls, "d3d12_xs: ExecuteCommandListsX(count=%u, lists=%p, token=%llu, flags=%#x)",
                        count, lists, (unsigned long long)token, flags);
    typedef void (WINAPI *execute_fn)(void *, UINT, void *const *);
    ((execute_fn)vs_meta(obj)->slots[10])(obj, count, lists);
}

static ULONG WINAPI queue_add_ref(void *obj) {
    return InterlockedIncrement(&vs_meta(obj)->refs);
}

static HRESULT WINAPI queue_query_interface(void *obj, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D12Object) ||
        IsEqualGUID(iid, &IID_ID3D12DeviceChild) || IsEqualGUID(iid, &IID_ID3D12Pageable) ||
        IsEqualGUID(iid, &IID_ID3D12CommandQueue)) {
        *out = obj;
        queue_add_ref(obj);
        return S_OK;
    }
    return ID3D12CommandQueue_QueryInterface((ID3D12CommandQueue *)vs_real(obj), iid, out);
}

static ULONG WINAPI queue_release(void *obj) {
    vs_xmeta *meta = vs_meta(obj);
    ULONG refs = InterlockedDecrement(&meta->refs);
    if (!refs) {
        if (meta->user) destroy_presenter(meta->user);
        ID3D12CommandQueue_Release((ID3D12CommandQueue *)meta->real);
        tex_collect();
        vs_xobj_free(meta);
    }
    return refs;
}

void present_device_slots(void **slots) {
    slots[XS_SET_FRAME_INTERVAL] = (xs_set_frame_interval_fn)set_frame_interval;
    slots[XS_SCHEDULE_FRAME_EVENT] = (xs_schedule_frame_event_fn)schedule_frame_event;
    slots[XS_WAIT_FRAME_EVENT] = (xs_wait_frame_event_fn)wait_frame_event;
    committed_x_device_slots(slots);
}

void present_queue_slots(void **slots) {
    slots[0] = queue_query_interface;
    slots[1] = queue_add_ref;
    slots[2] = queue_release;
    slots[XS_PRESENT] = (xs_present_fn)queue_present;
    slots[XS_EXECUTE_WITH_TOKEN] = queue_execute_with_token;
}
