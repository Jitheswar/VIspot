# VIctory family: clean-room reference notes

These notes come from reading four GPL-3.0 Windows compatibility layers that
already run this title. They contain facts only: formats, ABI, slot numbers,
magic values and the root causes of bugs. No code, data table or binary was
copied. Each `[n]` points to the Sources section.

**Build match.** The references target the title's Xbox Series build v1.0.2.1,
which they also call "April 2026". Their image offsets agree with ours:
`title+0xf2c470` is our `FUN_140f2c470`, and the 33,333 µs frame interval is the
same. So the offsets below probably apply to our dump, but each one should be
checked in REA before we rely on it.

**Architecture difference.** VIctory is a full HLE loader on Windows with a
D3D12 host and no Wine. Its GPU memory is *copied*: title memory goes to host
buffers, and write watches, guards and hashes find out what changed. VIspot
*aliases* buffers through `OpenExistingHeapFromAddress1`, so most of their
coherency machinery is not needed here. Their texture, descriptor and ordering
findings still apply, because our textures are also separate images.

---

## A. Intermittent black UI (interface plane, UI targets, rings, coherency)

### A1. How the interface reaches the screen (NEW)

- **Series X profile** (ours: one 3840×2160 plane). The title never shows the
  interface as a separate PresentX plane. It keeps an **interface render
  target of its own**: 3840×2160 RGBA8 with **its own depth buffer**. It
  composites that target over the frame with **one triangle**: vertex shader
  hash `0602c2384acbb3b2`, pixel shader `a78d088fa55aa495`. The blend is ONE /
  INV_SRC_ALPHA, because the interface target holds premultiplied alpha. It is
  the **last draw into the presented texture** each frame, after the scene
  composite into the same texture. They found it in every frame listing and
  use it as the "HUD-less colour" cut point for frame generation. [1:1d0fa87,
  dlss.md, streamline.rs]
- **Series S profile.** PresentX gets **two planes**, 72 bytes apart. Plane 0
  is the game at 1920×1080 RGBA8 with destination `[0,0,1,1]`. Plane 1 is the
  interface at 3840×2160 RGBA8, also `[0,0,1,1]`. Showing only plane 0 hid the
  account picker, the logo, the loading art, "NINE MONTHS AGO" and every
  prompt, which gave the "black boot". The fix blends plane 1 over plane 0 with
  premultiplied alpha. Whether the console blends straight or premultiplied is
  unconfirmed; `VICTORY_PLANE_ALPHA=straight` is their A/B switch. A
  regression came from the compose pass's own root signature: adding a
  **static sampler** to it alone corrupted the title's picture on NVIDIA. The
  fix removed the sampler and filters manually from four texels. [3:PR 1081
  7f27af9; 1:45e90f4, 7997a20, compose.rs, queue.rs]
- **Compared with VIspot.** [present.md](present.md) already has the 72-byte
  plane layout, so that part is known. New: the plane count depends on the
  console profile, and the Series X interface lives in a separate premultiplied
  RGBA8 target with its own depth, composited by one known draw.

**Implication for the black UI.** Loading art and the logo do render. That
shows the composite triangle runs and that the interface target sometimes has
content. Missing panels, buttons and glyphs mean the draws *into the interface
target* fail. Our zero skipped draws mean they run but produce nothing. These
causes match that, in priority order:

1. A **depth or stencil test** against the interface target's own depth
   buffer. If that buffer is never cleared, or cleared through a path we do not
   emulate, it holds whatever VRAM held. Per-boot garbage would explain about
   half of boots failing. Check which DSV is bound with the interface RTV and
   whether our provisional clear slots 51/52 fire for it. The reference
   confirms 51 = ClearDepthStencilView and 52 = ClearRenderTargetView on the
   pre-shift layout, the same indices as ours. The reference does not emulate
   HTILE, CMASK or DCC metadata; it relies on the host rendering through the
   API. [1:texture.rs in victory-formats, list.rs]
2. The **slot 74 / slot 31 ABI mismatches** in D1 below. Both are real
   divergences from the reference, and both can cause timing-dependent
   corruption.
3. **CPU-written textures written through an alias view**. See A2.
4. UI art that comes through **BCPack**. We zero-fill those requests today
   (Part B).

### A2. CPU-written textures and ordering bugs they fixed (partly NEW)

- **Glyph atlases, movie frames, streamed pages and layout-library copies** are
  textures the title writes on the CPU in tiled layout. They need detiling on
  every change. [1:texture.rs]
- **Writes through another view.** The title writes some textures *through a
  different VA of the same physical pages*, so a write watch or guard on the
  texture's VA never sees the write. The boot logo video and the loading
  animation flickered for this reason. Fix: a texture whose hash changed
  without a watched write is hashed **at every check for 64 frames**. **Every
  texture also starts "hot"**: the six-star screen of the first seconds was
  written before the first check, and the hash never caught it changing.
  Missing this is nondeterministic, because it depends on whether the write
  lands before or after registration. That makes it a strong candidate for our
  intermittent failures. Our tracker fingerprints only on write-watch-dirty
  spans in watched memory ([texture-upload.md](texture-upload.md)). A GPU-view
  alias such as the slot-31 pool mappings or the `XMemMapPhysicalPagesScatter`
  CPU view would bypass it. [1:texture.rs `hot_textures`]
- **Record-time versus submit-time upload decisions.** A list recorded the
  upload of a title texture only if staging had changed *when the list was
  recorded*. When the memory changed between recording and submission, only
  the next list uploaded it, a frame late. Video rings then showed old frames
  out of order. Fix: decide at submission, on the list's prelude. Linear
  single-level R8 video planes always record their copy, through a per-list
  upload buffer held until the list's fence. VIspot already decides at
  submission, which is correct. Keep it that way. [1:91df493, 77e13a9]
- **Streaming bytes arrive after recording.** Data a list depends on may land
  after the list is recorded but before it runs, because the title's queue
  waits for its streaming. Snapshot title memory at submission, not at record
  time. [1:d2a8f03]
- **New texture shown in a slot while earlier lists still read the slot.**
  This one is specific to their lazy host textures. They hold the old view, or
  a neutral 1×1, until earlier submissions finish. It caused device losses.
  [1:ee3fb52, 3bab23c]
- **The title's constant ring.** It lives in a 174 MB buffer at `0x34e10000`.
  That buffer sits inside a 185 MB below-4 GiB graphics reservation at
  `0x34310000`, built from **one** `XMemAllocatePhysicalPages` and five
  consecutive `XMemMapPhysicalPages`. The title writes about 480 bytes of
  constants a frame, at a new ring position each time, **just before the draw
  that reads them**. It also does one CPU-side buffer copy of about 20 KiB a
  frame from the ring. Eleven skinning dispatches a frame write through a view
  of the *whole* 174 MB heap, at positions read from job records. The heap is
  never tile-mapped. On aliased memory this is coherent. Watch for an import
  that pins pages *before* all five mappings exist: our
  [memory-and-descriptors.md](memory-and-descriptors.md) notes the "remap
  risk". [1:port.rs, host/card_steps.rs, host.rs]
- **Re-binding render targets.** They skip identical re-binds by comparing the
  *views*: resource, host texture and description. Handles are not compared,
  because the title rewrites views behind unchanged handles. Any cache we add
  must key on view contents. [1:ca1d519]
- **Root constant buffers** need only 16-byte alignment on the console. Host
  D3D12 needs 256, so they copy misaligned ones into scratch memory. Vulkan
  `minUniformBufferOffsetAlignment` raises the same issue if root CBVs become
  real UBOs. [1:c96525d]
- **Root views have no size.** They treat constant buffers as 64 KiB and other
  root views as the rest of their buffer. With a 1 MiB cap, 1,452 of 2,021 mesh
  vertex streams in one cutscene frame reached further. The result was meshes
  without bodies and exploded triangles. That is relevant to our "3D geometry
  distorted". [1:draw.rs `root_view`]

### A3. The per-frame descriptor ring and heap facts (partly NEW)

- The highest title view slot they have seen is about 720,000. A frame asks for
  up to 16,000 tables, and in big scenes 27,000 to 35,000. Their dynamic
  per-draw slot pool needed 2^18 entries, up to 4× that where the heap allows,
  on a host heap capped at 1,000,000 by NVIDIA. Exhausting it silently dropped
  draws. Completed submissions also kept their dynamic slots pinned for 16
  submissions; releasing them at GPU completion fixed it. We already know about
  the 1,245,184-slot request and the clamp. New: the in-use high-water mark and
  the churn rate. [1:descriptor/host.rs, bug-journal.md]
- They give **samplers a 16-byte descriptor size** (the RDNA2 S#) and views 32
  bytes (T#/V#). Translated shaders compute sampler table offsets in 16-byte
  units, the console stride baked into ISA. VIspot reports 32 for every heap
  type ([memory-and-descriptors.md](memory-and-descriptors.md)). **Verify** how
  our translator converts sampler-table byte offsets to indices. [1:descriptor.rs,
  victory-shader emit/mod.rs]
- They also re-scan heap records between submissions, every 4 ms, not only at
  submit. That is a performance choice. [1:f6db479]

---

## B. BCPack (NEW: we have only zero-fill today)

### B1. Request options (corrects our "selector" naming)

DirectStorage request option bits:

- bit 0: zlib (RFC 1950)
- **bits 1-4: the BC format number** to unpack; 0 means no BCPack
- bits 5-20: a further transform such as swizzle (unsupported)
- bit 21: page-list destination
- bit 22: memory source
- bit 23: physical-page source

So **our selectors 1, 5 and 7 are BC1, BC5 and BC7**, and `0x20000a` is
page-destination with BC5. When zlib and BCPack are both set, **zlib runs
first**: it inflates into a buffer of `intermediate_size`, and BCPack decodes
the result. BC2 is unsupported because no title data uses it. Supported BC
numbers are 1 and 3 to 7. [1:dstorage.rs, bcpack.rs]

A page-list destination names 64 KiB page numbers. The low 16 bits of
`page_offset` give the start within the first page. If the title changes the
page list during the write, they rewrite the data to the new pages, up to
three times, and warn. [1:dstorage.rs `into_destination`]

### B2. Stream structure

- **No header and no size field.** The destination length fixes the block
  count: 8-byte blocks for BC1 and BC4, 16-byte blocks for the rest. Trailing
  input is ignored. A stream that runs short is an error.
- The stream interleaves **12 lanes** (BC1, BC3, BC4, BC5) or **16 lanes**
  (BC6H, BC7). Each lane is an independent rANS decoder that produces symbols
  of a fixed alphabet width. Lane *j* carries a fixed field of the per-block
  record. BC1 and BC4 produce **one symbol per lane per block**; BC3, BC5,
  BC6H and BC7 produce **two**. The block's record is the concatenation of all
  lanes' symbols for that block. Each lane's alphabet width (3 to 7 bits) is
  the bit width of the field it carries, so it follows from the record layout
  in B4.
- **Input scheduling.** The decoder runs in rounds. In each round the lanes
  step in index order, and **the lanes together take at most 8 input bytes per
  round**. A lane that needs a byte takes the next byte of the single input
  stream while the round's budget lasts; a lane that misses out stalls until
  the next round. A lane that has already delivered its symbol for the current
  block position also waits. The position advances only when every lane has
  delivered. The encoder interleaves bytes in exactly this order. Byte order
  therefore follows the decoders' demand, not fixed chunks. A stream is corrupt
  when several rounds pass with no byte taken and no symbol produced.

### B3. Entropy coding (rANS)

This matches Microsoft's MIT-licensed `silicon-rans` Verilog sample. See B6.

- Each lane is a sequence of **fragments**. A fragment is a header byte, a
  length of 1 or 2 bytes, then the rANS payload.
- **Header byte.**
  - Low 4 bits pick one of 16 distribution shapes.
  - Bit 4 resets the rANS state to 0 when the fragment ends.
  - Bit 5 selects a 2-byte ("long") length.
  - The top 2 bits narrow the alphabet for this fragment by that many bits.
  - The model index is 16 × (lane width − narrowing) + shape. Lane width here
    means symbol bits minus 1. This gives 128 models.
- **Length.** A short length is the byte plus 1. A long length is the 16-bit
  little-endian value plus 257. It counts payload bytes.
- **State and renormalisation.** The state is 32 bits. While it is below
  2^24, each step pulls one payload byte (`x = x·256 + byte`). A symbol
  decodes only while the state is **strictly above** 2^24. The fragment ends
  when the payload is used up and the state is no longer above 2^24.
  Decoding then returns to the header phase and resets the state if bit 4 was
  set. A lane that finished early parks at exactly 2^24.
- **Probability model.** Precision is 16 bits: the low 16 bits of the state
  select a slot in 0 to 65535. Each model's frequencies are
  **log-bucketed**:
  - Bucket 0 holds symbol 0 and owns slots 1 to f0−1. Slot 0 is never used,
    so the effective frequency is f0−1 and the in-bucket offset is slot−1.
  - Bucket *b* > 0 holds the 2^(b−1) symbols from 2^(b−1) to 2^b−1, each with
    the same frequency f_b, laid out consecutively.
  - A model with group *g* has *g*+2 buckets, and its buckets tile exactly
    65536.
  - Decode: find the bucket by slot, then symbol = first symbol of the bucket
    + offset ÷ f_b. New state = (state ≫ 16) · f + remainder.
- They decode one lane step at a time, at 30 to 60 MB/s for BC1 and 15 to
  20 MB/s for BC7 on one core. Decoding the lanes apart after splitting the
  input is a noted optimisation.

### B4. Rebuilding BC blocks

- **References.** Each record starts with two references: one for endpoints
  and one for indices. BC1 and BC4 use one 8-bit symbol each. The paired
  formats send two 4-bit symbols bit-interleaved, the first on even bits.
  - The index reference is used directly.
  - The endpoint reference is the index reference plus a zigzag-coded delta.
  - A reference value of 0 means an all-zero block.
  - A value *r* ≤ *i* names block *i*−*r* from a **ring of the last 256
    decoded blocks**.
  - A value *r* > *i* names entry *r*−*i*−1 of a **per-format 255-entry
    dictionary**. The dictionary acts as virtual blocks before the stream's
    first block.
- **BC1, BC3, BC4 and BC5 ("plain").**
  - Endpoints are zigzag residuals, added **modulo the field width**
    (5/6/5 colour, 8-bit alpha or BC4) to the referenced block's endpoints.
  - Indices are residuals added modulo the index width to the referenced
    block's indices.
  - **2-bit indices** come one symbol per 2×2 quad. A 256-entry rank table
    maps the symbol to four 2-bit values.
  - **3-bit indices** come one symbol per two horizontally adjacent pixels. A
    64-entry rank table maps the symbol to two 3-bit values.
  - Indices are kept as **ordinals along the endpoint line** and mapped to
    hardware codes only at packing, using the public BC1 and BC4 code order
    where the second endpoint has code 1.
  - BC4 endpoints are stored with their top bit flipped (biased by 128).
  - BC3 is a BC4-style alpha half followed by a BC1-style colour half. In BC3
    each colour lane carries one channel's two endpoints together. BC5 is two
    BC4 halves.
- **BC7.**
  - A 9-bit control symbol (4 bits plus 5 bits from two lanes) indexes a
    **512-entry control-word table**. The 16-bit control word gives the mode
    (bits 0-2), rotation (bits 3-4, valid only in modes 4 and 5), the
    index-selection bit (bit 5, mode 4), the subset count (bits 6-7) and the
    partition (bits 8-13). Control word 0 is invalid.
  - Endpoints are kept **left-aligned to 16 bits**. Residuals are zigzag
    values added in that domain at the mode's channel precision. In p-bit
    modes the p-bit travels as an extra low bit of red, so red's precision is
    one higher. Rotation swaps alpha's precision with the rotated channel's.
  - When the reference block has fewer subsets, the missing rows use its first
    row.
  - Indices are 4-bit zigzag residuals, packed two to a byte as
    even-bit/odd-bit nibbles. They are added left-aligned to 16 bits, so a
    reference with a different index width rescales correctly.
  - Packing follows the public BC7 layout and anchor tables.
  - Bug fixed upstream: applying rotation in modes other than 4 and 5
    corrupted channels or overflowed a shift. [3/1:6726920]
- **BC6H.**
  - The mode symbol plus 1 gives an internal mode from 1 to 14. Modes 1 to 10
    have two subsets with 3-bit indices; modes 11 to 14 have one subset with
    4-bit indices.
  - Endpoints are zigzag residuals left-aligned to 16 bits. Endpoint 0 uses
    the base precision and the others their per-channel delta precision; the
    sum is masked after adding the reference.
  - Packing follows the public BC6H bit layouts, with one console quirk:
    **modes 13 and 14 write the high base bits in ascending order**, which is
    what the console's packer does, not the reversed order of the public
    description.

### B5. Test methodology

These are their methods; use them for a clean-room build.

1. **Synthetic tables**: uniform models, identity ranks, one BC7 control code
   and empty dictionaries. With these, the codec and packer can be unit-tested
   without any proprietary table. Build a small rANS *encoder* in the test
   that emits single-fragment lanes and interleaves them by simulating the
   scheduler. Round-trip random records for every lane layout, with short and
   long (over 256 bytes) fragments.
2. **Exact-model tests**: compare a fast bucket lookup with a linear scan for
   every slot of every model. Compare the optimised decode step with a naive
   one for every model and slot at assorted states.
3. **Packer tests**: hand-built BC4 blocks with and without references, one
   BC7 mode-6 block, and BC7 rotation in modes 4 and 5. Malformed input
   (truncated, headers claiming too many bytes, a destination that is not a
   whole number of blocks, more blocks than coded) must return errors. Random
   noise must never panic. Note that the format has no redundancy, so many
   corrupt streams decode silently to garbage.
4. **Reference pairs kept outside the repo**: an environment variable points to
   the table file and a folder of packed chunks with expected output, named
   `<name>.bc<n>` and `<name>.out`. For VIspot: capture the 126 request
   payloads from `ttdb_graphics.ttpf` to `.cache/` (they are small). Validate
   decoded BC blocks visually and structurally (valid BC7 modes, sane
   endpoints), then compare with the texture upload path.

### B6. Table provenance and legality

- They ship a 77,982-byte table file. It holds 128 × 9 u16 model frequencies,
  the five rank tables, 512 BC7 control words and 255 dictionary entries for
  each of six formats. Their asset policy says the tables "cannot be derived",
  ships them as the only exception to the GPL, and names no source. An open
  upstream issue asks for their provenance and gets no answer. [2:issue 2753,
  asset-policy.md]
- **rANS models.** The issue says XCL's maintainer confirmed that the **128
  rANS models match Microsoft's MIT-licensed `microsoft/silicon-rans`**
  (`mdu_minirans.v`, a reference Verilog hardware rANS decoder). Its README
  describes the same fragment header: a 2- or 3-byte header, a reset bit, 4
  bits for 16 pre-baked distributions, 2 narrowing bits and an 8- or 16-bit
  length. The model tables can therefore be **derived cleanly from an MIT
  source** with attribution. [5]
- **Unknown provenance**: the index rank tables, the BC7 control-word table
  and the per-format dictionaries. None of them appears in the game binaries;
  the shipped DLLs and the exe contain no BCPack strings (checked read-only).
  They probably come from the console OS decoder or a Microsoft tool.
  **Copying their binary is not clean.** Options:
  - Derive the rank tables empirically: they are permutations, so they can be
    fitted against reference pairs.
  - Derive the control table by enumerating the BC7 modes, partitions and
    rotations the stream uses.
  - Treat the dictionaries as unknown constants and reconstruct only the
    entries the title's streams reference. References past the block index
    show which entries are used, and their values can be solved from known
    decoded output.

  All of these need ground-truth output. Since bulk extraction is forbidden,
  the realistic clean source is limited: pairs produced by a decoder we are
  allowed to run, or a public specification. This is a decision for the
  project owner.

---

## C. Mesh and amplification shaders (partly NEW)

- **Approach**: lift the native NGG ISA to a DXIL mesh shader (`ms_6_6`). There
  is no emulation through compute plus draw. All 8,765 world mesh shaders
  translate in their tree. The pipeline is a mesh pipeline with the title's
  pixel shader and no input layout. [1:emit/mod.rs, README-fxceless.md]
- **FSSM layout** (extends [rdna2-translator.md](rdna2-translator.md) §10,
  where the mesh slots were undecoded):
  - The payload starts with a u64 graphics slot count (6). Then come u64 record
    offsets for LS/HS/ES/GS/VS/PS at `+0x08`…`+0x30`, **mesh at `+0x48`** and
    **compute at `+0x60`**.
  - Record: `+0x14` flags with bit 5 meaning wave32 (otherwise wave64), and
    `+0x4c` LDS bytes, which mesh programs read here.
  - Mesh stage data, at offsets from E = record + `0x54`:
    - `E+0xc8`: outputs in VS form; in each 6-byte entry, bit 7 of the
      parameter byte marks a **per-primitive** output (a `PSG1` row).
    - `E+0x188`: the output count.
    - `E+0x18c`: register words: `SPI_VS_OUT_CONFIG`, `SPI_SHADER_POS_FORMAT`,
      `PA_CL_VS_OUT_CNTL`, `VGT_STRMOUT_CONFIG`, `SPI_SHADER_PGM_RSRC2_GS`,
      `VGT_GS_OUT_PRIM_TYPE`, `VGT_GS_INSTANCE_CNT`, `SPI_SHADER_IDX_FORMAT`.
    - `E+0x448`: u16 thread-group size in lanes, u16 maximum vertices, u16
      maximum primitives, u8 user SGPRs and u8 topology (2 = triangles).
    - Code starts at `E+0x45c`.

  [1:native.rs]
- **NGG semantics**:
  - Thread index = wave index (s3 bits 24-27) × wave size + `v_mbcnt` lane.
  - Group id = v5 of the first lane, already multiplied by the group size.
  - **Lane n exports vertex n** (`exp pos`, `exp param`) and **primitive n**
    (`exp prim`). The primitive dword holds three 9-bit indices at bits 0, 10
    and 20, each with an edge flag above it, and bit 31 = culled.
  - One lane sends `s_sendmsg GS_ALLOC_REQ` with m0 = verts | prims << 12.

  [1:io.rs, lower.rs]
- **Lowering tricks**:
  - DXIL needs a single `SetMeshOutputCounts` that dominates every output
    write. They therefore emit the **declared maxima** up front, and every
    lane first culls every primitive slot it owns (n, n+lanes, …). Without
    that, unwritten primitives became screen-wide triangles.
  - A primitive that references a vertex past the count, or one no lane
    writes, is culled.
  - Limits: 128 lanes, 256 vertices and 256 primitives, triangles only.
  - When outputs exceed D3D12's 32 KiB mesh-output limit, the maxima drop to
    the lane count, since lane n writes only vertex and primitive n. 71
    shaders still exceed it; NVIDIA accepts them and the validator does not.
  - No wave size is declared for mesh. They keep the console lanes and waves,
    with LDS per console wave.
  - Barriers in some blocks are left out.
  - `SV_PrimitiveID` and `SV_CullPrimitive` are never exported.

  [1:lower.rs `mesh_prologue`; 3:issue 283]
- **Vertex fetch** in mesh and vertex programs uses typed-format
  `tbuffer_load_format_*` through descriptors built around a root SRV with
  stride 1 and no record limit. The format is in the instruction, the
  translation converts raw bytes itself, and index, stride and offset are the
  shader's own arithmetic on per-stream headers. [1:emit/mod.rs]
- **Dispatch ABI**:
  - The console numbers groups in x only, so a mesh draw becomes
    `DispatchMesh(x,1,1)`.
  - List methods, at newer-layout slots ([d3d12x-command-list.md](d3d12x-command-list.md)
    numbering, +2 from slot 59 on): **129 = DispatchMesh** (`0x408`) and
    **100 = DispatchMeshX(x, flags, indirect args, payload)** (`0x320`).
    They drop the indirect form.
  - The title issues **mesh draws as one-record ExecuteIndirect calls**:
    3,460 to 3,523 a frame. The signature says stride 12, but records are
    really 32 bytes apart (sometimes 16). Unused tail slots hold all-ones
    garbage, so they clamp records on the GPU and budget each list: mesh
    groups count as 128 threads, with a 65,535-group cap.

  [1:list.rs, draw.rs, indirect.rs]
- **Amplification**: pipeline-stream subobject types are 23 = AS and 24 = MS,
  where the PC uses 24 and 25. This matches our tags `0x17` and `0x18`
  ([pso-stream.md](pso-stream.md)). Nothing in their tree translates an AS;
  no amplification stage seems to be needed for this title. [1:pipeline.rs
  `subobject`]
- **Not handled there either**: merged ES/GS geometry stages, about 195
  programs. [1:README-fxceless.md]

---

## D. Other title gotchas and ABI facts

### D1. ABI divergences from VIspot (HIGH PRIORITY, NEW)

1. **List slot 74 (`0x250`) is a GPU wait, not a write.** The reference maps
   the newer layout as:
   - `0x238` (71) Write32BottomOfPipe `(va, value, flush, flags)`
   - `0x240` (72) Write64BottomOfPipe; flag 1 writes the GPU timestamp and
     flag 2 the system timestamp
   - **`0x248` (73) WaitOnMemory32 `(va, comparison, reference)`**
   - **`0x250` (74) WaitOnMemory64**

   Comparison codes follow D3D12 comparison functions: 1 never, 2 <, 3 ==,
   4 <=, 5 >, 6 !=, **7 >=**, 8 always. Our `(va, 7, value, 1)` is therefore
   "wait until \*va ≥ value". VIspot's `list_write64_bop` instead **writes**
   `value` to `va`. That releases dependent work early and stomps the title's
   progress counter. The reference cuts the list at the wait, holds the
   remainder until memory compares true, and checks at submissions and
   signals. Their shortcuts: an unmapped address or an unknown code counts as
   met, and at a present everything held runs. The title keeps these values in
   a 1.1 GB allocation at `0xd00000000` and has five queues. We do not handle
   slot 73 at all. Slot 75 (`0x258`), unidentified in our map, is
   "pixel-shader depth order", ignored there. [1:list.rs `wait_for`,
   `ValueWait`, `METHODS`/`newer_slot`]
2. **Queue slot 31 (page-mapping batch) range kinds.** Ranges are 12 bytes,
   `{kind, start, count}`:
   - kind **0** maps `count` consecutive pool pages from `start`;
   - kind **1** maps **the single pool page `start` at every one of the
     `count` destination pages** (the title uses "ranges of one constant
     page");
   - kind 2 unmaps;
   - kind 3 leaves the pages as they are.

   The arguments are `(count, batches, pool, poolPageCount, flags)`. VIspot
   treats op 1 as a consecutive map, which would scatter different pool pages
   where the title expects one replicated page, and logs kind 0 and kind 3 as
   unimplemented. It also takes argument 4 as flags. [1:queue.rs
   `PageRange`/`copy_page_mappings`]
3. **Other newer-layout list methods** with no explicit handler in our slot
   table:
   - 62 `CopyMemoryToMemoryX(dst, src, size, flags)`
   - 80 `DispatchX(x, y, z, flags)`: flag **`0x20` = counts are threads, not
     groups**; groups = ceil(threads / size), and the thread count goes to the
     shader. The BVH builder uses it; without it "every ray missed".
   - 85/86 CopyTextureRegionX/CopyResourceX
   - 101 DriverHintX, which returns 0
   - **148 (`0x4a0`) AllocateUpload `(size, alignment) → ptr`**: list-owned
     memory, CPU-written and GPU-read at the same address until reset. The
     BVH builder writes its instance descriptions there and used our
     `E_NOTIMPL` as a pointer.
   - 142 (`0x470`) is ignored there too.
   - 146 enhanced barriers use 16-byte groups `(type, count, barriers*)` and
     40-byte buffer barriers.

   [1:list.rs]
4. **Queue.** On the newer layout, 34 = Signal with top- and bottom-of-pipe
   sync settings, and 23/24 (`0xb8`/`0xc0`) = suspend/resume. The rest matches
   our map (16 Signal, 18 timestamp frequency, 31, 32, 35). [1:queue.rs]
5. **Device.**
   - The creation parameters start with interface version `0x00020004`.
   - Creation as the `ID3D12Device11`-level IID selects the **newer** list
     and queue layouts, with two extra methods each.
   - The device object is `{vtable, u32 bits, u32 refs, u64
     nullConstantBufferVA, u32[16] flags}`. A **non-zero byte at `+0x18`
     makes the title call methods it would otherwise inline.** Check whether
     the title inlines descriptor writes when this is zero; that is our open
     question about raw T#/V#/S# words.

   [1:device.rs, object.rs]

### D2. Faces network carried as integers

The facial animation network is the `compute_graph_ops:*` programs, about
2,650 dispatches a frame, with output extracted by
`ped_standard_head_cs:CS_BlendshapeTranslationsHSSGraphOutputExtract`
(`970c4fbb3b017c0e`). It moves tensors with `buffer_load_format_d16_x/xyzw`
and `buffer_store_format_d16_xyzw` (616, 99 and 441 uses; *all* d16 typed
buffer uses in the pack). The views are `R16G16B16A16_UINT` and `R16_UINT`,
524 and 13 views onto a 24 MB arena, holding halves *and* 16-bit integer
indices. Lowering them as float load plus f32→f16 gave zeros on NVIDIA, so no
mouth moved.

Fix: through an integer view, move each channel's **raw 16 bits** (u32
load/store, pack/unpack). A plain `buffer_load_format_x` whose results are used
**only** as halves (`v_cvt_f32_f16`, or a `v_fma_mix*` source with `op_sel_hi`)
also takes the integer path. That covers 77 programs: 65 network programs plus
the head program and 11 lighting and water programs. A float round trip loses
NaN patterns. Our translator must convert d16 typed buffer accesses
**according to the view's format**, not assume floats. [3:PR 927 d4b786f; 1:77e13a9]

### D3. Water light on 32-lane GPUs

`water_shading:CS_TransmissionVolumetrics_Tiled` (`5dc3b25986622949`) and
`_Tiled_LocalLights` (`6f225b641c5b0708`) are wave64 programs. On 32-lane
hosts they translate only in the "wave-wide" emulated form, which leaves
whole tiles of open water dark and costs about 15 ms. The reference leaves
them out by default. On NVIDIA we can emulate wave64 in the same way.
`VK_EXT_subgroup_size_control` on AMD avoids it. Wave64 versus wave32 is FSSM
record flag bit 5. [1:35c1560]

### D4. Intro video frame order

Bink writes CPU-linear R8 single-level plane textures in a ring of 3. Frames
showed out of order when uploads were decided at record time, or detected only
every 8th frame through alias views. See A2. [1:77e13a9, texture.rs]

### D5. The 30 fps frame interval is the title's own setting

The 33,333 µs interval comes from the graphics settings' frame rate of 30, at
settings `+0x210`. Relevant functions:

- `+0x1e0fb30` and `+0x22434a0` turn the rate into a frame time;
- `+0x247ab10` picks the interval from it and the display's 60/120 Hz;
- `+0x120530` is the title's own QueryPerformanceCounter limiter;
- `+0x2241fd0` is a third read of the rate, used by the timer update at
  `+0x2226040` as the minimum timestep.

They patch the setting's loads to an immediate value after verifying the
original bytes. Patching only the clock made game time run at 2× wall time,
because five of seven timers step at 1/rate. VIspot's 60 fps goal needs all
three reads changed. [1:bacb402, 45f6250, frame_rate.rs, frame.rs]

**Frame events.** Origin, vblank and flip each fire once per tick, and two
waits for the same kind never end on the same tick. The title polls origin
with "token on timeout" and paces by a blocking wait for flip. [1:frame.rs]

### D6. XboxBvhBuilder and ray tracing

See [3/1:docs/fork-ray-tracing.md].

- **No DXR.** Traversal is ordinary compute code with a per-thread
  shared-memory stack and raw 40-bit address loads. Only
  `image_bvh_intersect_ray` and `image_bvh64_intersect_ray` are hardware.
  They emulate them in shader code: four slab tests plus a sorting network for
  box nodes, nearest hit first, and a watertight ray/triangle test returning
  t numerator, denominator and barycentric numerators.
- **Node formats**: 64-byte box nodes with four children and fp16 bounds,
  128-byte fp32 box nodes, triangle nodes and instance nodes.
- **Header** (64 bytes): version 6 in the low half of dword 0, with flags in
  the high half (`0x8000` bottom level, `0x4` compacted, `0x2` rehydrated,
  `0x100` still packed). Dword 1 is the size in 64-byte nodes, dword 3 the
  element count, dwords 4-9 the bounds, dword 10 the box-node offset, dword 12
  the root pointer, dword 13 the element offset and dword 14 the parent-table
  offset.
- **Instances** are 128 bytes: a 3×4 matrix, id/mask, flags, the root pointer
  (bit 30 = static) and the BLAS address in 256-byte units.
- Static BVHs ship **dehydrated** and are unpacked once in place by
  DecompressHeader, Box16/Box32Rehydration and LeafRehydration (about 3,000 in
  the opening).
- All 52 builder programs pass buffer addresses in a **spilled user-data
  table**. They need root UAVs, byte and 16-bit buffer access, and a
  64 KiB-granular directory from title VA to the host copy.
- **Hazard**: a partly working builder wrote garbage bounds into title memory
  and crashed the title. Run the builder only when *all* its pipelines exist.
- **Open bug**: the title reads a structure's compacted size one or two frames
  after asking, without checking it arrived. Late submissions made it copy
  over neighbours.
- 59 of 64 trace programs translate. The tested ray/node cases are bit-exact
  against a CPU reference.

### D7. Memory compares on the card (performance, copy model only)

They keep VRAM copies of title buffers. Detecting what shaders wrote uses GPU
hash passes (64 threads per piece) plus AVX2 compares on six threads. That
took a frame from 11 to about 22 fps. This applies to VIspot only if we migrate
aliased buffers to VRAM. One warning: a hash or compare pass over memory
shared with the CPU removed the device in another tree. [1:findings.md, README]

### D8. Shader-correctness fixes worth checking in vispot-rdna2

- `v_cmp_lg` is *ordered* (olt or ogt).
- max and min order −0 below +0.
- Normalised buffer formats convert to the *nearest* float; theirs was one
  step off.
- DXIL `Log` is base 2, used for cube gradients.
- Pixel quad reads through wave ops break when helper lanes do not
  participate (AMD).
- Indirect dispatches were cut at 65,535 groups, which gave blocky patches.
- Preserve the console's **early depth test** in pixel programs.
- A rare bad NaN spread through blur and the upscaler into black blobs; it is
  scrubbed where written.
- A wave32 translation of `CS_AlphTransmissionPrefilterMip` pruned
  per-instruction lane guards at joins, zeroed the transmission buffer and
  turned transmissive and eye shaders into black squares.

[1:findings.md, 9a6c829, 51f1627, bf84134, bug-journal.md, 77e13a9]

### D9. Misc

- `CopyPageMappings` on desktop D3D12 into heaps opened from addresses
  **removes the device**. Never tile-map into imported heaps.
  `OpenExistingHeapFromAddress1` takes any committed part of an allocation.
  While the heap stands, the title cannot `VirtualFree`, `VirtualProtect` or
  unmap pages in it. They therefore open the heap on *their own second view*
  of the section, which leaves the title's views free. That suggests a fix for
  our remap risk. [1:inplace.rs, port.rs]
- Ocean height and displacement maps are compute-written textures that the
  title's **physics samples on the CPU**. Without readback to title memory,
  boats sink. Aliased buffers would cover this, but separate images need a
  readback. [1:findings.md, 23925a4]
- Command signature type 105 (stride 12) is a single-pass dispatch. Signatures
  hold one argument each: draw 16, indexed 20, dispatch 12, mesh 12.
  [1:list.rs]

---

## E. XMA audio (NEW outline)

- **Routing.** `AcpHal.dll` exposes SHAPE XMA contexts, and the title uses only
  XMA contexts there. Its other units (SRC, EQ, filter, mix) are not
  emulated. `xapu.dll` is a separate **Opus** packet decoder that returns
  float PCM; results are dequeued one per command, in command order.
  [1:audio.rs, apu.rs]
- **Context**: 16 dwords (64 bytes) in the shared array. Fields:
  - dword 0: input-0 size in packets (bits 0-11), loop count (12-19; 255 =
    forever), valid inputs (20-21), output size in 256-byte blocks (22-26) and
    the hardware write block (27-31);
  - dword 1: input-1 size (0-11), loop subframe fields, start skip (24-26),
    sample rate (27-28: 24, 32, 44.1 or 48 kHz), stereo (29) and output
    writable (31);
  - dword 2: read position in bits (0-25) and error status;
  - dwords 3 and 4: loop start and end in bits;
  - dwords 5 and 6: input addresses; dword 7: output address; dword 8: overlap
    buffer; dword 9: the read block.

  This is the classic XMA context layout. Commands 5/6 enable one or many
  contexts, 7/8 disable them, and 18 advances the read block. The title reads
  back only the write block, the writable bit and the read block. Output is
  16-bit PCM in 256-byte blocks.
- **Bitstream.** 2,048-byte packets. A 32-bit MSB-first header holds the
  number of frames starting in the packet (6 bits), the bit offset of the first
  new frame (15), metadata (3) and the packets of other streams to skip (8).
  Frames are WMA Pro frames of 512 samples per channel, at most 2 channels,
  with subframes of 512 down to 128 and no LFE. Each frame starts with a 15-bit
  length and ends with a "more frames" bit.
- **Decoder.** It follows FFmpeg's `wmaprodec.c` (LGPL-2.1+), and its Huffman
  and level tables come from FFmpeg's `wmaprodata.h`. For VIspot, **FFmpeg
  linked as LGPL** or an independent reimplementation from the public WMA Pro
  description is clean. Do not take VIctory's GPL port. Each context decodes
  from a cold state, and the overlap buffer is ignored, so seams between
  chained contexts may be audible.

---

## Sources

Reference HEADs read on 2026-11-27, with depth-1 clones and full history for
[1]:

- **[1]** `trustno1-coder/VIctory-NVIDIA` @ `d12eb1b23da4`. Its tree is
  foxhound's plus its own work. Paths:
  - `crates/victory-gpu/src/{queue.rs, list.rs, draw.rs, indirect.rs,
    texture.rs, descriptor.rs, descriptor/host.rs, device.rs, object.rs,
    port.rs, inplace.rs, frame.rs, compose.rs, streamline.rs,
    host/card_steps.rs, host.rs, pipeline.rs}`
  - `crates/victory-shader/src/{native.rs, io.rs, emit/mod.rs, emit/lower.rs}`
  - `crates/victory-formats/src/{bcpack.rs, xma.rs, xma/tables.rs}`
  - `crates/victory-hle/src/modules/{dstorage.rs, audio.rs, apu.rs}`
  - `crates/victory-loader/src/frame_rate.rs`
  - `docs/{findings.md, bug-journal.md, dlss.md, fork-ray-tracing.md,
    asset-policy.md, README-fxceless.md}`
  - Commits: `1d0fa87`, `35c1560`, `77e13a9`, `bacb402`, `45f6250`,
    `91df493`, `ee3fb52`, `3bab23c`, `13dca45`, `d2a8f03`, `f6db479`,
    `ca1d519`, `c96525d`, `7997a20`, `45e90f4`, `23925a4`, `9a6c829`,
    `51f1627`, `bf84134`, `6726920`.
- **[2]** `Marvisak/VIctory` @ `63bcca43c6a0`: the same `bcpack-tables.bin`
  (identical MD5 in all four repos) and an older `bcpack.rs`; issue #2753 on
  table provenance (open).
- **[3]** `fxceless/victory-fork` @ `3e573d2556ad`. Its `bcpack.rs`,
  `queue.rs` and `fork-ray-tracing.md` are identical to [1]. Pull requests:
  - #1189 (head `bcf984f`, open): Series S FidelityFX stand-in; no longer
    carries the plane blend.
  - #1081 (head `7f27af9`, open): two-plane compose and the static-sampler
    regression.
  - #927 (head `d4b786f`, open): d16 halves and the face network.
  - #1216: constant-buffer slot marks.
  - Issues #283 (mesh output size) and #93.
- **[4]** `readmet3xt-lab/foxhound` @ `9f8838b10960`: the base of [1]; README
  switches (`VICTORY_PRELUDE_UPLOADS`, `VICTORY_SHOW_NEW_LATER`,
  `VICTORY_FRAME_INTERVAL_MS`).
- **[5]** `microsoft/silicon-rans` @ `2f6827d8a4e6` (MIT): `README.md` and
  `mdu_minirans.v`, the hardware rANS fragment format. Checked only for
  license and README facts.

Nothing was copied from these repositories. The clones were removed after
reading.
