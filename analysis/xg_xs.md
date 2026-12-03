# Scarlett texture layout ABI

## Import call sites

`vispot iat` maps the two IAT entries below. The bounded executable-section xref
scan followed both import thunks and checked direct RIP-relative IAT calls.
The REA/Ghidra import started through `scripts/rea.sh`. Its full analysis did
not finish during the boot work, so the call windows below use the
`scripts/dis.sh` fallback and the live ABI tracer.

| Export | IAT / thunk | Call instruction VAs |
| --- | --- | --- |
| `XGCreateTextureComputer` | `146793f60` / `145f3ff40` | `140344235`, `140979c75`, `1416f7141`, `145121a5e` |
| `XGSuggestSwizzleMode` | `146793f68` / `145f3ff50` | `140c4b3ce`, `144eccca2` |

Both exports take a 0x38-byte D3D12 resource description by pointer in RCX.
`1416f7100` copies exactly 0x38 bytes before Create. The builder at `144ecc7f0`
writes the fields below, and Suggest's R8 points at the Layout field at +0x2c.

| Desc offset | Field |
| --- | --- |
| 0x00 / 0x08 | Dimension (u32), alignment (u64) |
| 0x10 / 0x18 | Width (u64), height (u32) |
| 0x1c / 0x1e | Depth or array size, mip levels (u16 each) |
| 0x20 / 0x24 / 0x28 | DXGI format, sample count, sample quality (u32 each) |
| 0x2c / 0x30 | Texture layout, resource flags (u32 each) |

Create writes the object through RDX and returns an HRESULT in EAX. Suggest
takes flags in EDX and writes the D3D12 layout through R8. The title passes
flags 0 at both sites. R9 varied in live calls and is unused. The public
[DirectXTex example](https://github.com/microsoft/DirectXTex/issues/498) also
shows the three-argument Suggest call and the `0x100 | mode` encoding.
The builder emits explicit modes such as `0x102`.

## Texture computer vtable

The object starts with a vtable pointer. Slot 1 is Release, with no preceding
QueryInterface slot. All observed calls pass the object in RCX. Slot 2 takes
an explicit output in RDX and returns HRESULT. No observed method needs a
hidden aggregate-return pointer.

| Slot | Windows x64 arguments after object | Return and evidence |
| --- | --- | --- |
| 0 / 1 | none | AddRef / Release count in EAX. Release follows slot 8 at `1416f7233`, and slots 2 and 10 at `145121a8f` and `14034428d`. |
| 2 | `layout*` | GetResourceLayout HRESULT. `140979c9f` reads mip fields from RDX's output. `145121a84` copies a selected plane to a cache. |
| 3 / 4 | none | Resource size / alignment in RAX. Public console-oracle ABI, no title hit yet. |
| 5 | `plane, mip` | Mip byte offset in RAX. Public console-oracle ABI, no title hit yet. |
| 6 | `plane, mip, x:u64, y, slice, sample, bitPosition*` | Texel-element byte offset in RAX. Public console-oracle ABI, no title hit yet. |
| 7 | Unused by identified callers | Inverse coordinate lookup, unimplemented. |
| 8 | `dst, plane, subresource, src, rowPitch, slicePitch` | CopyIntoSubresource HRESULT. Tracer hit at `1416f71fb`. Remaining args are at caller stack +0x20/+0x28/+0x30. |
| 9 | `dst, plane, subresource, src, rowPitch, slicePitch` | CopyFromSubresource HRESULT. Destination is linear memory. Public console-oracle ABI, no title hit yet. |
| 10 | `totalTiles*, packedMipInfo*, tileShape*, count*, first, tilings*` | GetResourceTiling HRESULT. `140344283` initializes count to 16, first to 0, and consumes 12-byte records and the two packed-mip count bytes. |

Independent field corroboration comes from the public D3D12 reference loader console-oracle
tests (D3D12 reference /blob/main/crates/d3d12-reference/tests/xg_oracle.rs)
and ABI notes (D3D12 reference /blob/main/crates/d3d12-reference/src/hle/xg.rs).
Only interface facts were used. VIspot computes layouts with Mesa AddrLib.

| Structure | Size | Offsets |
| --- | --- | --- |
| Resource | 0x1b40 | Size +0, alignment +8, mip count +0x10, plane count +0x14, planes +0x18, dimension +0x1b38 |
| Plane | 0x6c8 | Usage +0, size +8, slice stride +0x10, base offset +0x18, alignment +0x20, bytes per element +0x28, tail fields +0x2c/+0x30, 15 mip records from +0x38 |
| Mip | 0x70 | Size +0, offset +8, slice bytes +0x10, pitch pixels/bytes +0x18/+0x1c, alignment +0x20, padded extents +0x24/+0x28/+0x2c, element extents +0x30/+0x34, pixel extents +0x38/+0x3c, depth +0x40, samples +0x44, swizzle +0x48 |

`140979cac–140979cc2` specifically reads mip pitch bytes, size and slice
bytes at resource offsets `0x6c`, `0x50` and `0x60` plus `mip * 0x70`.

## Gfx10.3 implementation and observations

Mesa AddrLib is pinned at
[`f7aeb0d677e71b68bf2ea04b07c0b7274451deab`](https://github.com/chaotic-cx/mesa-mirror/tree/f7aeb0d677e71b68bf2ea04b07c0b7274451deab/src/amd/addrlib)
(`mesa-25.3.0`). The vendor tree carries the AMD MIT terms and a reduced
factory dispatch to Gfx10. The console layout model uses Gfx10.3 with
32 pipes, 8 packers and 256-byte pipe interleave. The host GPU is independent
of these layout parameters. Pipe/packer values are corroborated by the
D3D12 reference loader console measurements (D3D12 reference /blob/main/HANDOFF.md).

Distinct title tuples with the implemented Suggest policy, all one mip and
one sample with flags `0x300000`.

| DXGI format | Layout value | Dimension | First extent |
| --- | --- | --- | --- |
| 61 R8_UNORM | 0x116 (4KB_D_X) | 2D | 256 × 128 |
| 28 R8G8B8A8_UNORM | 0x102 (256B_D) | 2D | 1 × 1 |
| 30 R8G8B8A8_UINT | 0x102 (256B_D) | 2D | 1 × 1 |
| 41 R32_FLOAT | 0x102 (256B_D) | 2D | 1 × 1 |
| 28 R8G8B8A8_UNORM | 0x115 (4KB_S_X) | 3D | 1 × 1 × 1 |

BC1–BC7 formats address compressed blocks. Copies preserve compressed
elements. The boot trace did not reach a BC request.

`VispotXGDetileSubresource` in [xg_xs.h](../shims/xg_xs/xg_xs.h) takes the
computer, plane, D3D subresource index, the complete Xbox allocation and its
length, and a destination with byte length, row pitch and slice pitch. Use
`subresource = mip + mipCount * arrayIndex` for arrays and `subresource = mip`
for a volume. A volume call copies every depth slice of that mip. Destination
rows hold BC blocks for compressed formats. The caller owns both buffers and
releases the computer through slot 1.

## Verification

From the repo root.

```bash
shims/build.sh xg_xs
shims/xg_xs/build.sh --test
win_test="Z:${PWD//\//\\}\\target\\xg\\xg-layout-test.exe"
WINEDEBUG=-all scripts/run.sh --headless --timeout 50 -- "$win_test"
scripts/run.sh --timeout 150 2>&1 | grep -E 'vispot|wine:'
```

The Windows tests compare surface and mip fields, element addresses and
64 KiB tile shape/counts to AddrLib. They check both copy directions,
detiling with padded row/slice pitches, buffer bounds, and boot mode selection.
The title logged successful slot 8 at `1416f71ff`, streamed 13 zlib shader
reads, created the remaining default textures, and next faulted at
`140cc2861` on a null asset lookup (see [boot trace](boot-trace.md)).

Open items include byte-for-byte console parity for mip tails and reserved
layout fields, multi-plane/metadata and multisample copies, the inverse
coordinate method, in-title verification of slots 2 and 10, and wiring the
detile export to desktop GPU upload. Suggest currently uses AddrLib's
preferred-mode policy. The tests establish agreement with AddrLib and leave
the console's selection policy and asset swizzle parity open.
