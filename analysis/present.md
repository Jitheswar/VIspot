# D3D12.X frame events and presentation

REA/Ghidra analysis of the render thread at `0x142481e90` and its submit helper at `0x142482660`, corroborated by the windowed boot trace, identifies these calls.

| Interface slot | Observed contract |
|---|---|
| Device 78 (`+0x270`) | `SetFrameIntervalX(output, intervalUs, maximumFrameLatency, flags)`. The title uses a null output and 33,333 µs. |
| Device 79 (`+0x278`) | `ScheduleFrameEventX(type, offsetUs, params, flags)`. The title registers types 0 and 2 with zero offsets. |
| Device 80 (`+0x280`) | `WaitFrameEventX(type, timeoutMs, originToken*, flags, outToken*)`. The call returning to `0x14248244e` uses type 0, timeout 0, flag 2, and writes a 64-bit token that the title stores for the frame. A second call returning to `0x14248240b` uses type 2 and an infinite timeout. |
| Queue 32 (`+0x100`) | `PresentX(planeCount, planes, params)`, returning to `0x1424824c7`. The title builds a 72-byte plane with token at `+0x00`, resource count at `+0x08`, resource array at `+0x10`, pixel source rectangle at `+0x18`, normalized floating-point destination at `+0x20`, and a color-space candidate at `+0x28`. The boot plane has one resource, source `[0,0,3840,2160]`, destination `[0,0,1,1]`, and color space 0. The optional present parameters contain a flag-like word at `+0x18`, zero on the boot call. |
| Queue 35 (`+0x118`) | Extended command-list submission `(count, lists, token, flags)`. The global array at `0x1475e7300` holds command lists. The render thread also supplies a stack array and flag 3. Both routes now use the existing queue submission path. |

The public GDK sample corroborates the Set/Schedule/Wait parameter order and the leading PresentX plane fields. [Microsoft GDK presentation sample](https://github.com/microsoft/Xbox-GDK-Samples/blob/main/Samples/Live/InGameStore/DeviceResources.cpp#L598-L712)

The shim schedules per-device events on a monotonic clock. A due event yields a new token. A zero-timeout origin poll with the title's flag 2 can read the current token again. The supported SDR plane is copied on the real direct queue to a same-size DXGI back buffer. DXGI scales it to the title's Win32 client area. `VISPOT_OUTPUT_WIDTH` and `VISPOT_OUTPUT_HEIGHT` request the client size and default to 1920×1080. The copy assumes the source is available in PRESENT/COMMON state. Xbox output selection, latency and token-relative timing controls, multi-plane composition, non-full destinations and color conversion are outside the observed boot path.

## Verification and next blocker

The offline launcher placed the 1920×1080 `Americas` window on free Hyprland workspace 3. The title's present thread obtained token 1 and issued one successful DXGI present for the RGBA8 3840×2160 plane. The captured client area was black. A sustained title present rate could not be measured from one submission.

WineDbg traced the vkd3d-proton fence assertion to title call `0x144fb0aef`. The caller invokes fence slot 12 (`+0x60`) and expects a pointer to a CPU-visible completion value. It polls that address and can enter `MONITORX/MWAITX`. The backend assertion blocks the title before the second present. The watchdog still performs a null write at `0x142215c35` with title caller `0x142215eca`. The next integration step is to map the Xbox fence completion-address ABI and verify queue-ordered updates to the value.
