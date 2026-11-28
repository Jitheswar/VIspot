# xg_xs: official GDKX layouts vs the clean-room AddrLib path

`shims/xg_xs` forwards its layout math to the owner's licensed GDKX PC-tools
`xg_xs.dll` (devpctools gen9, x64) when `VISPOT_XG_DLL` names it.
`scripts/run.sh` exports it when `target/gdkx/pc/xg_xs.dll` exists. Our shim has
the same base name, so the script loads the official DLL from a renamed copy,
`target/gdkx/pc/xg_xs_official.dll`. Both files are gitignored and never
committed. When the official DLL is absent (CI), the clean-room path (pinned Mesa
AddrLib, Gfx10.3) serves every call.

## What forwards

- `XGSuggestSwizzleMode` calls the official function.
- `XGCreateTextureComputer` creates the official computer, wrapped in a 14-slot
  vtable in the official slot order (xg_xs.h):
  - AddRef, Release, GetResourceLayout, GetResourceSizeBytes,
    GetResourceBaseAlignmentBytes, GetMipLevelOffsetBytes,
    GetTexelElementOffsetBytes, GetTexelCoordinate, CopyIntoSubresource,
    CopyFromSubresource (takes a sample index), GetResourceTiling,
    GetTextureViewDescriptor, IsTiledResource, GetSwizzlePatternInfo.
  - The wrapper's CopyIntoSubresource also notifies d3d12_xs
    (`VispotTextureSubresourceWritten`).
- The VIspot-only exports run on the official computer:
  - `VispotXGDetileSubresource` calls CopyFromSubresource on the n-th data plane.
  - `VispotXGSubresourceSpan` uses mip offsets aligned down to the plane's
    swizzle block (GetSwizzlePatternInfo), so the members of a tail share one
    span.
  - `VispotXGSubresourceTouches` uses GetTexelElementOffsetBytes.
  - `VispotXGSameLayout` compares the official layouts.
- Initialization: XGInitializeLibrary, then XGSetHardwareVersion.
  `VISPOT_XG_HARDWARE` sets the version. run.sh derives it from
  `VISPOT_CONSOLE`: Series S gives 4 (Lockhart), Series X gives 5 (Anaconda).
- `VISPOT_XG_DIFF=1` compares each distinct title desc once against the
  clean-room path and logs `xg_xs: DIFF ...`. It also compares each
  XGSuggestSwizzleMode call, with the title's flags.
- `VISPOT_XG_OFFICIAL=suggest|computer|none` limits forwarding (diagnostics).

## Differential matrix (shims/xg_xs/tests/layout.cpp, Anaconda)

The matrix has 5148 descs: 33 formats (colour, BC1-7, the depth/stencil formats
40/55/45/20/19/44 and 118-120) × 12 shapes (1D, 2D, arrays, cube-sized array,
2560x1440 depth, RT, UAV, 3D) × 13 layouts. It compares suggest, create, size,
alignment, planes, mips and sampled texel addresses.

| Finding (official vs clean-room before this change) | Status |
| --- | --- |
| The default/suggested swizzle was wrong for nearly every texture. AddrLib's preference picked VAR, 256B and *_X modes. XG_XS picks: 1D LINEAR; 64KB tiled layouts 64KB_D, or 64KB_Z_X for DSV; 2D DSV 64KB_Z_X; RT 64KB_R_X; a 2D UAV 64KB_R_X above 64 KiB per slice, else 4KB_S_X (inferred from the title's descs); everything else 4KB_S. The bytes differed accordingly. | Clean-room now uses this rule. 2D colour/BC textures match byte for byte. |
| XGSuggestSwizzleMode echoed an extension (0x1xx) or ROW_MAJOR layout; XG_XS ignores both. | Fixed in the clean-room path |
| Explicit swizzle layouts on 2D/3D colour/BC textures: sizes, mip offsets and texel addresses match. | OK |
| A render target gets a CMASK plane (usage 2, +32 KiB at 1080p, after the texels; alignment 8 KiB). DSV depth gets an HTILE plane first (0x60000 at 2560x1440), so the depth plane starts at 0x60000. The clean-room path models no metadata planes, so RT/DSV sizes were too small. | Official only |
| Depth formats without DSV: XG_XS keeps depth+stencil as two default planes with their own sizes (larger than ours for 4KB/64KB modes). D32_S8X24 in 3D is one 8-byte plane. Format 120 has 1-byte elements. | Official only |
| 3D: XG_XS reports SliceSizeBytes per SliceDepthElements block and different per-mip OffsetBytes. Texel addresses still match. | Metadata-only difference |
| 96-bit RGB32: XG_XS suggests 4KB_S but rejects creation; we return LINEAR. 1D BC textures: XG_XS rejects them; we accept them. | Not changed |

Hardware: the clean-room AddrLib config follows `VISPOT_XG_HARDWARE`.
`target/xg/probe` swept gbAddrConfig against official hardware version 4: only
NUM_PIPES=3 and NUM_PKRS=2 (8 pipes, 4 packers) reproduce XG_XS Lockhart texel
addresses, 0 of 1,304,050 sampled texels differing (2D; 16 swizzle modes; 8,
32, 64 and 128 bpp). The previous build used the Series X values (5/3) for both
consoles.

Detiling: with the official library, `VispotXGDetileSubresource` runs the
official CopyFromSubresource. On the clean-room path, AddrLib's LUT block copy
(Addr2CopySurfaceToMem) is no longer used for VAR swizzles or surfaces without
an equation. Series S boots faulted there at about 75 s
(`Gfx10Lib::HwlCopySurfaceToMem`) on the title's 0x11f (VAR_R_X) layouts, which
our old AddrLib-preferred suggestion had handed out. Those surfaces now use the
per-texel path.

The clean-room path still lacks CMASK/HTILE/DCC planes. A title boot with the
official library therefore gets larger RT/DSV allocations than the fallback.

## Title boot, first run (scripts/run.sh --timeout 90, VISPOT_XG_DIFF=1, Anaconda)

- The official library loads (`xg_xs: layouts from official XG library ...
  (hardware version 5)`). There are no xg_xs errors or UNIMPL calls.
- Texture uploads are identical to the clean-room baseline: `texture images=465
  uploads=465 subresources=1550 bytes=106997322`, and present-to-present is
  33.33 ms in both runs. prep-mean is 3.2 ms with the official library and
  3.1 ms with the clean-room path.
- 1024+ distinct title descs were compared, and about 51 differ. All the
  differences are among those listed above:
  - The suggested swizzle for small UAV-only textures: 4KB_S_X where we chose
    64KB_R_X. This is now fixed.
  - The HTILE plane on DSV depth: +0x60000 at 2560x1440, and the depth/stencil
    planes shift by that amount.
  - The DCC plane (usage 9) on `ALLOW_DCC|RT` targets: +0x8000 to +0x3c000.
  - 3D slice metadata.

## Both consoles (scripts/nav-run.sh, 110 s, shims built from 3dd8bbe)

| Run | Result |
| --- | --- |
| S, official (hardware 4) | No fault for 110 s; 465 images/uploads; 33.3 ms. Shots show the account-picker screen. |
| S, clean-room | No fault for 110 s. Before the VAR guard, every S boot faulted at about 75 s in HwlCopySurfaceToMem. Shots show loading art. |
| S, clean-room (second run) | No fault; shots show the account-picker screen, the same as the official runs. |
| S, official DLL loaded, forwarding off | Brightness calibration screen |
| S, official computers only / official suggest only | Art / account picker. With the title's flags, suggestions are identical to the clean-room ones (0 DIFF suggest lines). |
| X, official (hardware 5) | Loading art clean; 465 images/uploads; 33.3 ms |
| X, clean-room | Loading art with green/magenta fringing at the edges (cars, boat) |

The Series S screen state (art, account picker or brightness) varies between
runs of the same configuration. It is the title's UI flow, not a layout
difference. The Series X fringing appeared only in the clean-room run of this one
pair. 1768ea6, landed afterwards, attributes intro fringing to Bink video-plane
rescans, so this pair does not prove a layout cause.

## Detile fast path (performance)

Official CopyFromSubresource works per texel. With it on every streamed
upload, Series S fell from 33 ms to 235-350 ms per frame after about 2,600
submissions (parent runs sdef1-4). Layout decisions still come from the official
library. On its first detile, each official computer builds a clean-room
(AddrLib) twin with the official swizzle mode. The twin is used only if it
reproduces the official layout: a single data plane at offset 0, no depth/MSAA/3D,
an AddrLib block-copy mode (no VAR, valid equation), equal slice stride, equal
mip offsets and extents, and equal sampled texel addresses (5x4 points, first
and last array slice, every mip). The detile then uses AddrLib's block copy;
anything else stays on the official CopyFromSubresource. The
`d3d12_xs: texture images=...` line now ends with
`detile-ms=<interval> (interval) <total> (total)`.

Series S, default, 320 s with 19 scripted A presses:
- 529 images, 2045 uploads, 3163 subresources.
- Detile: 625 ms in total, at most 149 ms per 240-submission interval during
  the streaming burst.
- Frames: 33.3 ms, apart from a single 211 ms interval during the burst; no
  fault.
- Only 3D volumes took the official path.
