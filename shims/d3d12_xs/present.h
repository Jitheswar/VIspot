/* D3D12.X frame pacing and presentation (MIT OR Apache-2.0). */
#ifndef VISPOT_D3D12_XS_PRESENT_H
#define VISPOT_D3D12_XS_PRESENT_H
#include <windows.h>
#include <d3d12.h>

enum {
    /* Device slot = D3D12Device_Function_Table index + 7 (IUnknown, ID3D12Object). */
    XS_CREATE_COMMITTED_RESOURCE_X = 76,
    XS_SET_FRAME_INTERVAL = 78,
    XS_SCHEDULE_FRAME_EVENT = 79,
    XS_WAIT_FRAME_EVENT = 80,
    XS_PRESENT = 32,
    XS_EXECUTE_WITH_TOKEN = 35,
};

typedef struct { FLOAT left, top, right, bottom; } xs_present_bounds;

/* Observed 0x48-byte plane stride. Only the leading resource fields and
 * source rectangle are consumed by the single-plane path. */
typedef struct {
    UINT64 token;
    UINT resource_count;
    ID3D12Resource *const *resources;
    const RECT *source;
    const xs_present_bounds *destination;
    UINT color_space;
    BYTE tail[28];
} xs_present_plane;

typedef HRESULT (WINAPI *xs_set_frame_interval_fn)(void *, void *, UINT, UINT, UINT);
typedef HRESULT (WINAPI *xs_schedule_frame_event_fn)(void *, UINT, UINT, const void *, UINT);
typedef HRESULT (WINAPI *xs_wait_frame_event_fn)(void *, UINT, UINT, const UINT64 *, UINT, UINT64 *);
typedef HRESULT (WINAPI *xs_present_fn)(void *, UINT, const xs_present_plane *, const void *);

void present_device_slots(void **slots);
void committed_x_device_slots(void **slots);
void present_queue_slots(void **slots);
#endif
