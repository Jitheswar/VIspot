# Xbox placed texture uploads

CreatePlacedResourceX keeps the title VA in the texture's private COM data and
creates a separate backend image. The upload tracker uses the original Xbox
description to compute the backing span of each subresource. Only supported
single-sample color formats are registered.

- XG CopyIntoSubresource notifies the matching placement by layout and
  subresource. DirectStorage publishes a successful memory destination range
  before executing the batch's status, fence or event commands. In-flight
  destinations are excluded from upload snapshots.
- Ordinary graphics allocations use Wine write-watch. The tracker collects and
  resets a shared page list once per allocation region, so adjacent textures
  can see the same write. It fingerprints the affected tiled spans before
  staging. File-backed physical views lack write-watch. The tracker checks
  their contents for textures without render-target or UAV usage and for
  explicitly mapped linear textures. Successful XG or storage writes work
  for all registered textures regardless of how the backing VA was allocated.
- Each changed subresource is detiled into a D3D12 upload footprint. BC rows
  contain compressed blocks. Packed mip tails can share dirty spans, so the
  tracker compares the logical texels before uploading unchanged siblings.
  DirectStorage checks which shared subresources its byte range touches.
- A dedicated direct queue copies the staging footprints to their images. It
  starts with the backend's COMMON state, restores states from the title's
  submitted transition barriers, and accounts for copy-queue and
  simultaneous-access decay. It defers uploads during split transitions. Title
  queues wait on the upload fence before submitting their lists. Staging and
  destination references are retired after the fence completes. Title GPU image
  copies continue to target the backend image and remain there when the CPU
  backing data is unchanged.

The Windows readback test covers BC3 with two array slices and four mips,
write-watch and file-backed placements, a subsequent CPU update inside a shared
mip tail, GPU image copies, and ordered DirectStorage completion. It checks
every payload byte through vkd3d-proton.

The 150-second title run logged three images, three subresources and 4,224
payload bytes by present 3,960. The counters stayed flat after present 240.
Mean submission preparation time was 0.638 ms, including lock waits, with a
57.3 ms startup peak. The title logged no crash or upload failure. At the
same present count, both baseline `828227e` and the final run averaged
28.0 presents/s (35.7 ms per present) from first present. This comparison
includes startup work after first present and uses the rounded launcher
telemetry.

The title must order CPU backing writes against previous GPU uses of the same
subresource. GPU writes through a raw buffer alias do not yet update the dirty
tracker mid-list. Raw CPU writes to an unwatched RT or UAV placement require a
map or an explicit producer notification. Same-value raw writes are
indistinguishable from unchanged backing content. Depth/stencil and MSAA remain
outside the CPU upload path. The title's graphics PSOs still use placeholders,
so presentation cadence measures boot and menu work only.
