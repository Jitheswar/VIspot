# DirectStorage destination pages

The contiguous request ABI and queue slot map are in [xcrdapi.md](xcrdapi.md).
The later `0x200000` destination option uses the same 0x48-byte request.
The first traces with the old shim recorded two option words that took the
unsupported path: `0x200001` (zlib) and `0x20000a` (BCPack selector 5).

## Request layout

REA/Ghidra found the paged constructor at `0x144ffd520`. Its helper at
`0x144ffd8c0` uses the destination's 64 KiB page index within a tracked
VA range to find the corresponding eight-byte list entry. When the helper
returns a pointer, the constructor stores it at request `+0x08`, sets
option `0x200000`, and puts
the low 16 bits of the destination byte address at `+0x10`. It enqueues
through queue vtable slot 3, with return address `0x144ffd772`. The
contiguous constructor at `0x1428c9960` uses the same slot.

| Request offset | Paged destination field |
|---|---|
| `+0x00` | Options, u64, with bit 21 set |
| `+0x08` | Pointer to an array of u64 xmem frame numbers in output order |
| `+0x10` | Byte offset in the first 64 KiB page, u16 |
| `+0x18` | Total output bytes, u32 |

Each frame number is the first 4 KiB frame of an xmem 64 KiB page. Dividing
the frame number by 16 gives the shim's backing-page index. The required
number of entries is `ceil((first_offset + output_bytes) / 65536)`.
For example, the probe observed two 4 KiB reads targeting frame `0x80430`
at offsets 0 and 4096, and a 256 KiB read starting with frame entries
`0x7a940`, `0x7a950`, and `0x7a960`.

XCRDAPI snapshots the frame array at enqueue. A worker stages raw bytes or
inflates zlib before writing any physical page. xmem holds its physical
memory lock while resolving the backing pages and mapped aliases and
while XCRDAPI publishes the write. Every mapped alias, including GPU-view
mappings, receives BEGIN before the scatter and COMPLETE after the writes.
A page with no mapped alias can still receive data in its backing.

## Baseline prevalence

The diagnostic title run `ds-probe2` recorded 627 paged enqueues from
`0x144ffd772`, including 501 zlib requests and 126 BCPack requests.
The zlib requests included one- and four-page output and partial-page
offsets. All BCPack requests addressed ranges in
`data/ttdb/graphics/ttdb_graphics.ttpf`; their request names were empty.
The trace identifies archive paths and byte ranges. Asset names inside
the archive were unavailable from the request.

| BCPack selector | Requests | Stored size range (bytes) | Output size and count |
|---:|---:|---:|---|
| 1 | 6 | 34,364–40,883 | 64 KiB × 6 |
| 5 | 100 | 19,515–65,030 | 64 KiB × 100 |
| 7 | 20 | 49,034–257,714 | 64 KiB × 11, 256 KiB × 9 |

## Title verification

The `ds-verified` run used the eight scripted A presses and captured the
setup screen at 165 seconds. It produced all eight requested captures,
and the run wrapper reported `run rc=1` at shutdown. The shim processed
18,405 contiguous reads and 627 paged reads. All contiguous reads and
500 of 501 paged zlib reads returned `S_OK`. All 126 BCPack requests
returned `E_NOTIMPL` after the zero fill.

The remaining zlib request returned `ERROR_INVALID_DATA`. The 1,731-byte
stream at `data/ttdb/maps/ttdb_maps_5_7.ttpf+0x543d6c00` independently
inflates to 16 KiB with a valid trailer. The request declares 4 KiB at
offset 4 KiB in its first page. The shim rejects the size mismatch before
writing the destination. The setup screenshot still shows missing glyphs.

## Regression tests

`tests/win/run.sh` passed all 13 tests. The paged request test checks
that queued requests retain the frame list, that raw and zlib payloads
scatter across non-contiguous pages, and that partial writes preserve
surrounding bytes. It also checks corrupt zlib, invalid frames, and the
BCPack zero fill. The xmem test checks enumeration and write coherence
across two aliases of the same physical page.

`cargo check --locked` passed offline. The scoped `cargo test --locked`
run passed 60 tests with five ignored by default. Four `title_corpus`
tests were filtered out because their fixture reads the whole
`shaders.rpf` archive. The bounded title run above exercises the actual
file-backed DirectStorage queue.

## BCPack software path

REA inspected the PE imports and exports of all 16 DLLs shipped beside
the title. None imports or exports a named BCPack or DirectStorage decoder.
The title's import inventory names `XCRDAPI.dll!DStorageGetFactory` as its
DirectStorage entry.
A REA/Ghidra string search for BCPack, DirectStorage, and BC/texture
decompression terms found `fiDeviceDirectStorage` at `0x1467835d6`. Its
cross-references are in the queue setup. This scans analyzed strings and
public exports. An unnamed or statically linked fallback is still possible.
No callable software decoder was identified.

For BCPack requests with a supported destination layout, the worker zeros
the addressed destination bytes,
publishes that write to the texture tracker, and reports `E_NOTIMPL` through
the existing queue status and error record. The log names the selector and
its archive byte range. Setting `VISPOT_XCRD_TRACE=1` records each processed
read and its HRESULT for exact counts.

A clean-room implementation needs a specification or independently observed
input/output pairs for selectors 1, 5, and 7, starting with selector 5. A
reference Xbox decode of authorized small samples could establish stream
framing, entropy tables, how the stream restores BC endpoints and indices,
and how it orders the resulting BC blocks. The decoder needs exact byte
agreement on whole and partial pages before testing texture upload. It also
needs fixtures for malformed input, output bounds, and any zlib/BCPack
combination that uses the intermediate size. Its output must preserve the
original BC blocks for upload.

Sources include the title's PE import inventory in [imports.txt](imports.txt),
REA `inspect-pe-imports` and `inspect-native-exports` results from the
shipped DLLs, REA/Ghidra `search` and `xrefs` on the title, and the
[Xbox DirectStorage API reference](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/dstorage/dstorage_members)
cited by the existing ABI analysis.
