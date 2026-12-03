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

## Console profile and two-plane PresentX (Series S)

Sources: GDKX `d3d12_xs.h`, `D3D12XBOX_PRESENT_PLANE_PARAMETERS`, "Hardware overlays and swap resources" and `XSystemDeviceType`; clean-room notes in [compatibility-reference.md](compatibility-reference.md) A1.

- **Device type.** The title's own probe (`FUN_1455deb88`) reads `HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM\ConsoleMode`. `0x60` maps to `XboxScarlettLockhart` (6, Series S) and `0x64` to `XboxScarlettAnaconda` (7, Series X). The official enum is Unknown 0, Pc 1, XboxOne 2, XboxOneS 3, XboxOneX 4, XboxOneXDevkit 5, Lockhart 6, Anaconda 7, ScarlettDevkit 8. `scripts/run.sh` sets the value on every run from `VISPOT_CONSOLE=s|x`. It reads `system.reg` with no Wine start and rewrites only on change. `XSystemGetDeviceType` maps the same registry value, so the two always agree. The default stays `x` until the Series S blocker below is fixed.
- **Plane struct (0x48 bytes).** Token `+0x00`, ResourceCount `+0x08`, ppResources `+0x10`, pSrcViewRects `+0x18`, pDestPlacementBase `+0x20` (normalized), ColorSpace `+0x28`, ScaleFilter `+0x2c` (ignored on Series X|S), ExtendedDescCount `+0x30`, pExtendedDescs `+0x38`, Flags `+0x40`.
- **Semantics.** Plane index 0 is the background and plane 1 the HUD above it. Swap-resource colour is premultiplied alpha. An omitted plane is black with alpha 0. Scaling is limited to 4:1 down and 1:16 up.
- **Title on Series S.** PresentX count 2. Plane 0 is the game, 1920×1080 RGBA8 `[0,0,1920,1080]`. Plane 1 is the interface, 3840×2160 RGBA8. Both use destination `[0,0,1,1]` and colour space 0.
- **Implementation (`present.c`).** A compute pass composites `hud.rgb + (1 - hud.a) · game.rgb` into a texture the size of the game plane. It does manual bilinear filtering from texel fetches, which gives an exact 2×2 average for the 2:1 interface downscale and needs no sampler object. That output is then copied to the DXGI swapchain exactly as the single-plane path copies. The SPIR-V comes from `shaders/present_compose.comp`. `shaders/gen.py` wraps it into `present_compose.h` as a VSPV container for vkd3d-proton. `VISPOT_PRESENT_PLANES=1` presents plane 0 only, for A/B checks. The single-plane path is unchanged. The D3D12.X PresentX test covers the composite: 130 two-plane presents, with the centre pixel checked through `VISPOT_PRESENT_PROBE`.
- **Series S boot needs.** About 300 small MEM_PHYSICAL reservations, so xmem's placeholder-region table went from 64 to 4096 entries (Series X makes 13). FidelityFX also calls `XMemGetWorkingSetStatistics` and `CreateCommittedResourceX`. CreateCommittedResourceX is device slot 76, which is `D3D12Device_Function_Table` index 69 plus 7; the same offset holds for the known slots 73, 74 and 78. FidelityFX's R9G9B9E5 UAV target is retried without UAV, as placed textures already are.
- **Measured (3 boots each, same DLLs, setup input script).**
  - Series S runs at 30 fps (33.3 ms present-to-present) through the intro and menus, with 1920×1080 output. Its 70 s loading art is clean, where Series X shows colour fringing on the same screen.
  - **Blocker:** every Series S boot (3/3) faults about 75 s in. The fault is in `xg_xs.dll` → addrlib `Gfx10Lib::HwlCopySurfaceToMem`, during the render thread's texture detile.
  - Series X ran fault-free. Black UI at 100 s and later appeared in 2 of 3 boots.
