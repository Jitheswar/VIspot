# Xbox DirectStorage (XCRDAPI.dll)

Later paged-request support and BCPack findings are recorded in
[DirectStorage destination pages](directstorage.md).

## Verified boot frontier

With the game directory mounted read-only at Wine's `G:` and networking
unshared, the title calls `DStorageGetFactory`, sets a 32 MiB staging size,
then opens 12 archives through `OpenFile`. The first is `G:\appdata0.rpf`.
The title uses its own synchronous Win32 handle for each initial 4 KiB
read (see `0x140f4363f` and `0x140f4368a`). The Wine relay trace records
12 successful returns from that `ReadFile` call site.
Without the drive mapping, `GetFileAttributesW(G:\appdata0.rpf)` fails
before calling DirectStorage and the title faults in `ucrtbase+0x5fe3a`.

The mapped run used a temporary `dosdevices` overlay and passed
`G:\game_scarlett_master.exe` to the sandboxed launcher.
It passes the earlier fault and stops before creating a DirectStorage
queue. `XMemAllocatePhysicalPages` returns `E_NOTIMPL` to `0x145eb27ac`.
The caller asks for 64 KiB pages (rounded size at `0x145eb2799`), checks for
`eax == 1` and the requested count at `0x145eb27ac–0x145eb27b6`.
The next fault reads address `0x18` at `0x145eb24bf` with return PC
`0x1419f4f5e`. No title queue requests or fence signals ran in this trace.

A standalone PE smoke test in the same Wine sandbox exercised the actual DLL
and read only four bytes from `G:\shaders.rpf`. The worker logged
`XCRDAPI.dll!Read(G:\shaders.rpf, offset=0) -> 9FPR`. The test also passed
FIFO status/event/fence signalling, masked cancellation, EOF reporting,
zlib, and Close/Release. The clean-room RFC 1950/1951 decoder passed 672
differential cases against zlib, including corrupt and truncated streams.

## Static slot map

The import thunk at `0x145f3ff80` reads IAT slot `0x146793fb8`.
The entry call at `0x141d8e4f0` stores the factory in `0x1478f5e78`.
A RIP-relative reference scan followed by small disassembly windows found
the factory calls listed below. The game-side storage wrapper's vtable at
`0x1462fc550` leads to the queue lifecycle methods.

The REA/Ghidra 12.2 factory cross-check timed out during import. The
backend staged a full PE snapshot under `/tmp` despite the wrapper's
cache settings, so the request cross-check was stopped. Both REA scratch
directories were cleaned up. The table retains the earlier static evidence.

| Object | Slot | Method | Evidence |
|---|---:|---|---|
| Factory X2 | 2 | Release | Shutdown tail call at `0x1428cb203`. |
| Factory X2 | 4 | OpenFile | `0x1428c8c1e`, `0x1428c9d54` pass wide path, file IID, and out pointer. Both check file attributes first. |
| Factory X2 | 5 | CreateStatusArray | `0x1428c9522` passes one entry, name, status IID, and out pointer. |
| Factory X2 | 8 | SetStagingBufferSize | `0x141d8e515` passes `0x2000000`. |
| Factory X2 | 10 | CreateQueue1 | `0x1428c95c7` passes descriptor, X2 queue IID, and out pointer. Descriptor has source at `+0`, capacity at `+8`, signed priority at `+a`, name at `+10`, options `1` (manual Submit) at `+18`. |
| Queue X2 | 3 | EnqueueRequest | `0x1428c9a0b` passes stack request built at `0x1428c9960`. |
| Queue X2 | 4 | EnqueueStatus | `0x1400e8940` passes the status object and index zero. |
| Queue X2 | 6 | Submit | `0x1400e894d` immediately follows EnqueueStatus with no extra arguments. |
| Queue X2 | 8 | Close | `0x1428c9637` calls it during storage wrapper teardown after releasing the status object. |
| Status array X | 2 | Release | `0x1428c961f` releases the object stored at wrapper `+0x30`. |
| Status array X | 3 | IsComplete | `0x1400e8981` and `0x144f65847` poll index zero and test AL. |
| File X | 2 | Release | The file object is stored at the start of the wrapper at `0x140f43623`. `0x1428c8a0f` releases the wrapped file. |

The base factory CreateQueue (3), file Close and GetHandle (3–4), queue
Signal, Cancel, GetErrorEvent, RetrieveErrorRecord, Query, EnqueueSetEvent
and Query1 (5, 7, 9–13), and status GetHResult (4) are implemented using
the documented interface shapes and compatible slot order. The addresses
above establish the slots used by the inspected title paths.

| Interface | IID |
|---|---|
| IDStorageFactoryX2 | `62959d11-d45f-4884-a0a3-f7862ea243ae` |
| IDStorageFileX | `43704f9f-27c6-4a9f-8815-d16527894df4` |
| IDStorageStatusArrayX | `cd66d752-2786-44f7-9070-e2a6fdad3f1b` |
| IDStorageQueueX2 | `3c02cb0c-c050-4195-99a1-a1ce94ba33c5` |

The static batch order is create status array, create queue, enqueue
requests, enqueue status index 0, Submit, poll IsComplete, then reuse
or close the queue. No D3D12 fence or event is passed along this path.

## Request layout and compression

The 0x48-byte Xbox layout agrees with the documented Xbox request and the
stores before `0x1428c9a0b`. Offsets below are hexadecimal.

| Offset | Field |
|---|---|
| `00` | Options, u64 |
| `08` | Destination pointer or physical page array |
| `10` | Destination page offset for physical-page requests |
| `18` | Destination byte count, u32 |
| `20` | File COM pointer, source memory pointer, or source page array |
| `28` | File offset, u64, or source page offset for physical-page requests |
| `30` | Source byte count, u32 |
| `34` | Intermediate byte count, u32 |
| `38` | Cancellation tag, u64 |
| `40` | Optional request name pointer |

The title's inspected constructor sets bit 22 for memory source and bit 0
when the asset metadata byte is 3. These select uncompressed requests or
RFC 1950 zlib. It leaves BCPack (bits 1–4), swizzle (5–20), and physical
page flags (21 and 23) clear. This is static evidence only. The runtime
smoke test observed raw and zlib with BCPack 0. The title issued no queued
requests before the fault.

## Implementation boundaries

- The shim resolves content against `VISPOT_GAME_DIR` or the launched PE's
  directory when the launcher used `.vispot.local`. It maps Xbox `G:`
  internally for OpenFile and verifies final file paths against that root.
  The launcher still needs a Wine drive mapping for the title's Win32 calls.
- The shared pool is sized from `GetActiveProcessorCount`. Each queue drains
  in order, and different queues can run concurrently. File Close waits for
  reserved submitted reads. Queue Close waits for in-flight work and
  invalidates pending commands and status markers.
- Fence notification uses the standard `ID3D12Fence::Signal` COM boundary.
  The shim logs the vtable owner when it can resolve the module. The smoke
  test used a test fence. The Xbox D3D12 shim's fence ABI remains unverified.
- Unsupported options report `E_NOTIMPL` and log the format. Remaining gaps
  include BCPack decoding, swizzle, physical-page source buffers, alternate interface IIDs,
  factory affinity/debug/stats, and console priority scheduling. Staging size
  is validated; compressed file reads use per-request buffers.
- Sources for interface shapes and decompression are the public
  [Xbox DirectStorage reference](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/dstorage/dstorage_members),
  [RFC 1950](https://www.rfc-editor.org/rfc/rfc1950), and [RFC 1951](https://www.rfc-editor.org/rfc/rfc1951).
