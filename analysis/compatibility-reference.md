# Reference Loader family: clean-room reference notes

Project and fork names are aliases. Source paths and configuration variable
prefixes that contained those names also use aliases.

These notes come from reading four GPL-3.0 Windows compatibility layers that
already run this title. They contain facts only: formats, ABI, slot numbers,
magic values and the root causes of bugs. No code, data table or binary was
copied. Each `[n]` points to the Sources section.

**Build match.** The references target the title's Xbox Series build v1.0.2.1,
which they also call "April 2026". Their image offsets agree with ours:
`title+0xf2c470` is our `FUN_140f2c470`, and the 33,333 µs frame interval is the
same. So the offsets below probably apply to our dump, but each one should be
checked in REA before we rely on it.

**Architecture difference.** Reference Loader is a full HLE loader on Windows with a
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
  unconfirmed; `REFERENCE_PLANE_ALPHA=straight` is their A/B switch. A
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
   API. [1:texture.rs in reference-formats, list.rs]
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
  reference-shader emit/mod.rs]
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
- **rANS models.** The issue says D3D12 reference loader's maintainer confirmed that the **128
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
  pixel shader and no input layout. [1:emit/mod.rs, README-Water-fix author.md]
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
  programs. [1:README-Water-fix author.md]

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
  description is clean. Do not take Reference Loader's GPL port. Each context decodes
  from a cold state, and the overlap buffer is ignored, so seams between
  chained contexts may be audible.

---

## F. VRAM and memory on NVIDIA (NVIDIA fork)

Read at `829188e96` (2026-11-29). Pointers are `[6:file, commit]`. Unless a
line says otherwise, paths are under `crates/reference-gpu/src/` and line
numbers are of `829188e`. Their host is Windows D3D12 (WDDM). Only the
`docs/linux-proton.md` runs use Wine/vkd3d-proton.

### F1. Texture storage: one host copy per title texture, cut from pooled blocks

- **Title GPU memory is host memory.** Heaps and resources are plain process
  memory, and a resource's GPU address is its CPU address. Every texture gets
  a separate **host copy** (a D3D12 texture on the card). Buffers get a host
  copy only when a draw reads them. They do not alias title memory into one
  big GPU heap for textures. [6:resource.rs header, docs/architecture.md]
- **Each texture lives three times, not twice.** It lives in title memory,
  as the host texture, and as a **staging buffer** in system memory the size
  of the texture. The staging buffer is kept after the upload so that an
  unchanged texture is not uploaded again. One run held 2,246 of them
  (2.1 GB), and run "crash-1" held 5.2 GB of staging blocks. Since then they
  are let go after 2 to 10 s idle on a PC with 32 GB or less (300 s above
  that). The audit proposes dropping a staging buffer right after a clean
  upload, because the digest that says "unchanged" is kept apart from the
  bytes. A change detiles and uploads the whole texture, not only the pages
  written. [6:texture.rs:745 `let_go_idle`, pool.rs:35, host.rs:386-399,
  docs/unified-memory-audit.md §5.3]
- **When host copies are made: lazily, on first use, through a paced
  queue.** A texture the title placed without a resource object (its
  streamed and interface textures) gets a resource "the first time a draw
  reads one". The host copy is made when a slot is viewed or a draw needs
  it. A per-frame texture pass works through the waiting slots under a time
  cap: 16 to 32 ms a pass in the launchers, `REFERENCE_TEXTURE_STAGE_MS`. At
  world entry about 24,000 were queued. Small unordered-access textures
  (1 MiB or less) are made as soon as their view is written.
  [6:resource.rs:4631 `PLACED_TEXTURES`, `made_with_view` :1806, pool.rs
  header, 231a865]
- **Dedupe key.** A placed texture is keyed by **(address, description)**,
  and the description leaves out two filler words (1 and 13), which hold
  stack garbage. Before that change, two views of one texture that differed
  only in the filler each got a resource and a host copy, "on a card that
  fills at world entry". Different shapes or formats at one address still
  get separate copies. [6:resource.rs:4799 `texture_at`]
- **Views in another format over a texture the host writes** get no shared
  image. A second texture is made and kept current by an "alias copy" of
  every level on each use. The case was R9G9B9E5 views over R32_UINT
  compute targets (sky, light probes, bounce light), which were black before
  the copy was added. A view placed partway into a target (a level, a
  layer, an atlas corner) is not handled: it is logged as reading stale
  memory. [6:resource.rs:1597-1720 `alias_of`, texture.rs:362 `alias`, fork
  PR #1336]
- **Pooled placement.** Textures the title fills are placed into **64 MiB
  D3D12 heaps** ("blocks"). Pieces larger than half a block get their own
  allocation. A separate allocation cost about 310 µs on one thread,
  against 6 µs for a placed piece. Without the pool, the world spent about
  40 s without textures. A freed piece is reused only after 2 s. Up to 64
  empty blocks (4 GiB) are kept while the card is under 85 % of its budget,
  2 otherwise. Small textures with 4 KiB alignment get **blocks of their
  own** (f590af8). Mixing them into 64 KiB-aligned blocks made walls black
  on an RTX 4070 Ti SUPER, because the card maps a block's memory in pages
  of one size or the other. Pieces are cut from the fullest block with room
  (5b6d24c). [6:pool.rs:1-60, f590af8, 5b6d24c, 674be5e]
- **Transient targets are aliased by physical page** (`alias_rt.rs`,
  6ba7fa8, on by default since 2026-11-28). The console fits all transient
  render-graph targets in one **710 MiB** physical-page pool and aliases
  passes onto the same 64 KiB pages. One committed resource per virtual
  address inflated that to **1.5 to 3.1 GiB** of VRAM. Now a target whose
  title memory is physical pages (pools under 2 GiB) is a **reserved
  resource**. Its tiles map 1:1 onto lazily made 16 MiB Tier-2 heaps, keyed
  by the title's (section, page index), and aliasing barriers are issued on
  write hand-offs. Ownership of each physical page is tracked for those
  barriers (bf8a6d6). This applies only to textures the title does not
  fill. [6:alias_rt.rs:1-15, 6ba7fa8, bf8a6d6]
- **Levels on demand (tiled/reserved).** Streamed 2D textures of 1 MiB or
  more whose levels are not all mapped become reserved resources, and only
  the levels the title holds get tiles. Their own estimate is "2.2 to
  3.0 GB of 4.3 to 5.5 GB of host copies" in unmapped levels. A defect sent
  these textures to the pool first, so the feature never ran until 28724d5
  fixed it. 3666c16 made it automatic at DXGI budgets of 8 GiB or less, and
  the same day `Reference Loader play` turned it **off again because foliage
  flickered**. The PowerShell launcher still sets `auto`. Tiles are never
  taken back while the copy lives. [6:tiles.rs:10-14, 79 `wanted`,
  resource.rs:1880-1915, 28724d5, 3666c16, apps/reference/src/play.rs:91]

### F2. Budget, residency and eviction

- **The budget comes from DXGI.** They call
  `QueryVideoMemoryInfo(LOCAL / NON_LOCAL)` about once a second (`room()`
  caches the answer for 0.1 s). `REFERENCE_VRAM_BUDGET_MB` (at least 2048)
  caps the budget used. The texture line, buffer card copies and the target
  reserve are all derived from it. [6:host.rs:1234 `vram_budget_cap`,
  15445, resource.rs:2503 `room_lately`, pool.rs:49]
- **The core mechanism is an admission gate, not residency.** A new host
  copy of a texture is admitted only while:
  1. it is under a floor of min(2 GiB, budget/4), or
  2. (process VRAM in use − free space in texture blocks + reserve for
     buffer card copies + reserve for render targets) is under the **line**.

  The line is the budget minus max(768 MiB, budget/20), but never under
  90 %. The launchers override it to **86 %** (80 % with frame generation,
  74 % at 3x or more). 256 MiB inside the line is kept for "first uploads",
  slots that draw black until they have a copy (faces, a phone screen).
  Those may go over the line by 128 MiB, but never past 80 % for texture
  copies or past the whole-card budget. [6:resource.rs:2050 `room`,
  2561 `room_line`, 2588 `line_for`, 2160 `room_for_first_upload`,
  scripts/play-NVIDIA base.ps1:200-231]
- **Guards added for the "free space is not room" trap.** `REFERENCE_ROOM_REAL`
  (de2d4ba, on) refuses when process use is within 256 MiB of the budget,
  even if free holes in blocks make the credited sum look small. a38716d
  (issue #1496: 17,043 MiB used against a 14,767 MiB budget, 71,820 uploads
  allowed and 0 refused) admits an over-budget upload only into a free range
  that exists in a block now, so that no new 64 MiB block is made past the
  budget. e29da09 stops a refused request from spending the per-window
  allowance, which starved smaller faces. [6:de2d4ba, a38716d, e29da09]
- **Render-target reserve.** Render targets are made with no room test, so
  the texture queue keeps room for targets that do not exist yet. Measured:
  652 MB before the world, 2,255 to 2,352 MB just after its first frame, and
  2,800 to 3,100 MB two minutes later. At the first world frame of run 193
  the texture queue had already put 7.3 GB of textures on the card (2.3 GB
  freed within 13 s). The card stood at 99 to 100.5 % of budget and buffer
  card copies were refused for good. The reserve used to be a flat 3 GiB
  (2.5 GiB at 8 GiB or less). Now it is 1.5 times the peak the targets have
  held (between 256 MiB and the setting), and it is released once the
  targets stop growing for 20 s. A flat reserve on an 8 GB 4060 Laptop
  (Series S targets of 390 MB) left 2,675 MB unused while faces stayed
  black. [6:resource.rs:2333-2440 `targets_room_kept`, 05a269d, c9c5354,
  3666c16, docs/windows-memory.md]
- **What happens to a refused texture.** It waits in the queue, and its
  slot shows a **neutral (0.5, 0.5, 0.5, 0.5) stand-in** rather than zeros
  (zeros look green under YCoCg/BC5 and black under alpha). It is uploaded
  when room appears. The game does not die from this: the result is late or
  missing textures. [6:c9c5354, 5b6d24c, docs/troubleshooting.md "Black
  areas ... on an 8 GB card"]
- **Eviction is by the layer's own reference counts, not D3D12 `Evict`.**
  - *Idle sweep* (`let_go_idle`, before each submission): a host copy of a
    title-filled texture goes once no unreset list and no descriptor slot
    holds it and it has been idle for the set time and 4 frames. It is made
    again from title memory on the next use. Before this, placed copies were
    never released: 18,639 copies (2.5 GB) after nine minutes. Copies whose
    first page the title **unmapped** (streamed out) go first, after 6 s,
    whatever the card's use. The relaxed rule with no pressure is 10
    minutes. 3246d25 fixed host-RAM pressure short-circuiting VRAM eviction:
    when both are pressured, the card rule wins. [6:resource.rs:2900-3020,
    3648, 5b6d24c, 91cd117, 3246d25]
  - *Slot eviction* (`REFERENCE_SLOT_EVICT=1`, on in both launchers): above
    **85 %** of budget it lets go of idle copies that only table slots show.
    It works down to 75 %, at most 256 MiB a pass, oldest first. Over budget,
    a copy counts as idle after 3 s, otherwise after 4 to 15 s. Slots go back
    to waiting first. A copy any list holds is never taken. A copy that came
    back is protected for a while. Eviction by "sampled lately" marks
    (739f833) was turned **off** because evicted foliage flickered.
    [6:resource.rs:3355-3470, 739f833, 0b6f6a5, play.rs:129-132]
  - *Soft budget* `REFERENCE_TEXTURE_SOFT_MB` (off): sweeps copies idle 5 s
    down to a byte target and never refuses. The hard
    `REFERENCE_TEXTURE_BUDGET_MB=5000` refused copies and turned a café black
    while idle copies stayed. [6:resource.rs:2868-2898, 409d3a7]
- **D3D12 residency is barely used.** The audit found no `Evict`, no
  `SetVideoMemoryReservation`, and `SetResidencyPriority` only behind an
  opt-in switch. New heaps are made not resident and then waited on with
  `MakeResident` plus a tiny copy-queue fence. `MakeResident` alone
  returned before the GPU mapping was live and lost runs n08 and n11.
  `REFERENCE_RESIDENT_LATER` (af3adb3, off) uses `EnqueueMakeResident`.
  `REFERENCE_RESIDENCY_HIGH` (49dd441, off) gives buffers, targets, depth and
  UAVs maximum priority so plain textures demote first. It is off because
  runs fell into frames 40 % slower after 167 to 240 s. [6:host.rs:300-600,
  docs/unified-memory-audit.md §5.4, af3adb3, 49dd441]
- **When VRAM is exhausted anyway.** On Windows the OS demotes card memory
  into system memory. That "ended runs 20 and 24" and is why the gate
  exists. NVIDIA's Linux driver **does not demote the way Windows does**, so
  a budget above what is actually free on the card is worse under Proton.
  An RTX 4090 ran longer with `REFERENCE_VRAM_BUDGET_MB=12000`, and 19,000
  held once the raw-access-chains fault was off. On a 4 GB RTX 3050 Laptop
  (24 GB RAM), use ran 500 MB over the DXGI budget (3,516 of 3,015 MB) with
  about 19,500 slots waiting. That run was slow (2.3 fps) and washed out,
  but it did not crash. [6:resource.rs:2047, docs/linux-proton.md:288-301,
  docs/windows-memory.md "On a 4 GB card"]

### F3. Stated and measured minimums, and host RAM

- **Requirement:** Windows 10/11, **32 GB RAM or more**, an SSD and an RTX
  20 or newer (mesh shaders and SM 6.6). The main test PC has 64 GB and an
  RTX 5070 12 GB. [6:README.md:95, 466, 502]
- **The title alone needs about 13.5 GB.** "The title's own pages are the
  console's 13.5 GB before the layer adds a byte", so "16 GB of RAM is not
  in reach" by the audit's measures. Measured commit: 30 to 46 GB on big
  PCs. A 420 s Series X run had 36 GB private, 12.8 GB of host textures and
  10.9 GB of pool blocks. Reclaiming unmapped textures under host pressure
  (91cd117) brought that to 30.8, 6.3 and 6.1 GB.
  [6:docs/unified-memory-audit.md §0, §6, 91cd117]
- **Low-spec runs on record:**
  - *8 GB 3060 Ti, 32 GB, no pagefile:* died at the first scene load on the
    Windows commit limit (event 2004), with only 1.4 GB of local VRAM used.
    With a 2 GB pagefile it reached the opening cutscene, with commit
    peaking at 30.7 to 32 GB.
  - *4 GB 3050 Laptop, 24 GB:* ran (above).
  - *8 GB 5060 Laptop, 16 GB, Series S:* plays at 14 to 16 fps only with
    finer buffer windows (`REFERENCE_WINDOW_KB=1024`, 5e6a816). That cut
    windows from 3.4 to 2.6 GB and the card's share of RAM from 6.0 to
    5.2 GB.
  - *16 GiB RTX 4060 Laptop under Wine:* showed correct-looking frames with
    file-backed physical pages (`REFERENCE_FILE_BACKED_PAGES=1`), a cgroup
    ceiling of 9,216 MiB that was hit 114 times, heavy writeback stalls, a
    GPU peak of 5,903 MiB and 2.3 GiB minimum free. Gameplay is not
    certified.

  [6:docs/windows-memory.md, docs/linux-proton.md:350-440, 5e6a816]

### F4. Late-loading / first-in-world memory crashes and their fixes

None is identical to our VRAM-full crash, but four are at the same moment
(world load) and bear on it:

- **Upload buffer refused at world load on 15.7 GB RAM** (#944): 368 upload
  buffers of 256 KiB were refused with `E_OUTOFMEMORY` in 4 s, while the PC
  still had memory free. Upload and shared buffers draw on one budget. Fix
  (d8ae70b): on an `E_OUTOFMEMORY` refusal, free every spare upload and
  scratch chunk no list holds, then retry once.
- **Commit failure while streaming `core_restofworld.rpf` on 16 GB**
  (b03c881, #1049): `VirtualAlloc(MEM_COMMIT)` failed at the Windows commit
  limit, so `XMemMapPhysicalPages` returned null. The title stored the null
  and dereferenced `[null+0xe]` 2 s later. Fix: drop the spare upload
  buffers and retry the commit once.
- **NVIDIA shader compiler OOM** (60a08ef): with a dozen pipeline workers,
  `ptxas` hit "Memory allocation failure" and ended the process. A driver
  allocation failure cannot be caught. Fix: a compile starts only if
  committable memory, less the running compiles times a learned per-compile
  cost, stays above a 4 GiB commit floor. Below 1 GiB of free RAM, compiles
  go one at a time. Deferred compiles are retried, not refused. 227b7aa uses
  4 pipeline workers instead of 12 on PCs with 16 GB or less.
- **"D3D12 XDXR Error: Failed to allocate upload buffer" right after the
  loading screen** (e69e39c): the ray-tracing upload window in
  [4 GiB, 2^37) was already full by the first ray-traced frame. Fix: reserve
  32 × 64 MiB at the top of that window first thing in `main`.
- **The hang watchdog at world load.** `+0x23cf683` (a write to 0) is the
  title killing itself after 30 one-second ticks without a heartbeat. On a
  5060 Laptop every such end followed 30 s of stopped frames while loading
  into the world. aee4c45 sets the watchdog's quit flag at start (bit 0 at
  `+0x71b6340`, only when the expected bytes are found).
  `REFERENCE_HELD_FRAME_MS` (62ddb99) stops pipeline waits before 30 s.
  [6:aee4c45, 62ddb99, docs/crash-addresses.md]
- **The title is told the title budget.** `GlobalMemoryStatusEx` used to
  report the PC's RAM. It now reports the title's limit (13.5 GB on
  Series X) as total physical memory, consistent with
  `XMemGetWorkingSetStatistics`, but keeps the host's real committable
  figure (9531a5b, 143667d). Graphics `XMemAllocDefault` types now come from
  write-watched title graphics memory below 2^40 (2c3d969). The audit notes
  that "used" counts the whole process's commit, so the title may think it
  is 13 GB over. [6:9531a5b, 143667d, 2c3d969, docs/unified-memory-audit.md
  §6.5]

### F5. Mesh shaders on NVIDIA, and loading to world

- **6bbb6bc (2026-11-29), found with a GDK-compiler shader oracle:**
  - A wave64 mesh program enables all 64 lanes, and newer compilers give
    lanes 32 to 63 of a 32-thread group vertices and primitives to export.
    The host group now spans whole console waves.
  - A mesh loop whose latch jumps back unconditionally had its iteration
    limit exit through a `ret`. Even when not taken, that lost the group's
    LDS round trip and triangles **on NVIDIA**. The limit now leaves through
    a branch that dominates every such latch.

  Related fixes: d84252e and 216bca9 (forward all dispatch dimensions,
  reject grids over the D3D12 limit), 64c0741 and 8fdfef0 (pixel masks and
  signatures when linking oversized mesh shaders), and 94ed6d2
  (`REFERENCE_LDS_MESH_FREE`: LDS past the header reads back, so pedestrians
  animate).
- **Intel only:** 63d8873 / `mesh_rest.rs`. A mesh pipeline left bound while
  copies, clears or dispatches were recorded hung an Arc B580 on the first
  big world frame. A vertex "rest" pipeline is bound first. This is off on
  NVIDIA.
- **Proton / NVIDIA GPU faults** (`docs/linux-proton.md`):
  - `VK_NV_raw_access_chains` wraps a 32-bit offset and reads 4 GiB past a
    buffer (Xid 13/109). Disable it with
    `VKD3D_DISABLE_EXTENSIONS=VK_NV_raw_access_chains`.
  - An Xid 31 MMU fault in the chase cutscene went away with
    `VKD3D_CONFIG=no_descriptor_heap` (`VK_EXT_descriptor_heap`,
    vkd3d-proton#3197).
  - vkd3d-proton 3.2.0's dxil-spirv stack overflow on 7 compute shaders
    left heads and textures missing.
- **Loading time and burst CPU work:**
  - def7cda: the title reads its archives in about 80,000 small synchronous
    `ReadFile` calls, half of them with `FILE_FLAG_NO_BUFFERING`, at about
    1 ms each on a SATA SSD. Dropping that flag (and `RANDOM_ACCESS`) for
    read-only opens took start-to-world from 129-139 s to 47-48 s.
  - ee85549: Wine does not answer `MemoryRegionInformationEx`, which caused
    about 16,000 `VirtualQuery` calls a frame under a lock. Fixing it took
    18.6 to 20.5 fps.
  - Wine server view-tree patch: 13.7-15.3 to 19.1-19.3 fps.
  - 53af860: at scene changes, title-memory reads queued behind remaps for
    up to 550 ms a frame. A per-range lock fixes that (off by default).
  - a162ae7: do not reserialize the 1 GB+ pipeline library mid-burst.
  - 5b7ce88: DirectStorage worker buffers are reused, with a 256 MB budget.

### F6. Texture formats

- **BCn stays BCn on the card.** Formats pass straight through, except the
  16-bit depth+stencil (mapped to 24-bit) and three render-target
  stand-ins: B5G5R5A1 and B4G4R4A4 become RGBA8 (2×), and R9G9B9E5 becomes
  RGBA16F (2×), only where the host refuses them as targets.
  [6:resource.rs:249-300 `pc_format`, `target_format`]
- **BCPack is decoded to BCn blocks on the CPU** inside DirectStorage and
  written to title memory. That is lossless block-stream unpacking, not
  decompression to RGBA, so it adds no memory. [6:crates/reference-formats/src/bcpack.rs
  header, crates/reference-hle/src/modules/dstorage.rs:16, 1287]
- **The audit says GPU detiling (`REFERENCE_GPU_DETILE`) costs more memory,
  not less.** The raw staging buffer is kept, plus a power-of-two
  device-local buffer. [6:docs/unified-memory-audit.md §5.2]

### F7. Updates since d12eb1b (to 829188e, 1,070 non-merge commits)

The fork moved onto NVIDIA base's tree on 2026-11-26 and merged six waves of
community pull requests. Lines marked **[VRAM]**, **[mesh]**, **[lag]** or
**[world]** bear on our current blockers.

- **[VRAM]** 6ba7fa8 / bf8a6d6: transient targets are aliased onto physical
  pages through reserved resources (F1). This cuts 1.5-3.1 GiB of targets
  toward the console's 710 MiB.
- **[VRAM]** 05a269d, c9c5354, 3666c16: the target reserve follows its peak
  and settles. 2.5 GiB at 8 GiB or less. Neutral stand-in for slots that
  wait.
- **[VRAM]** de2d4ba, a38716d, e29da09, f0c5d59, a33b427, 7fb6676: admission
  counts real use near the budget, admits over-budget uploads only into
  existing holes, and sizes first uploads by their real bytes.
- **[VRAM]** 5b6d24c, 91cd117, 3246d25: streamed-out (unmapped) copies are
  evicted first, unmapped copies are reclaimed under RAM pressure, and VRAM
  eviction is no longer disabled by RAM pressure.
- **[VRAM]** 739f833, 0b6f6a5: slot eviction on 8 GB cards and its log.
  Sampled-mark eviction was turned off again for foliage flicker.
- **[VRAM]** 28724d5 / 3666c16: levels on demand really reserves now, and
  was auto at 8 GiB or less, then turned off in `Reference Loader play`.
- **[VRAM]** f590af8: 4 KiB textures get their own blocks (black walls on a
  4070 Ti SUPER).
- **[VRAM]** 674be5e, 409d3a7: empty blocks kept in proportion to the
  budget. Soft texture budget.
- **[VRAM]** 11cb2dd, 43a998a, f718ae4: buffer windows and ray-tracing
  arenas on the card leave the texture line's room. Windows go to card
  memory when the shared budget is small.
- **[VRAM]** 553020f, 374806c: DLSS "out of VRAM" (status 39) is not a
  failure.
- **[RAM]** d8ae70b (#944) and b03c881 (#1049): retry after freeing spares
  on `E_OUTOFMEMORY` and on commit failure at world load.
- **[RAM]** 60a08ef: compiles admitted by commit (`ptxas` OOM). 227b7aa:
  fewer workers and smaller staging caches on 16 GB. 5e6a816: finer windows
  on 16 GB.
- **[RAM]** 9531a5b, 143667d, 2c3d969: `GlobalMemoryStatusEx` and
  `XMemAllocDefault` now follow the title budget and title memory.
- **[RAM]** 5b7ce88, e8e2dfc, 924911f: DirectStorage buffer budget, pagefile
  growth counted as commit headroom, and spare pools kept under pressure
  when RAM is free.
- **[mesh]** 6bbb6bc: whole console waves for wave64 mesh, the mesh loop
  limit's exit (lost LDS and triangles on NVIDIA), and f16 writes into v2.
- **[mesh]** d84252e, 216bca9, 64c0741, 8fdfef0, 94ed6d2: dispatch
  dimensions, oversized mesh linking, and LDS past the header. 63d8873:
  Intel rest pipeline.
- **[world]** aee4c45, 62ddb99: the title watchdog's quit flag at world
  load, and pipeline waits that stop before 30 s.
- **[world]** e69e39c: the ray-tracing upload window is reserved at start.
  30b979e: no arena search storm when the low range is full (frames of
  7-32 s led to the watchdog).
- **[world]** 49269a7: a packed structure replaced at the same address
  keeps its pages, so rays no longer walk stale nodes.
- **[lag]** def7cda: buffered archive reads, start to world 129-139 s down
  to 47-48 s.
- **[lag]** ee85549: Wine placeholder detection, about 16,000
  `VirtualQuery` calls a frame removed.
- **[lag]** 53af860: range lock at scene changes. a162ae7: no library save
  mid-burst. f23ddf5, 029e24a: TextureQueue indexed by due frame, with
  batched writes (the texture queue's lock was 226-278 ms per 5 s outdoors).
- **[lag]** 4dcd646, d897248, 059e5c5, 9dc0a60: late fills, compares, sends
  and the changed-word pass moved off the submitting thread (off by
  default).
- **[lag]** 3634e25, 66ee318: pageable CPU mirrors for per-submission card
  uploads.
- c71e16e: title memory is kept below 128 GiB, the reach of the
  by-address directory. Wine placed about 7.5 GB above it and vehicle
  panels vanished.
- Docs: `unified-memory-audit.md`, `windows-memory.md` and
  `crash-addresses.md` are new. `linux-proton.md` gained the 4090 and
  4060-Laptop runs.

### F8. What this means for our crash

- **They avoid the state we die in.** Their texture copies are gated so
  that process VRAM stays under a line, about 86 % of the DXGI budget, with
  room kept for targets and buffers. Past that, textures wait and draw a
  neutral grey. Nothing is allowed to spill on purpose. With our 5.5 GB
  budget that line is about 4.7 GB for *everything*, and we put 3.6 GB
  over budget into pinned system memory. On Linux, NVIDIA does not demote,
  so the spill turns into host RAM (our 5 to 9.5 GB jump) and then an
  allocation failure.
- **Their eviction keys on "nothing references it and idle N s", with
  streamed-out first.** This matches our design, but they also cap
  creation. Our 22-27k live textures (about 6 GB) cannot fit a 4.7 GB line
  with any idle-only eviction, so admission has to refuse or defer.
- **Cheap wins they found that may apply to us:**
  - Dedupe placed images by (address, description) with filler words
    ignored.
  - Alias transient targets onto physical pages (console 710 MiB against
    1.5-3.1 GiB).
  - Reserve render-target room from the peak.
  - Drop CPU staging copies quickly on 16 GB hosts.
  - Admit or defer driver compiles by available commit.
  - On `E_OUTOFMEMORY`, free spares and retry.

---

## O. More Reference Loader-family projects (read 2026-11-29)

All five are Windows-only D3D12 layers (no Wine, no Vulkan) and all five
are **GPL-3.0** (checked `LICENSE` and the GitHub license field). Patch launcher's
`research/` folder is GPL-2.0-or-later because it links Unicorn. Patch launcher
also says its name and logo are not covered by the licence. Merge fork and
Radeon fork ship no BCPack table and say it is supplied separately. Pointers are
`[On:file or commit]`. Facts only, nothing copied.

**Family tree.** Upstream author/Reference Loader is the root. Water-fix author/Water-fix fork forked
it on 2026-11-24 (shared history ends at `ffe310e`). On 2026-11-27 Water-fix author
**replaced its own tree with NVIDIA fork `959dcaf`**, so it is now
effectively a mirror of [6] plus water fixes. Radeon fork is a GitHub fork of
Upstream author (shared to `940d32f`, 2026-11-25) with 21 commits that import a
private Radeon renderer ("Private renderer author/Private Radeon renderer"). Merge fork is a
Upstream author + Water-fix author merge fork (shared with Water-fix author to `085ee7c`) that also
merges Radeon fork, NVIDIA fork, "Community branch" and "AMD branch author/AMD branch" commits.
Patch launcher is a launcher plus 64 patch files applied on top of
Water-fix fork `f85101b`. None of them adds a texture/VRAM design that F does
not already describe from [6]. Their new value for us is in measured costs
and a few root causes, listed below.

### O1. Upstream author/Reference Loader (upstream)

- **No commits after `63bcca43c6a0`** (2026-11-25). The only branch besides
  `main` is `fix/tests-without-gpu` (skips hardware shader tests). That
  last commit changes the README's status to: "not playable yet, because
  of the framerate: about 1 frame per second in the world"; boots, menus at
  30 fps, world load, intro cutscene and prologue all work. 2,411 open
  issues. [O1:README.md]

### O2. Water-fix author/Water-fix fork (12 commits after `3e573d2556ad`)

- **Status:** RTX 4070, 32 GB, 1920x1080 internal upscaled to 2560x1440,
  ray tracing on: about **15 fps** on a pier. The README's reason for
  rebasing onto NVIDIA fork: in a 25-minute session that tree averaged
  about 17 fps in the open world against about 10 fps for Water-fix author's own
  code. [O2:368967f README]
- **[VRAM] `2eade68`, "no new texture block past the texture line".** Same
  root cause as [6] a38716d. Texture blocks are 64 MB and go back to the
  card only when wholly empty. The gate subtracted free space inside blocks
  from use, so long sessions ran **0.8-1.0 GB over budget (11.3 GB used vs
  a 10.3 GB budget) with 1.5-2.6 GB free inside blocks**. Frames went from
  ~90 to ~160 ms, with stalls of over 1 s while the submit thread waited on
  the card. Fix: a new block is made only if real use + the block + buffer
  reserve + the render-target reserve stays under the line. Otherwise the
  texture takes a free piece or waits and keeps showing its older view.
  The sweep keeps some room free inside blocks so the gate cannot
  deadlock. Measured on a 4070 over 4.5 min: 8,078-8,707 MB used against a
  ~10,000 MB budget at all 49 readings, 163 blocks refused, no black
  textures seen. **Lesson for us: a sub-allocator's free holes do not count
  as room. Count the committed blocks.** [O2:2eade68, pool.rs,
  resource.rs]
- **[lag] `9e90746`: static-sampler order breaks the driver's disk
  cache.** NVIDIA's D3D12 driver gives each distinct static sampler a slot
  in a driver-wide sampler table, in the order root signatures holding them
  are first created, and bakes the slot into the compiled pipeline.
  Pipeline threads created root signatures in a different order each run,
  so the driver's on-disk cache missed. Measured: **406 compute pipelines
  over 1 s each (3-10 s each, 2,259 s in all)**, about 8 minutes at
  2-9 fps after every start. Misses were 0 of 803 for pipelines with 0-2
  static samplers, 27 of 91 with 3-5, and 379 of 419 with 6-9. Fix:
  persist every static sampler ever seen in first-seen order in a file next
  to the pipeline library. At start, create one root signature per listed
  sampler, in that order, and keep them for the run, before any real one
  is made. Result: 0 of 1,314 slow, all pipelines ready 34 s after start.
  Their probe found that **the table holds 2,032 distinct samplers and the
  2,032nd removes the device**. This fix is only in history. It is not in
  the `368967f` tree, whose README still lists "several hundred pipelines
  again at every start" as known. [O2:9e90746
  `pipeline/sampler_order.rs`, 7353d14]
- `de57b01` / `6b3ce6c`: "ray guide" (`REFERENCE_RAY_GUIDE`). It builds host
  DXR structures from the title's BVH so the title's software walkers get
  hardware candidates. It was withdrawn as a gain: 3,598 of 4,007 bottom
  levels failed its soundness check, so about 590 of 2,000 instances a
  frame were missing. Dropped from `368967f`.
- `cd93552` / `f299fba`: water fixes that go beyond D3. A 64-lane
  tile-list compaction (`CS_TransmissionVolumetrics_GenerateTiles`) run as
  two 32-lane host waves let the second wave overwrite the first wave's
  slots (79 unlit 16x16 tiles in one frame). The fix is one atomic slot
  per lane. Also: console lanes split across several host waves take
  thread ids from a group counter (some threads ran twice, others never,
  on NVIDIA). `REFERENCE_THIN_GATE` pauses list translation while dynamic
  descriptor slots are short, so draws are not dropped. Busy scenes went
  from about 6 to 15 fps at 3-5k draws. [O2:f299fba, cd93552]
- `8ddcf35`: an unspill table was sized 128 but scalar operand codes go to
  at least 215. Check that our scalar-operand decode tables cover the
  whole SSRC encoding range, not only the physical SGPRs.

### O3. Radeon fork/Reference Loader ("Radeon fork RayTime (AMD)", fork of Upstream author)

- **Hardware and progress:** RX 7900 XTX 24 GB, Core Ultra 9 285K, 64 GB,
  Windows 11. Series X profile, RT on, 2560x1440 render, FSR 4.1.2 Quality
  to 4K. Reaches the City waterfront at **about 1.0-1.3 fps** warm. NVIDIA
  is "untested". [O3:README.md, BENCHMARK.md]
- **[lag] Over-broad "may write" ranges cost 3x.** Their translator marked
  every mapped guest-memory window as writable for any shader with a store,
  even a read-only BVH traversal that writes to a separate UAV. Fixing it
  took City frames from 3,469 to 969 ms mean. Guest memory compared per
  frame fell from 12,793 to 2,655 MB, and the wait for guest-memory reads
  from 2,036 to 95 ms. Copy model only, but the same principle applies to
  any write-back or invalidate we do after a dispatch. [O3:BENCHMARK.md,
  bc3cd4b]
- **[lag] Range lock instead of a global remap lock:** one texture staging
  waited **846 ms** on the global mapping lock. With a lock over only the
  source address range, staging an unrelated texture during a 1 s remap
  took 77 µs. [O3:BENCHMARK.md, 5f4c3df `texture.rs`, `watch.rs`]
- **[xmem] Windows placeholder facts** (relevant to our
  `VirtualAlloc2`/`MapViewOfFile3` backend, to be checked under Wine):
  - Unmapping one page in the middle of a section view removes the
    **whole view**. So the "being remapped" extent must be widened to every
    intersected view, and readers of neighbouring pages must wait.
  - After partial remaps, a range can consist of several adjacent
    placeholders. `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` can replace
    only a single placeholder, so they split the two outer edges and then
    `VirtualFree(MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)` before retrying.

  [O3:5f4c3df `crates/reference-hle/src/modules/xmem.rs`
  `unmap_extent`, `join_placeholders`, and the tests
  `physical_runs_can_rejoin_fragmented_placeholders`]
- **Sparse/partial textures:** "streamed textures can upload when only
  their middle pages are resident". Overlapping memory notifications are
  merged, and all tracked textures are rescanned if the notification queue
  fills. [O3:README "Changes in this snapshot", 921d8d3] Merge fork found
  that the `VirtualQuery` walk over uncommitted interior mips cost **752 ms
  a frame (5 s stalls) for 0 hits** on a 5060 Ti and reverted it
  (Merge fork c931d12).
- **Streaming numbers:** in a City save reload, texture views due for
  upload fell from 10,577 to 5,916 to 36 over 18 s, at about 391 MB of
  uploads a frame. [O3:BENCHMARK.md]
- **Shader coverage:** 25,742 of 25,758 archive shaders translate. All
  2,191 vertex shaders pass the DXIL validator after fixing signature
  element order and keeping declared interpolation (39 had failed). A
  static sampler chosen across a uniform branch recovered 40 variants.
  Blending must be disabled on integer render targets: the windshield-wiper
  PSO failed creation otherwise. [O3:BENCHMARK.md, ddb7332]

### O4. Patch launcher author/Patch launcher (not a GitHub fork)

- **What:** Stellarr Studio SAS (France). Says all code is "produced with
  the Moon AI platform". A Rust launcher (hardware detection, shader
  preload screen, save snapshots, live monitor), a Unicorn-based CPU
  reference interpreter for startup, and `native/patches/0000-0064`
  applied to Water-fix fork `f85101b`. Docs are mostly French
  (`documentation.md`).
- **Progress:** RTX 5080, 3840x2160: prologue at about 7.6 fps on "heavy
  frames" (3,000 draws or more): median 108.5 ms, p95 261.5 ms, GPU busy
  about 30 %. An external 36-minute run on a 7950X / RTX 4090 / 32 GB at
  1440p averaged 10 fps, with no crash. Its **RAM peaked at 15.5 GB at the
  start of loading**, then about 10.5 GB and later about 7 GB. The
  launcher warns below 16 GiB of RAM. The README claims an unreleased
  "unified memory layer" (game GPU memory in VRAM behind the card's page
  tables, only CPU-touched pages moved) with **22 ms of GPU work per
  open-world frame** and loading/intro locked at 30 fps. It is not public
  and has no code; treat it as a claim. [O4:README.md, RELEASE_NOTES.md]
- **[perf] The CPU ceiling is fine.** With nothing drawn, the title's own
  code holds a locked 30 fps in the heaviest prologue scene (5,331 heavy
  frames, p99 33.9 ms). The switch for this, `REFERENCE_NO_DRAWS`, drops
  every draw and dispatch. "Cold Project VI" measured 42-53 ms a frame the
  same way. **This is a cheap experiment for us: run with all draws dropped
  to split title CPU from our layer.** [O4:README "The wall",
  0061-no-draw.patch]
- **[mesh][perf] Indirect mesh draws through a GPU clamp pass are 3.5x
  slower.** 4,500-6,400 indirect mesh draws a frame cost 58-94 ms of GPU
  (~14 µs each, against ~4 µs with direct counts). The cause was a
  per-draw clamp compute pass between two full UAV waits, so the GPU
  drained twice per draw (3,200 of 3,950 full waits at 1,700 draws). Fix
  (patch 0041, `REFERENCE_MESH_LAUNCH`): their own amplification shader in
  front of each translated mesh shader reads the three group counts where
  the title wrote them, clamps them to 65,535 and launches the mesh groups
  itself. There is no extra pass or wait. The NVIDIA driver rejects an
  amplification stage in front of a mesh shader that declares no payload,
  but accepts a mesh shader that declares a 4-byte payload with no
  amplification stage, so all translated mesh shaders declare 4 bytes.
  Count-buffer and multi-record calls keep the clamp. The title asks for
  about 30,000 mesh groups a frame. Median heavy frame went from 198 to
  120 ms. **For us:** if `d3d12_xs` or vkd3d-proton clamps or patches
  `DispatchMesh` arguments with a compute pass plus barriers per draw, this
  is the cost. A native `vkCmdDrawMeshTasksIndirectEXT` (or a task-shader
  clamp) avoids it. [O4:documentation.md §0041,
  0041-mesh-launch-wide-hash.patch]
- **[lag] Texture staging on the recording thread.** The fork capped the
  per-frame texture pass at 250 ms (750 ms in catch-up). With thousands of
  slots due, **all 81 of 81 passes used the full 250 ms**, so no frame
  could be shorter. An older note: "making and staging 192 MB of textures
  took 1.6-2.2 s of each of the world's first twenty frames". At scene
  start, about 22,000 slots were due, which meant 2-3 minutes of black
  surfaces at 192 MB a frame. Patch 0015 makes it a **per-frame time
  slice of 6 ms (18 ms while a backlog drains)**, shared by all passes in
  the frame. **This matches our intro-lag lead** (bursts on the title
  thread): bound per-frame import/creation work by time and carry the rest
  over. [O4:0015-texture-stage-budget.patch, documentation.md]
- **[lag] Lost invalidations.** The upstream invalidation queue **dropped
  every pending notification once 32,768 ranges had queued**. One run
  counted 131,072 dropped, so a texture whose descriptor did not change
  missed its rewrite. Patch launcher merges contiguous or overlapping ranges. When
  the queue is full, it merges a new range into its nearest neighbour and
  rechecks the gap between them. [O4:documentation.md "Textures réécrites"]
- **[lag] Smaller measured wins:**
  - One batched residency query for 256 texture blocks took 6.6 µs, against
    104 µs for one query per block.
  - Per-mip row-copy plans kept per staging texture: 181 to 35 µs for five
    refreshes.
  - An in-process `rep movsb` copy with a vectored handler that replays
    faulting reads, instead of `ReadProcessMemory`, removed frame spikes
    over 1 s.
  - One `GetWriteWatch` per reservation per submission: median 129 to
    110 ms.
  - Async present at most 2 frames ahead: p95 568 to 262 ms.
  - Reading table constants from the GPU copy instead of filling them on
    the CPU at submit, where the CPU waited for in-flight shaders: about
    214 ms a frame of waits before.

  [O4:documentation.md §0038-0048]
- **[VRAM] Mip-group admission** (patch 0054, credited to "D3D12 reference loader 3ea5edc").
  Under a texture budget, a reserved texture's mips get tiles in groups,
  coarsest and packed tail first. A little freed memory can then show a
  coarse level while level 0 waits for room. A copy is reclaimed only
  after it has been observed unbound for a whole cold interval and every
  submission that could have sampled it has completed. Bindless slots can
  be sampled at any time. [O4:0054-textures.patch]
- **Launcher auto-profile by VRAM/RAM.** On the smallest class it uses
  64 MB/frame of texture staging, 256 MB of card buffer copies and a 32 MB
  copy-queue landing. Worker threads are half the physical cores (1 to 12).
  Texture residency still follows the live DXGI budget. [O4:README
  "Hardware profiles"]

### O5. Merge fork author/Merge fork (Upstream author + Water-fix author merge fork, PT-BR/EN)

- **Hardware and progress:** Ryzen 7 5700X, 40 GB, RTX 5060 Ti 16 GB
  (driver 621.24). Menus and videos run at 30 fps. "Loading into the world
  (~50 s)" works. In the open world: 4-6 fps on the default preset
  (5.8 fps at 4K with its v19 preset). Self-reported 22 fps from an
  "experimental GPT build" at 1080p that is not in the tree. 2 h 12 min
  session at 14.9 GB RAM. Mostly an integrator of other forks' commits,
  each credited. [O5:README.md]
- **[world] DirectStorage writes the guards do not see.** DirectStorage
  writes into physical pages through the runtime's own view, not the
  title's address. No title page faults, nothing is remapped, and no
  descriptor is written, so host copies keep stale bytes. **10,000-50,000
  guarded blocks per run** lay under such writes. `REFERENCE_PAGE_WRITES`:
  bit 1 opens those blocks so they count as written, and bit 2 makes the
  placed textures under them due again (`slots`). The README credits this
  with recovering **7,000+ textures a session** (black skin and floors).
  **Check for us:** if `XCRDAPI` fills through any alias other than the
  title VA our texture tracking watches, every texture streamed that way
  must be marked dirty explicitly at request completion. [O5:watch.rs
  `page_writes`, `title_memory_written`, README tuning notes]
- **[mesh] NVIDIA Blackwell mesh safety (wave32):**
  - Clamp `SetMeshOutputCounts` to the thread count, and bound every
    vertex, index and primitive store by the declared maximums.
  - Make every LDS access RDNA2-exact for out-of-bounds: reads return 0
    and writes are dropped.
  - Zero out-of-range `DispatchMesh` indirect args and cap valid mesh
    groups at 16,384.
  - Submit one command list per fence wait to stay under the 2 s TDR.

  The README calls this "zero TDR". The group caps look like safety
  limits, not exact semantics. [O5:bd33acc, a13a719, 911267c, 1ca533d,
  6f99f75]
- **Coverage on a 5060 Ti:** 25,741 of 25,758 translate to DXIL and 25,344
  PSOs are accepted, including **all 8,765 mesh** PSOs. All 397 refused
  are wave64-only compute. [O5:README table]
- **8 GB preset (RX 6500 XT, PCIe 3.0 x4, HDD):**
  `REFERENCE_CARD_BUFFERS_MB=1024`, `REFERENCE_TEXTURE_BUDGET_MB=5120`,
  `REFERENCE_PAGE_WRITES=slots`, 1920x1080 output. On 16 GB RAM, use a
  16-24 GB pagefile, or loading fails with Windows error 1455 (commit
  limit). This agrees with F3 that 16 GB is marginal. [O5:README]
- **Measured:** `REFERENCE_CARD_FETCH_INFLIGHT=1` cut copy-back from 162 to
  45 ms but raised GPU time from 50-65 to 200-330 ms, so the net was
  slower (1.9-2.6 vs 3.5-6.0 fps). Moving work from CPU to GPU is not
  automatically a win. [O5:README]

### O6. Relevant to VIspot now (ranked)

1. **[lag] Bound per-frame streaming and import work by time, not only
   bytes** (Patch launcher 0015: 6 ms a frame, 18 ms in catch-up). A 250 ms
   per-pass cap made every world frame at least 250 ms, and 192 MB of
   staging took 1.6-2.2 s in each of the first 20 world frames. This fits
   our intro-lag lead. Measure our largest single-frame import burst on
   the title thread.
2. **[VRAM] Count committed blocks, not "used minus holes"** (Water-fix author
   2eade68 = [6] a38716d). With 1.5-2.6 GB free inside blocks, use still
   ran 1 GB over budget. If our VMA-like pools or vkd3d-proton heaps
   credit free sub-ranges, the gate on our 3050 6 GB will over-admit.
   Refuse new blocks past the line and let textures wait while showing an
   older or coarser view.
3. **[VRAM, low-VRAM] Show coarse mips first under pressure** (Patch launcher
   0054 after D3D12 reference loader 3ea5edc): give packed-tail and coarse levels memory
   before level 0. This is the only low-VRAM idea here that F does not
   already cover. With 22-27k textures in a ~4.7 GB line, it lets the
   world appear with reduced detail instead of failing allocation.
4. **[world] Dirty-marking for DirectStorage writes through non-title
   views** (Merge fork `REFERENCE_PAGE_WRITES`): 7,000+ stale textures per
   session. Check how `XCRDAPI` writes and whether our texture change
   detection sees it.
5. **[lag] Pipeline cache identity on NVIDIA depends on sampler-creation
   order** (Water-fix author 9e90746). It cost about 8 minutes of 2-9 fps after
   every start. Hypothesis to test under vkd3d-proton: NVIDIA Vulkan
   samplers also live in a driver-wide table (`maxSamplerAllocationCount`
   4000), and immutable samplers may be baked into pipelines the same way.
   Check whether our `.cache/pipelines` hit rate drops between identical
   runs for PSOs with many static samplers. If it does, pre-create
   samplers in a persisted first-seen order. Also, the D3D12 driver's
   limit is **2,032 distinct static samplers before device removal**.
6. **[perf] Run once with every title draw dropped** (Patch launcher/Cold
   Project VI `NO_DRAWS`): the title alone holds 30 fps in the prologue.
   This gives us our layer's CPU overhead floor on our hardware.
7. **[mesh] Avoid a per-draw clamp pass plus barriers for indirect mesh
   draws** (Patch launcher 0041: 14 vs 4 µs per draw, 198 to 120 ms frames).
   For safety on NVIDIA: clamp `SetMeshOutputCounts` to the thread count,
   make LDS out-of-bounds accesses exact, and zero out-of-range
   `DispatchMesh` args (Merge fork). A mesh shader that declares a payload
   but has no amplification stage is accepted by NVIDIA's D3D12 driver.
8. **[xmem] Windows placeholder semantics** (Radeon fork): a partial unmap
   removes the whole intersected view, and replacing a multi-placeholder
   range requires `MEM_COALESCE_PLACEHOLDERS` first. Check our
   `physmem.c` against Wine's behaviour. Also use **range locks** for
   remap versus texture reads (846 ms to 77 µs).
9. **[lag] Do not let the invalidation queue drop on overflow** (Patch launcher:
   32,768-range queue cleared, 131,072 notifications lost). Merge ranges
   instead.
10. **[RAM] 16 GB hosts:** Patch launcher's tester peaked at 15.5 GB RAM during
    loading, and Merge fork needs a 16-24 GB pagefile on 16 GB. Our
    15.6 GB laptop is at the edge before any spill. Pinned-memory spill
    from VRAM makes it worse.

---

## P. RHI branch (read 2026-11-29)

`RHI branch author/RHI branch`, **GPL-3.0** (`LICENSE` and the GitHub license
field). Facts and mechanisms only, in our words; nothing copied. Pointers are
`[P:file or commit]`. All addresses are RVAs in the retail
`game_scarlett_master.exe`. **Build check:** all 29 byte-checked hook sites
whose expected bytes are listed in `crates/RHI branch/src/*.rs` match our
dump at the same RVAs (compared in memory, nothing kept). So every address
below applies to our build unchanged. Their build id is a BLAKE3 of the file
(`b99f876b...`, `apps/reference/src/native_1440p.rs`).

### P1. What it is

- **Lineage.** It is not a GitHub fork. The default branch `gtx970` is
  NVIDIA base (`NVIDIA base author/NVIDIA base` `9f8838b`, our [4]) plus 22 commits.
  Branch `main` is that NVIDIA base base alone. NVIDIA base is a fork of
  Upstream author/Reference Loader, so this is the same Windows-only D3D12 HLE layer (no
  Wine, no Vulkan). Some early commits are ports from NVIDIA fork's
  `gtx970` branch: mesh emulation, the FSR stand-in, the visual-settings
  override.
- **Goal.** First, make NVIDIA base run on a **GTX 970 (Maxwell, 4 GB,
  ~3.3 GB budget), i7-4770, 16 GB RAM, Windows 10 22H2**. Then, from
  2026-11-28, "move the boundary up": replace the title's renderer backend
  one function at a time, so that the title's UMA habits are handled where
  their purpose is known, not at the emulated D3D12.X/XMem level.
  [P:README-GTX970-PLAN1-SMALL.md, README-GTX970-PLAN2-BIG.md,
  docs/rhi-replacement-plan.md]
- **Activity.** 24 commits in all (22 of its own), 2026-11-27 08:15 to
  2026-11-29 05:48. The repo was created and pushed on 2026-11-29 (10
  stars). Every commit carries an AI co-author line.
- **Maturity.** Research stage. Two whole layers (descriptors, texture state
  tracker) are replaced, and **both are off by default**. The unified-memory
  steps (constant ring, creation, page release) are designed but **not
  implemented**. The static map `docs/rhi-map.md` (six passes) is the main
  output.
- **Claimed results (GTX 970, Series S profile):**
  - The opening's 3D world is reached at a median 3.5 fps over 900 s, with
    1 pipeline refused [P:30438d1].
  - With `REFERENCE_RENDER_SCALE=0.5`, frames take a median 250 to 345 ms,
    with stalls of 1 to 12 s.
  - No gameplay or fps result is claimed for any RHI hook.

### P2. Approach: where it intervenes

- **Level: the title's own RAGE renderer backend.** Hooks go into title
  functions, below the engine's passes and above D3D12.X. They do not touch
  the IAT or vtables. The import table is 70 `jmp [rip]` thunks
  (`0x5F3FCC0`..`0x5F3FFC0`), with no direct `call [IAT]` sites, and the
  engine calls the D3D12.X vtables directly, with no wrapper classes.
  [P:rhi-map §2]
- **How they found the functions.** Static work in Python (`pefile` +
  `capstone`; the scripts are kept outside the repo):
  - raw `E8`/`E9` call scans;
  - cross-references of RIP-relative globals;
  - vtable slot offsets at calls through the device globals.

  Two runtime checks back this up:
  - a **call census** (`REFERENCE_CALL_CENSUS`): stubbed copies of the device
    and list vtables count calls by slot and by return address;
  - an **allocation census** (`REFERENCE_ALLOC_CENSUS`): every XMem
    allocation is recorded with its decoded attributes, and
    `QueryWorkingSetEx` gives residency.

  [P:rhi-map §5, §9, census.rs, alloccensus.rs, ceac9c2, 40d914a]
- **Hook mechanics.** Every site lists the bytes it expects, and the
  installer runs after the image is mapped and before any title code runs.
  If any site in a layer fails its check, nothing in that layer is patched;
  if patching fails midway, the patched sites are restored. There are two
  kinds of hook:
  - *Replace:* the first 12 bytes become `mov rax, imm64; jmp rax` to an
    `extern "win64"` function.
  - *Wrap:* a trampoline runs the title's displaced prologue and then jumps
    back. The prologues are listed by hand against a whitelist of forms, and
    RIP-relative and relative jumps are re-encoded. Where fewer than 12
    bytes can move, a 5-byte jump goes to a near island.

  **Per-call cost** is one absolute indirect jump, plus a lock-free bit set
  for a notifying wrap. No per-hook timing is published. The descriptor
  flush alone was called 343,128 times in the opening, with the median frame
  unchanged at 299 ms. [P:crates/RHI branch/src/{lib.rs, tramp.rs},
  b2831c7, d13968b, 104a260]
- **Validation (new to us): shadow and check modes.**
  - The title's function always runs. A Rust model runs on the same inputs.
    The results, the written bytes (*snapshot shadowing*: the write set is
    copied before the call) and the device/list calls each would make
    (thread-local call logs) are compared.
  - 52 functions were checked this way over about 185 million + 14 million
    calls in the opening, with 0 mismatches.
  - Offline, the models are also checked against vectors from an
    interpreter that runs the title's own instructions (760 random cases,
    0 differences; the vectors stay outside the repo).

  [P:shadow.rs, snap.rs, batch{,2,3}.rs, 0a9afef, 104a260]
- **Decompile/recompile?** Neither. The title is patched in memory with
  byte-checked jumps. The replacements are hand-written Rust ports of
  individual functions (for example `tracker_model.rs`), not decompiled
  output.
- **How allocation purpose is decided.** Not yet at the allocator. The
  census only decodes XMem attributes (memory type, cache mode, page size,
  allocator id, GPU access bits). The map shows that purpose is visible at
  the backend's creation points (P4.2), but the "place GPU-only data in host
  GPU memory" step was never built. [P:rhi-replacement-plan "Step 3"]

### P3. Unified memory: what it does and what it learned

- **The memory model is unchanged from NVIDIA base/NVIDIA fork** (F1): title
  memory is host RAM, and textures and read buffers get host copies on the
  card. The new parts are measurements, one replaced coherency mechanism, and
  two failed experiments.
- **Allocation census (GTX 970, in the world):**
  - The title holds 7.8 GB live but only 1.5 GB resident.
  - Pool views come to 8.4 GB (1.5 GB resident).
  - GPU-flagged pools: 1.6 GB cached (0.9 GB resident) and 1.3 GB
    write-combined (0.5 GB resident).
  - About 3 GB of RAM is the title's; the rest of the 13.9 GB private is
    the layer's: 1.65 GB of buffer windows, 1.9 GB of process heap, and
    4.7 GB committed of write-combined shared buffers.

  [P:ceac9c2, PLAN1 "What fills the memory"]
- **Layer 1: page protection replaced by notifications, for descriptors
  only.**
  - Every title function that writes a 32-byte descriptor record calls a
    lock-free notifier, which sets one bit per record (plus a summary bit
    per 64 records). The heap sync reads those bits instead of
    write-watching the heap pages.
  - With `=1` the descriptor regions are **not write-watched at all**: in
    the opening, 2,816 heap pages were no longer watched and 3,827 records
    a frame were synced from notifications.
  - **The ring part of the same heap keeps its write watch**, because
    constants are written there by plain copies.

  [P:b48a006, layer_descriptors.rs, descriptor/notify.rs]
- **How they avoid "no-copy" mistakes: check mode, which is exactly our
  standard.**
  - `=check` keeps the write watch authoritative. Every record it finds
    changed is judged against the notifications of that round and the one
    before. Changes made through the layer's own device methods count as
    known. Any other change is an *escaped writer*, which is printed and
    counted.
  - The first run found 13,738 unnotified records a frame. They came from
    the free-list build and the renderer init, which write 327,000 records
    once. After those two were wrapped: 2-3 records in 750 s, all the
    layer's own tag.

  [P:rhi-replacement-plan "First check run", f4ed802]
- **Readback needs no fence-exact copy.**
  - The title's GPU-to-CPU data are triple-buffered
    "CpuReadBackShaderResourceBuffer" rings. Users include:
    - cascade-shadow classification;
    - puddle detection;
    - the terrain virtual texture;
    - the visibility buffer;
    - coarse voxelization;
    - lighting, imposters, weather, and lightning.
  - The reader takes a slot only **three ticks of a frame counter after it
    was written**, without a fence wait (two ticks with a context flag;
    immediately for one-buffer "flag 8" rings).
  - Static scans found no other CPU read of GPU data: no Map, no CPU read
    of culling results, and no re-read of placed texels.

  [P:rhi-map §7.2, §7.3, §8.5, §12.5]
- **The CPU waits on the GPU once a frame.** The submitting thread waits
  about 130 ms a frame for a "title memory read" settle (plan 2 change 4,
  not done). Their guess is that it is a result-check read that the
  previous frame's copy could answer. Not traced.
- **Failed: wrapping title memory in place**
  (`ID3D12Device3::OpenExistingHeapFromAddress`, standalone test on the
  970).
  - It works only over the base of a **whole committed region or whole
    view**. A range inside a reservation, a partly committed region, or a
    committed part of a `SEC_RESERVE` section returns `E_INVALIDARG`.
  - The pages become pinned: decommit and `PAGE_NOACCESS` are refused.
  - Shader reads ran at **3.1 GB/s**, against 12.4 GB/s from an upload heap
    and about 102 GB/s from VRAM.
  - Dropped for title memory. [P:PLAN2 "Result of the test program",
    2c79c40]
- **Failed: shrinking the title's pools.** The pool budget table at
  `0x6186250` has two rows (Series S, then X): a total plus nine pool
  sizes.
  - Pools 0-5 are committed up front in 2 MiB pages; 6-8 are only
    recorded.
  - Scaling them to 4 or 6 GiB stopped the title in 10-31 s on its own
    `int3` at `0x22106E0`, called from its out-of-memory path `0x2219650`.
  - Their conclusion: "the pools have no slack". The pools cost RAM only
    where touched anyway. [P:PLAN2 "Tried and dropped", 95ea106]
- **Other results on 4 GB / 16 GB (GTX 970):**
  - *Half-size textures* (drop mip 0 under pressure): 38 % more textures
    fit in the same 787 MB, but frame time did not improve and stalls
    looked worse. The stalls follow RAM paging, not textures.
  - *Render-target reserve as a third of the budget:* right, but frees
    nothing by itself.
  - *Smaller idle pools under 24 GB:* resident RAM 9.97 to 6.39 GB, frame
    time unchanged.
  - *FSR 4 replaced by a bilinear stretch:* card time 317 to ~200 ms. Its
    INT8 network costs ~200 ms on a GPU without DP4A.
  - *Render scale 0.5:* 304 to 252 ms, and the card time barely moved.
  - *Removing every full barrier* (measurement only): no change.

  [P:PLAN1, ee65aa8, ec60778, 3120ca7, 1615746]

### P4. Title functions and structures they document (our build)

These are roles only, in our words. The full tables are in their
`docs/rhi-map.md` (sections 2-12); read it there rather than here. "(G)"
marks their own guesses.

**P4.1 Device, globals and the memory map**

- The device is created once in the renderer's init `0x2478440`. The call
  at `0x24785B7` stores it at `0x75DF048`; copies are kept at `0x75DEFF8`
  to `0x75DF040` and `0x8759D00`.
- Start-up chain: `0x22406F0` → `0x43A4900` → `0x5804360` → `0x19F4DF0` →
  `0x2478440`. The shutdown is `0x248B570`.
- Xbox-only device slots used:
  - `0x428`: a resource at a given GPU VA (every buffer and texture);
  - `0x250`: a heap over memory;
  - `0x230`: placed SRV;
  - `0x248`: CreateCommandListX.
- **CPU→GPU VA remap:** a single range (CPU base `0x9E1DAC0`, size
  `0x9E1DAC8`, GPU base `0x9E1DAD0`), written once in the pool setup
  `0x1E6C110`. The rule is gpu = cpu − base + gpu base inside the range,
  and the same address outside it. It is applied before slot `0x428`.
- **Pools:**
  - `0x1E6C110` (from `0x5C4CEB0` ← `0x19F4DF0`): XMemVirtualAlloc, then
    AllocatePhysical, then MapPhysical, then device `0x250`.
  - `0x1E1CF60` sets up the budgeted pools from the table `0x6186250` and
    calls `D3D12ConfigureVirtualMemoryX`.
  - Other memory users: `0x2473090`, `0x2474660` (maps physical pages),
    `0x2215FD0` (working set, transfer), `0x2474500` (XMemAlloc), and the
    scatter maps `0xB18DC0` and `0xF2C470`.

**P4.2 Allocation and creation: the informed-placement choke points**

- **GPU memory allocator `0x2474690`**, with 3 call sites (the buffer
  creator once, the texture creator twice).
  - Two 2-bit fields decoded from its flags choose the heap of the title's
    general allocator `0x4FAC3C0`, through `0x221AD20` or `0x24746D0` and
    the heap picker `0x4FC99C0`. One bit rounds size and alignment up to
    128.
  - **This is the narrowest point where every GPU buffer and texture
    passes with its size and flags.**
- **Buffer creator `0x6DC20`** (one caller, `0x4EC54F0`). Fields of the
  buffer object:

  | Offset | Meaning |
  |---|---|
  | `+8` | size |
  | byte `+0x10` | allocation bits |
  | word `+0xE` | usage (bit 2 = CBV) |
  | `+0x18` | CPU address |
  | `+0x20` | resource |
  | `+0x38` | GPU address or CBV handle |

  It allocates through `0x2474690`, unless the init struct supplies memory,
  then copies the initial data and calls device `0x428`.
- **Texture creator `0x193DE10`** (callers `0x131A270`, `0x325090`,
  `0x34BEB0`). It picks the layout with `XGSuggestSwizzleMode` (through
  `0x4ECC940`), gets size and alignment from `0x51FBDD0`, and memory from
  `0x2474690`. Then one of three things happens:
  - the CPU swizzle `0x16F7100` (XGCreateTextureComputer, mip by mip);
  - a committed path at `0x193E1B4`;
  - a **pre-tiled in-place path** (`[tex+0x44] & 0x10`, branch at
    `0x193DF59`), which only computes the layout and calls device `0x428`
    over memory it is given.
- **Streamed textures are created over the pages they were loaded into.**
  - The streamed constructor `0x325090` (callers `0x51E4180`, `0x325060`)
    may lower the mip count until the texture fits, then calls `0x193DE10`
    in place.
  - DirectStorage is a plain file device (`0x28C9460`; reads `0x28C8BE0`
    and `0x28C9CD0`; factory at `[0x78F5E78]`, made in `0x1D8E4D0`).
  - The CPU swizzle is used only for linear sources: water and river
    reflections and "DownloadedTexture" (`0x979C40`), and `0x3441F0`.
- **Texture memory ownership.** Bit 4 of `[tex+0x10]` means "owns its
  memory". A placed (streamed) texture frees only its resource and its SRV
  slot, because its pages belong to the streaming pool, which reuses them
  at once.
  - Destructors: `0x4FB0460` and `0x34BEB0`.
  - Owned memory is freed through `0x1086B0` (nothing if it is in the
    ring), then `0x2472EF0` / `0xBFAE70`.
  - The pool's own allocate and free functions were not found.
- **Graphics pipelines:**
  - `0xB5A5D0` looks them up (a CityHash64 key in the map `0x75D5B20`).
  - On a miss, the compile runs on a job or inline in `0x2479760`. That path
    tries the title's pipeline cache first (`[0x75DDB90]`,
    ".d3d12PipelineCache"), then calls device `0x2B0` (a stream PSO).
  - Compute pipelines: `0xF9F650` and `0x247FD30` (a library first, via
    device `0x218`).
  - Root signatures are made by `0xFA09F0`, 106 at run time.

**P4.3 Descriptors (layer 1's ground truth)**

- **Main CBV/SRV/UAV heap object `0x75E7378`.**
  - Built through `0x5CABB00` over title-reserved memory `[0x75DF188]`.
  - Its fields hold the CPU start and end, the stride, and the GPU minus CPU
    delta (`[0x75E73B0]`).
- **The heap spans three regions:**
  - A (descriptors);
  - B (more descriptors);
  - the **constant ring C**.

  So ring pointer + delta is a shader-visible address, used for descriptor
  tables, root CBVs and root SRVs.
- **Other heap objects:**

  | Object | Heap |
  |---|---|
  | `0x75E73C0` | visible samplers |
  | `0x75E7408` | staging samplers |
  | `0x75E7450` | RTV, 4,096 entries |
  | `0x75E7498` | DSV, 2,048 entries |

  The increment is `[0x75E7000]` (32). The staging-to-visible sampler
  distance is `[0x75E7010]`.
- **Free lists.** A free slot's first dword is the next index. The head is
  index | tag << 32; only a push advances the tag. They are lock-free and
  can run on any thread.
  - Main list: pop `0x55AC240` (stub `0x6DE60`, 28 sites); push `0x4FB0580`
    (thunks `0x4FB0570`, `0x108670`); built by `0x555E340`; globals
    `0x75E74E0`..`F0`.
  - RTV: pop `0x2474350`, push `0x47C960`.
  - DSV: pop `0x24743C0`, push `0x56C2F20`.
- **Creation wrappers:**

  | Address | Creates |
  |---|---|
  | `0x164EE0` | SRV |
  | `0x4ECC800` | texture SRV, via slot `0x230` |
  | `0x16475F0` | UAV |
  | `0xCC2960` | RTV |
  | `0x14A6940` | DSV |
  | `0x12B9800` | sampler |

  The flush `0x4ECC830` runs after a write: a `clwb` for CBV/SRV/UAV, and
  CopyDescriptorsSimple for samplers.
- **Writers that bypass the wrappers:**
  - placed buffer SRVs `0x4D9DCE0` and `0x4E32500` (**the per-frame churn:
    about 2,600 a frame**);
  - ring SRV `0x4D9F200`;
  - CBV records `0x4DA8E70` and `0x4E6D0A0`;
  - ring CBVs `0x4D9F510` and `0x4EECCB0`;
  - table copies `0x4FD2B50`, `0x4FD2BF0`, `0x4FD2C60` and `0x555EB70`,
    plus the scratch SRV copy `0x4E31BB0`;
  - ring-table fills `0x4D9EFC0` and `0x4EEC8D0` (ymm copies, always raw).
- **The `[device+0x18]` byte.** When it is non-zero, copies go through
  CopyDescriptorsSimple. When it is zero, raw 16-byte CBVs and xmm copies
  are written instead.
- **The title never turns a handle into a bindless index at run time**:
  everything goes through tables. The only CPU reads of descriptor memory
  that are not 32-byte copies are the free lists' next-index loads.
- **Census, per frame:**
  - about 4,300 placed SRVs, 2,100 CBVs and 3,700 descriptor copies are
    created **again every frame**;
  - 1,396 direct Dispatch calls (reached by tail jumps from `0x56A20` and
    `0x13E340`);
  - 2,124 ExecuteIndirect calls.

  [P:rhi-map §6.1, §9, §10, §11.1, §12.1]

**P4.4 The constant ring (the main CPU→GPU stream)**

- **Layout.** It is carved in `0x1E86440` (sized by `0x5C5FF00`) from one
  XMemVirtualAlloc that holds, in order: region A, region B, the ring, and
  two more regions (`[0x75DF148]`, `[0x75DF150]`). The default is 32 blocks
  of 256 KiB = 8 MiB.
- **Globals:**

  | Global | Role |
  |---|---|
  | `[0x75DF140]` | CPU base |
  | `[0x75DF138]` | GPU base |
  | `[0x75DF1B8]` | block base, set by `0x247AC20` |
  | `[0x75DF1C0]` | node table, 0x58-byte nodes |
  | `[0x75DF108]` | a buffer resource over the ring and the two regions after it |

- **Allocation:**
  - Contexts take whole blocks (`0x5C280` / `0x4E9B480`) and bump down
    within them (`0x4D9D990`). The allocators are `0x4D9F3E0` (graphics)
    and `0x4E32420` (compute).
  - The slow path `0x49B0` uses a shared pressure word `[ctx+0x12198]` with
    a cross-thread handshake. Who sets its bit 25 was not found.
  - A block is recycled once its fence token has passed (`0x4DAD000`,
    which never blocks).
- **What lives in it:**
  - per-draw constants (`0x378C0` via the thunk `0x4E3D460`, 199-271
    sites; compute `0x4C100`);
  - per-draw descriptor tables;
  - root-SRV structured data (`0x517A290`, 70-81 callers);
  - indirect argument records;
  - texture-copy staging (`0x4F4210`).
- **Every function that depends on the ring's base or delta is listed** in
  their §7.4 and §11.2.
- **Their relocation design (not built):**
  - set the CPU base to host upload memory and the GPU base to its address;
  - keep the delta consistent;
  - patch the copies (`[0x75DF0E8]`, `[0x75DF120]`, `ctx+0x126B8`/`0x126D0`).
- **Blockers they list:**
  - descriptor tables live in the ring;
  - the inline root arguments carry 32-bit addresses;
  - the ring's resource also spans the two later regions;
  - the ring must never be written by shaders.
- **Measured cost today:** 120-170 ms a frame of waits in NVIDIA base, because
  the ring sits in a 174 MB heap the layer treats as shader-writable.

**P4.5 Recording, threads, barriers**

- **Per-context object.** The main list is at `[ctx+0x127C8]`, made lazily
  by `0x188430`. The compute list is at `[ctx+0x12348]`, made by
  `0x2474A90`. The dirty bits are at `+0x20`.
- **Flushes and draws:**
  - graphics draw-state flush: `0x32520` (6 KB);
  - root-argument flush: `0x32130`;
  - compute flushes: `0x248C2A0` and `0x248C6B0`;
  - draws: `0x248CE00`, `0x248D000`, `0x248D1B0`, `0x248D350` and
    `0x248D500`;
  - indirect dispatch: `0x248CA90` (111 callers);
  - mesh dispatch: `0x248CD20`.
- **ExecuteIndirect signatures:**

  | Global | Kind | Stride |
  |---|---|---|
  | `0x75E75D8` | DRAW | 16 |
  | `0x75E75E0` | DRAW_INDEXED | 20 |
  | `0x75E75E8` | Xbox mesh, argument type `0x69` | 12 |
  | `0x75E75F0` | DISPATCH | 12 |
  | `0x75E75F8` | standard DISPATCH_MESH | 12 |

- **Queues and threads:**
  - One DIRECT queue (`0x8759FF8`); no async compute, no copy queue.
  - Five "Subrender" workers (entry `0x43C4140`) each own a 0x47AC0-byte
    context in TLS.
  - The submit thread is `0x2481E90`.
  - Closed lists are queued by `0x2A42D0`.
- **Texture state tracker `0x4DBCE00`** (640 callers). Per-texture records
  live at `[0xA943AC0][id−1]` (the id is `word[tex+0x12]`), with a {state,
  epoch} column per context. The resolver at list close puts a fix-up list
  on the default context `0x75DEFE8`, in front of the list it fixes.
- **Inline packets.** The packet formats and the list's flag bytes are
  documented in §8.1.
  - They note that the root-header tables start at `list+0x144`/`+0x344`,
    and that the pipeline copy ends at `+0x564`.
  - **A comment in our `d3d12_xs.c` already names `+0x344` and `~+0x564`.**
- **Free per-draw hook point.** The pre-draw callback at `ctx+0x122C0`/`C8`
  is empty in normal runs.
- **Per-pass control.** The phase setter is `0x369A50` (60 sites). Phases
  62-80 are the main scene, under `0x15B4AB0`.

**P4.6 Other title addresses**

- Visual-settings `GetFloat`: `0x501ACA0`.
- Hang watchdog quit flag: they poke `0x71B6330` = 1. **This differs from
  NVIDIA fork's bit 0 at `0x71B6340`** (F4). It is unresolved which one
  is the flag; both writers check the bytes first.
- Pool table: `0x6186250`. Out-of-memory `int3`: `0x22106E0`, reached from
  `0x2219650`.

### P5. Measured results and known problems

- **Layer 1 (descriptors)** works and is checked:
  - 11 functions replaced and 14 wrapped;
  - 449 changes a frame, all notified;
  - no faults, and the picture is as before.

  But **no frame-time gain is published**: the plan expected about 20 ms a
  frame of CPU from no longer scanning heap pages. It stays off by default.
  [P:b48a006, f4ed802]
- **Layer 2 (texture state tracker):**
  - 7.1 million calls, 0 mismatches;
  - 16,134 calls (0.4 %) not judged, because the model wrote outside the
    planned write set.

  With it on, the title's white flash at a bright cut lasts about 430
  frames instead of one. So it is **off, cause unknown**. [P:974deee]
- **Shadowing must run before the list calls are deferred.** It was invalid
  with list translation moved to the layer's threads
  (`REFERENCE_THIN=1`), so all list-driving models looked wrong. [P:0a9afef]
- **The process heap census costs about 30 % in frame time** (451 against
  345 ms), so it is for diagnostics only. [P:ee65aa8]
- **Open, by their own account:**
  - who sets the ring's pressure bit;
  - where the readback rings are read (`0x5121690`);
  - the streaming pool's allocate, free and reuse functions;
  - which threads pop and push descriptors.

### P6. Applicable to VIspot (ranked against our strategy)

1. **Allocator choke points for informed placement (the main payoff).**
   - Every GPU buffer and texture passes `0x2474690`, which sees size and
     the flags that pick the heap, with only 3 call sites. The callers'
     objects show the purpose:
     - `0x6DC20`: the buffer's usage word and CPU address;
     - `0x193DE10`: the texture's pre-tiled bit and ownership bit.
   - Streamed textures are created **in place over loaded pages**, with no
     CPU re-read found. Dynamic and procedural ones go through the CPU
     swizzle `0x16F7100`.
   - **Next step for us:** a byte-checked wrap of `0x2474690`, or of its
     two callers, that only *records* (purpose, size, address) into our
     allocation map. Then measure which classes the CPU really touches,
     before moving anything. Call counts are creation-rate only, so the
     hook cost is negligible.
2. **The constant ring is the per-frame CPU-written stream to put in
   ReBAR.**
   - It is 8 MiB (32 × 256 KiB) inside the main descriptor heap, with one
     CPU→GPU delta. Its globals and every user are listed (P4.4).
   - It must be **split from descriptor regions A/B**: their layer 1 splits
     the heap at `[0x75DF188] + [0x75DF190]`.
   - Relocating it to host-visible device memory removes a copy and a
     shader-writable-heap wait (120-170 ms a frame in NVIDIA base).
   - Its blockers are concrete: 32-bit inline table addresses, descriptor
     tables inside it, and a resource that spans two later regions.
   - Measure our ring traffic first (bytes a frame, faults on its pages).
3. **Descriptor-writer notifications instead of `GetWriteWatch` on our
   title heaps** (`shims/d3d12_xs/descriptors.c` write-watches and
   rescans). The writer list is complete and validated by check mode.
   About 6,400 views are created again every frame (plus 3,700 copies): placed buffer SRVs
   `0x4D9DCE0`/`0x4E32500`, CBVs and copies. Adopt it only with our own
   check mode (watch authoritative, count escaped writers), and keep the
   watch on the ring part. The gain is unmeasured even there: measure our
   rescan cost per frame first.
4. **Readback rings tolerate three frames of latency, without a fence.**
   Download-on-fault can be deferred or batched for those buffers (find
   their objects through `0x1ADC2C0` / the factory `0x1D40F90`). This also
   bears on our CPU-waits-on-GPU settles: their 130 ms a frame
   "title memory read" wait (P3) is likely one of these.
5. **Do not wrap title memory as a GPU heap in place.** On Windows it
   works only for whole committed views, pins the pages, and reads at
   3.1 GB/s. The Linux analogue (`VK_EXT_external_memory_host` over title
   pages) is likely to share the "whole aligned region, pinned, slow over
   PCIe" limits, so test before designing around it.
6. **Do not shrink the title's pool budgets** (`0x6186250`): the title
   breaks at `0x22106E0` within seconds. The pools cost only touched
   pages anyway.
7. **Method worth copying in our own code:** byte-checked sites with an
   all-or-nothing install, a shadow/check mode for each replaced function,
   and a call census by (slot, return address). These are what "only hooks
   with a measured win" needs. Implement them clean-room (C or Rust in
   `d3d12_xs`).
8. **Low priority:**
   - On low-VRAM PCs, the FSR 4 INT8 network costs ~200 ms without DP4A
     (not our 3050).
   - Half-size textures and the render-target reserve fixes did not help
     where RAM paging dominated.

---

## Q. Low-memory fork (read 2026-11-29)

`Low-memory fork author/Low-memory fork` @ `d8d83288` [Q]. **License: GPL-3.0-or-later**
(the LICENSE file is GPL-3.0; the README says "or later", as Reference Loader does).
Facts only. No code, tables or binaries were taken.

### Q1. What it is

- **Lineage.** It is not a GitHub fork, but its history is
  `NVIDIA fork author/NVIDIA fork` (section F) on that repo's 2026-11-28
  base (`4ace48e8`). It ports in parts of NVIDIA base author/NVIDIA base
  0.2.0-pre.5 (`e8e46693`) and v0.8 (`0f34af7c`), Community branch's AMD fork's
  output-size patch (`1a1247a3`), and only NVIDIA fork's shader
  translator from `e1f2eb6` (`27e9771e`). The author took the translator
  alone because upstream's whole update "held about 2.3 GB more shared GPU
  memory and lost the device in 3 of 4 runs" on 16 GB.
- **Goal.** To make Reference Loader run on 16 GB of RAM with a 6 GB NVIDIA card.
  It is a set of measured switches plus four small code changes, not a
  redesign.
- **Activity.** Repo created 2026-11-28. There are 23 author commits from
  2026-11-27 to 2026-11-29, one release `v2026.11.28` ("work in
  progress"), 9 stars and no issues. The commits are co-authored by
  Claude Code.
- **Hardware.** One laptop only: i7-10750H (6 cores), RTX 2060 Mobile
  6 GB (Optimus), 16 GB RAM, NVMe, Windows 11. It uses the Series S
  profile at 720p output with DLSS Quality (853x480 render).
- **Claimed results.** The README status table, 2026-11-29:
  - It reaches the menu, the opening cutscenes, the prison scene and the
    open world, including the Gone Fishing mission on video.
  - Prison scene: **10-12 fps** (85-105 ms a frame), and 3-9 fps in a new
    scene's first 2-4 minutes.
  - Open world: **5-11 fps**, mostly 8-10, and 5 while an area streams.
  - **53 minutes** of open world without a crash, played by hand.
  - Upstream settings on the same laptop: about 3 fps, black walls, and a
    crash after 2-16 minutes.
  - Same scripted route against NVIDIA fork as shipped: 10.2 fps with
    76-97 % of the picture drawn, against 7.6 fps with 4-17 % drawn.

### Q2. Memory and VRAM on weak hardware

- **The binding limit on 16 GB is Windows' shared GPU memory, not RAM.**
  Shared GPU memory is the system RAM the card may use, half of RAM
  (budget 7,423 MB here). The layer keeps its *copies of title memory*
  ("windows") there, and when the shared budget fills, the **device is
  lost**. Their main finding: anything that shrinks those copies helps
  more than anything that saves CPU or GPU time.
  - Card memory peaked at 4.75 GB of a 5,187 MB budget.
  - Shared memory averaged 4.1 GB in the prison and 3.5-4.7 GB in the open
    world, with a 7.0 GB peak while an area loads (7.7 GB and a lost device
    on the older grid).
- **Window grid** (`REFERENCE_WINDOW_KB=64`, `REFERENCE_WINDOW_TAILS=1`;
  lossless).
  - A window is a whole host buffer of the 4 MiB cell, however little of
    it is read. They measured 803 windows holding 3.3 GB where everything
    ever asked for lay in 1.6 GB.
  - Cutting windows on a finer grid, for asks that have a length, gave
    these shared-memory averages: 4 MiB→512 KB cut window copies from 3.1
    to 2.2 GB, and 512→256→128→64 KB gave 4.79→4.50→4.24→4.08 GB. Frame
    rate stayed the same. **This is what stopped the open-world crash**
    (`a7915544`).
  - Root views have no length, so their windows keep the 4 MiB grid.
  - "Tails" start such a window at the ask's 256 KiB step instead of the
    cell base. In one run 513 of 782 windows (2,052 MB) were length-less,
    and only 1,988 of 3,236 MB were ever copied.
  - [Q:`crates/reference-gpu/src/shadow.rs` doc on `window`/`reach`/tails]
- **Window reach** (`REFERENCE_WINDOW_REACH_KB`; a correctness fix that
  costs memory).
  - The title binds each mesh's vertex block as a **length-less root
    view**, and its streams lie megabytes apart: positions, then normals,
    UVs and part numbers. The longest stream offset seen was 2.4 MB.
  - A window that ended at its cell read zeros past it. The result was
    stretched triangles, missing panels on vehicles and missing decals.
    One frame had 3,613 such views, 4 of which crossed the line.
  - Upstream reads 2 MiB past the cell (`182a4dda`). Lite uses 512 KB,
    which costs about 0.5 GB. The full 2 MiB ran the shared memory out on
    16 GB.
- **Window eviction** (`REFERENCE_WINDOW_EVICT=1`, Lite's own, `cfeba40c`;
  lossless).
  - Above 85 % of the shared budget, it puts idle windows' descriptor
    slots back to null if a draw re-creates those slots by itself. It
    works down to 75 %, at most 256 MB a pass.
  - In the open world it frees only 0-3 MB a pass, because the heap's
    per-frame pass over buffer views keeps nearly every window alive. It
    is kept as a last guard.
- **Render-target reserve** (`REFERENCE_CARD_ROOM_FOR_TARGETS_MB=1024`;
  lossless).
  - Upstream keeps 3,072 MB of VRAM free for targets not yet made. It
    releases that only after the targets reach half the reserve and stop
    growing for 20 s.
  - At 720p the targets never reach 1.5 GB, so the reserve is never
    released. Textures then wait forever with 1 GB of card free: **black
    walls**.
  - With 1,024 MB, textures on the card went from 1.3 to 1.9 GB and the
    walls were textured. This is a sizing bug: the reserve should scale
    with the measured target peak, not be a constant.
- **Texture pool off** (`REFERENCE_TEXTURE_POOL=0`; lossless). Upstream's
  64 MB pooled blocks held about 1 GB of shared memory and 700 MB of VRAM
  in partly used blocks.
- **Texture room** `REFERENCE_TEXTURE_ROOM_PERCENT=90` lets textures use the
  room the steps above freed.
- **Upstream's memory stack on** (`REFERENCE_SLOT_EVICT`,
  `REFERENCE_ALLOCATOR_TRIM`, `REFERENCE_BUDGET_PACK`). This means slot
  eviction (F2), renewing old command allocators, and packing small
  buffers. Process memory fell from 19.3 to 17.5 GB, and the shared peak
  from 6.35 to 6.1 GB.
- **RAM footprint: no, it does not fit in 16 GB.** The process holds
  **17.5-23 GB**. Windows pages to the SSD, and new areas load slowly for
  minutes. The README says 32 GB helps most. It gives no pagefile figure
  beyond relying on Windows paging (compare F3: the 3060 Ti needed a
  pagefile to pass the commit limit).
- **Changes that lower visual quality** (marked **[Q-loss]**):
  - **720p output with DLSS Quality** (`REFERENCE_OUTPUT=1280x720`, render
    853x480): card peak 5,154→4,571 MB at the same fps. DLSS alone took
    5.7→9.5 fps. **[Q-loss]**
  - **Series S profile**, which has lower title-side settings.
    **[Q-loss]**
  - **No ray tracing.** A screen-space ambient stand-in is used, and
    shaded walls are dark. `REFERENCE_AMBIENT=<level>+<floor>` (`5f40f96f`)
    adds a floor light, which changes the look and is off in the launcher.
    **[Q-loss]**
  - **Window reach of 512 KB instead of 2 MiB.** Meshes whose streams lie
    more than 512 KB past the window can still flash stretched for a
    frame. **[Q-loss]** (a correctness trade)
  - Everything else above is lossless memory accounting.
- **Tried and dropped:**
  - `REFERENCE_LEVELS_ON_DEMAND`: no gain.
  - Faster texture staging (120 ms): ran out of shared memory.
  - DLSS Ultra Performance: flicker.
  - Community branch's renderer ports: less CPU time, but their pinned memory
    crashed earlier.
  - `REFERENCE_INPLACE=1`: **only 166 windows (147 MB) could be opened in
    place. The other ~8,900 lie in the title's page pool**, a view of a
    reserved section, which the host refuses. This is a new count that
    adds to P5's in-place failure.

### Q3. Performance techniques

- **Pipeline compile priority** (`REFERENCE_PIPELINE_LOWEST=0`;
  `pipeline/make.rs:583`). On 6 cores, compile threads at lowest priority
  starved, and hundreds of pipelines stayed "being made" (drawn black).
  Running them at normal priority fixed it.
- **Pipelines built ahead are mandatory.** `Reference Loader.exe warm --jobs 6`
  takes up to an hour on 6 cores and is resumable. It runs after one play
  to the first scene, which records the pipeline book. Without it, most of
  the first world load is drawn black. This matches our `vispot
  precompile` design.
- **Fault path without `VirtualQuery`** (NVIDIA base v0.8 port, `0f34af7c`,
  `watch.rs` ~1040-1150).
  - A write fault that waits for another thread's unprotect of the same
    block used to ask `VirtualQuery` whether the page was writable yet. In
    a cutscene that took 0.3-0.4 ms a call, 35-46 calls a frame, 11-15 ms
    a frame: the query waits behind the address-space lock that the other
    fault's `VirtualProtect` holds.
  - An "opening" bitmap now answers the question. NVIDIA base measured the
    fault handler's time at 29-30 → 7 ms a frame.
  - It is lossless, and relevant to our page-protection coherency design.
- **Plane uploads without the mapping lock** (`texture.rs:1200-1210`).
  - A texture plane's upload first reads without the runtime's lock on
    physical mappings, and retries under the lock only if a page is
    missing.
  - The submit thread had waited behind the title's
    `XMemMapPhysicalPages`, 85-375 calls a frame while streaming: 19
    waits and 4.9 ms a frame.
- **What limits fps** (their measurement):
  - The GPU is busy 98 % of a frame, and the title's own commands take
    about 58 ms of it (timed per command).
  - The laptop GPU sits at its 84-85 °C thermal limit, running at 1,700
    instead of 1,965 MHz.
  - Once a frame the CPU waits for the GPU before reading memory a shader
    may have written, so they take turns. This is the same settle as P5's
    130 ms.
  - Busy scenes have 6,000-12,000 draws a frame and run at 5-9 fps.
  - A release build without diagnostics showed no gain.
- **Wave64 on 32-lane NVIDIA.** On the 2060, no pipeline is refused since
  upstream (2026-11-28) runs the title's 64-lane compute on 32-lane waves.
  The translator port also widened the trees' instance culling on 32-lane
  hosts; before that, trees and bushes showed only up close (`27e9771e`).
- **Streaming.** No new mechanism. The open-world stalls (3-5 fps for a
  minute or two) coincide with shared memory reaching 7.0/7.4 GB.

### Q4. Title addresses not in our notes

Source: `crates/reference-loader/src/resolution.rs` (Community branch's, carried by
`1a1247a3`). These are image offsets for v1.0.2.1. The five byte-checked
patch sites were **compared in memory with our dump: 5/5 match** (nothing
was kept).

- **The settings apply function is `+0x22434a0`.** It is already in D as
  the frame-rate path. At `+0x224352b` it passes the settings'
  width/height (live settings object `+0x204`/`+0x208`; the 1920x1080
  defaults sit at `+0x5b37a20`) to the **only screen-size writer
  `+0x2478130`**. The screen width/height globals are `+0xa9438cc` and
  `+0xa9438d0`. When the height changes, it calls `+0xd8c3a0`.
- **Back buffers** are made at `+0x247ad10` (callers `+0x501f4a0`,
  `+0xcc2780`), through the copy `+0x5eb24f0` makes (`+0x75e6fe0`).
  - Their pool is 64 MB on Series X and 82 MB on Series S.
  - At `+0x247af25`, an `int3` fires unless less than 2 MB of the pool is
    left over. The pool is sized for 3840x2160, so any other output size
    trips this check. Our launcher must not change output size by
    settings alone, or it will hit this.
- **The display-mode list is the title's own** (`+0x5a38910`, table
  `+0x615c0c0`): 1280x720, 1664x936, 1920x1080, 2560x1440 and 3840x2160 at
  60 Hz. It is not DXGI's, so the output modes we report do not change it.
- **Readers of the settings after apply:** device parameters `+0x1e0fb30`
  (already in D) and render size `+0x7b4e10`.
- **Upscaler picker `+0x7e93f0`.** It returns 6 (the title's own upscaler)
  or 7 (FidelityFX; Series S with a flag).
  - Render size: `+0x7e92f0` calls the upscaler's `+0x50` method.
  - The title's own scale is applied at `+0x7e9440`, from an object
    field `+0x90` set to 2/3 at `+0x28f1e78`.
  - FidelityFX's scale is at `+0x28ef680`: 1.0 on Series X and 2/3 on
    Series S.
- **Trap.** Forcing the FidelityFX scale to 0.5 on Series S made the
  jitter phase count 0. The title divides by it at `+0x28f03e8` and dies
  49 s in.
- **Shipping FSR4 refuses a 720p output.** On Series S without DLSS, the
  title then exits.
- These sites are not in rhi-map.md or section P, which cover allocators,
  rings and descriptors, not presentation size.

### Q5. Known problems and measured numbers

- RAM: 17.5-23 GB held on a 16 GB PC, with paging and slow loads.
- Shared memory reaches 7.0/7.4 GB for a minute or two on area loads, and
  fps drops to 3-5 then. With the 512 KB grid, the open world crashed after
  10-13 minutes (device lost).
- Dark shaded walls (no RT, stand-in ambient). Occasional one-frame
  stretched meshes beyond the 512 KB reach.
- Busy areas: 5-9 fps. The thermally limited GPU is the open-world ceiling.
- Translator-only update: 6.8→6.9 fps, +0.5 GB shared memory, and 21
  minutes without a crash, peaking at 6.1/7.4 GB.
- Pipeline warm: up to about 1 hour on 6 cores.

### Q6. Applicable to VIspot (ranked; RTX 3050 6 GB laptop, 15.6 GB RAM, no default quality loss)

1. **Budget the system-RAM side of the GPU, not just VRAM.**
   - Their crash class on 16 GB is the *shared* (system) GPU memory
     filling, not VRAM. Our analogue is host-visible/aliased system memory
     on a 15.6 GB machine. NVIDIA on Linux does not demote (F2), so
     overflow is worse for us.
   - Track `VK_EXT_memory_budget`'s host heap alongside the device-local
     heap. Budget our imported/aliased runs and staging against it, and
     test the open-world streaming peaks (their +3 GB transient) as a
     gate. Lossless.
2. **Never size copies or imports at a coarse granule.** Their 4 MiB→64 KB
   change saved about 0.7 GB average and ended the crash. Whenever we must
   copy rather than alias (textures, detile staging, anything not
   importable), size it to the bytes asked for plus a known reach. Where we
   import, the import granule is our equivalent, so check that our
   `VispotXMemMappedRun` imports do not pin more than the touched runs.
   Lossless.
3. **Length-less root views read up to about 2.4 MB past their start**
   (mesh vertex blocks with distant streams). Our VA translation
   (`mem_translate_va`) and any bounds we give root/raw views must cover
   the whole mapped run, never a cell or page cut. Otherwise we get the
   same stretched-triangle bug. Correctness, no loss.
4. **The fault path must not call `VirtualQuery`/`VirtualProtect`-adjacent
   queries under contention.** For our page-protection coherency design,
   keep per-block state in our own atomic bitmaps. Wine's `virtual_mutex`
   serialises these calls just as Windows' address-space lock does. Their
   measure was 11-15 ms a frame removed. Also read pages for uploads
   optimistically, without holding our mapping lock against the title's
   `XMemMapPhysicalPages` (4.9 ms a frame). Lossless.
5. **Scale any VRAM reserve to the measured render-target peak.** A
   constant reserve sized for 12-24 GB cards starves textures on 6 GB
   (black walls). For `d3d12_xs`, derive reserves from budget and observed
   target peaks, never constants (this is also an AGENTS.md rule).
   Lossless.
6. **Avoid big pooled blocks on small budgets.** Their 64 MB texture blocks
   wasted about 1 GB of shared memory and 0.7 GB of VRAM. Prefer exact or
   small sub-allocation when the budget is under about 8 GB. Lossless.
7. **Pipeline compile threads must not run at lowest priority on few
   cores.** Run `vispot precompile` before launch, resumable, as they
   require. Runtime-miss compiles need normal priority with a bounded
   thread count from `available_parallelism()`. Lossless.
8. **Output-size facts for later (opt-in only).** The settings/screen-size
   path, the back-buffer pool `int3` at `+0x247af25`, the own display-mode
   table, and the FSR4 720p refusal are verified on our dump. Any
   resolution option we add must handle the pool check and must not touch
   the FidelityFX jitter scale (`+0x28f03e8` divide-by-zero). Lower
   resolution is a **[Q-loss]** and stays opt-in. The default stays the
   title's 1080p path.
9. **Do not expect 16 GB to hold the title** under a copying design
   (17.5-23 GB here, 13.5 GB title floor per F3). Our aliasing design is
   the lossless way under 15.6 GB. Keep counting the process's private and
   commit memory in every gameplay test.
10. **Low priority / not applicable:** DLSS, Series S profile, ambient
    floor, mouse-as-stick input (`538656c6`: average over about 60 ms and
    push past the dead zone, because the title polls the pad every
    100-120 ms at low fps). Note that idea only for `GameInput`, later.

---

## Sources

Reference HEADs read on 2026-11-27, with depth-1 clones and full history for
[1]:

- **[1]** `NVIDIA fork author/NVIDIA fork` @ `d12eb1b23da4`. Its tree is
  NVIDIA base's plus its own work. Paths:
  - `crates/reference-gpu/src/{queue.rs, list.rs, draw.rs, indirect.rs,
    texture.rs, descriptor.rs, descriptor/host.rs, device.rs, object.rs,
    port.rs, inplace.rs, frame.rs, compose.rs, streamline.rs,
    host/card_steps.rs, host.rs, pipeline.rs}`
  - `crates/reference-shader/src/{native.rs, io.rs, emit/mod.rs, emit/lower.rs}`
  - `crates/reference-formats/src/{bcpack.rs, xma.rs, xma/tables.rs}`
  - `crates/reference-hle/src/modules/{dstorage.rs, audio.rs, apu.rs}`
  - `crates/reference-loader/src/frame_rate.rs`
  - `docs/{findings.md, bug-journal.md, dlss.md, fork-ray-tracing.md,
    asset-policy.md, README-Water-fix author.md}`
  - Commits: `1d0fa87`, `35c1560`, `77e13a9`, `bacb402`, `45f6250`,
    `91df493`, `ee3fb52`, `3bab23c`, `13dca45`, `d2a8f03`, `f6db479`,
    `ca1d519`, `c96525d`, `7997a20`, `45e90f4`, `23925a4`, `9a6c829`,
    `51f1627`, `bf84134`, `6726920`.
- **[2]** `Upstream author/Reference Loader` @ `63bcca43c6a0`: the same `bcpack-tables.bin`
  (identical MD5 in all four repos) and an older `bcpack.rs`; issue #2753 on
  table provenance (open).
- **[3]** `Water-fix author/Water-fix fork` @ `3e573d2556ad`. Its `bcpack.rs`,
  `queue.rs` and `fork-ray-tracing.md` are identical to [1]. Pull requests:
  - #1189 (head `bcf984f`, open): Series S FidelityFX stand-in; no longer
    carries the plane blend.
  - #1081 (head `7f27af9`, open): two-plane compose and the static-sampler
    regression.
  - #927 (head `d4b786f`, open): d16 halves and the face network.
  - #1216: constant-buffer slot marks.
  - Issues #283 (mesh output size) and #93.
- **[4]** `NVIDIA base author/NVIDIA base` @ `9f8838b10960`: the base of [1]; README
  switches (`REFERENCE_PRELUDE_UPLOADS`, `REFERENCE_SHOW_NEW_LATER`,
  `REFERENCE_FRAME_INTERVAL_MS`).
- **[5]** `microsoft/silicon-rans` @ `2f6827d8a4e6` (MIT): `README.md` and
  `mdu_minirans.v`, the hardware rANS fragment format. Checked only for
  license and README facts.
- **[6]** `NVIDIA fork author/NVIDIA fork` @ `829188e96` (2026-11-29), read
  with history since 2026-11-26, including all of `d12eb1b23da4..829188e`.
  Paths:
  - `crates/reference-gpu/src/{resource.rs, pool.rs, texture.rs, host.rs,
    residency.rs, tiles.rs, alias_rt.rs, mesh_rest.rs, texback.rs}`
  - `crates/reference-formats/src/bcpack.rs`
  - `crates/reference-hle/src/modules/dstorage.rs`
  - `apps/reference/src/{play.rs, heap_budget.rs}`
  - `scripts/play-NVIDIA base.ps1`
  - `README.md`
  - `docs/{unified-memory-audit.md, windows-memory.md, linux-proton.md,
    troubleshooting.md, crash-addresses.md, findings.md, architecture.md}`
  - Commits are named inline in section F. Issues: #944, #1049, #1496,
    #609, #628, #1428.

- **[O1]** `Upstream author/Reference Loader` @ `63bcca43c6a0` (unchanged since [2];
  checked 2026-11-29). GPL-3.0. `README.md`.
- **[O2]** `Water-fix author/Water-fix fork` @ `368967f8fea2` (2026-11-28), with all 12
  commits in `3e573d2556ad..368967f`: `2eade68`, `9e90746`, `de57b01`,
  `6b3ce6c`, `368967f`, `cd93552`, `f299fba`, `8ddcf35`, `7353d14`. GPL-3.0.
  Paths: `crates/reference-gpu/src/{pool.rs, resource.rs,
  pipeline/sampler_order.rs}`, `crates/reference-shader/src/emit/water_tile_slots.rs`,
  `README.md`.
- **[O3]** `Radeon fork/Reference Loader` @ `4ad869278a34` (2026-11-27), GitHub fork of
  Upstream author (shared to `940d32f`). GPL-3.0. Paths: `README.md`,
  `BENCHMARK.md`, `crates/reference-hle/src/modules/xmem.rs`,
  `crates/reference-gpu/src/{texture.rs, watch.rs}`. Commits: `5f4c3df`,
  `bc3cd4b`, `921d8d3`, `ddb7332`, `76749ce`.
- **[O4]** `Patch launcher author/Patch launcher` @ `6fdf85a5f99d` (2026-11-29).
  GPL-3.0-or-later; `research/` GPL-2.0-or-later; name/logo reserved.
  Paths: `README.md`, `documentation.md`, `RELEASE_NOTES.md`,
  `native/patches/{0015, 0041, 0054, 0061, 0062, 0063}-*.patch` (base:
  Water-fix fork `f85101b`).
- **[O5]** `Merge fork author/Merge fork` @ `15779f8197fe` (2026-11-27). GPL-3.0.
  Paths: `README.md`, `docs/comparative-performance-hypotheses.md`,
  `crates/reference-gpu/src/watch.rs`. Commits: `c931d12`, `bd33acc`,
  `a13a719`, `911267c`, `1ca533d`, `6f99f75`.

- **[P]** `RHI branch author/RHI branch` @ `974deee3e` (branch `gtx970`,
  2026-11-29; `main` = NVIDIA base `9f8838b`). GPL-3.0. Read with all 22
  commits since `9f8838b`: `30438d1`, `3120ca7`, `1615746`, `c4dc198`,
  `ec60778`, `2c79c40`, `ee65aa8`, `95ea106`, `ceac9c2`, `5cab2c1`,
  `b2831c7`, `4466ab7`, `f600fc9`, `d13968b`, `40d914a`, `104a260`,
  `0a9afef`, `c81cecd`, `d2064f6`, `b48a006`, `f4ed802`, `974deee`. Paths:
  `docs/{rhi-map.md, rhi-replacement-plan.md}`,
  `README-GTX970-PLAN1-SMALL.md`, `README-GTX970-PLAN2-BIG.md`,
  `crates/RHI branch/{README.md, src/lib.rs, src/descriptor_flush.rs}`,
  `crates/reference-gpu/src/{census.rs, alloccensus.rs}`,
  `crates/reference-hle/src/modules/xmem.rs`,
  `crates/reference-loader/src/prepare.rs`,
  `apps/reference/src/native_1440p.rs`. The hook sites' expected bytes were
  compared in memory with our dump (29/29 match) and not kept.

- **[Q]** `Low-memory fork author/Low-memory fork` @ `d8d83288` (2026-11-29). GPL-3.0
  (LICENSE), "GPL-3.0-or-later" per README. History based on
  NVIDIA fork's 2026-11-28 tree. Author commits read: `7bed3f41`,
  `1a1247a3`, `5f40f96f`, `2ae37e8d`, `4ace48e8`, `cfeba40c`, `f1ab73e9`,
  `a7915544`, `8513da3d`, `e8e46693`, `538656c6`, `27e9771e`, `0f34af7c`,
  `d8d83288`; upstream `182a4dda`. Paths: `README.md`, `Play-Lite.cmd`,
  `crates/reference-gpu/src/{shadow.rs, watch.rs, texture.rs, resource.rs,
  pool.rs, inplace.rs, descriptor.rs, pipeline/make.rs}`,
  `crates/reference-loader/src/resolution.rs` (its five byte-checked sites
  were compared in memory with our dump, 5/5 match, and not kept).

Nothing was copied from these repositories. The clones were removed after
reading.

## R. Wine memory fork author/Wine memory fork (GPL-3.0, read 2026-12-01; facts only, no code copied)

Source: `Wine memory fork author/Wine memory fork` (README; `crates/reference-hle/src/modules/dsp.rs` comments).

- **What it is:** Reference Loader on Linux with an AMD card (RX 9070 XT, Mesa RADV patched) mapping the title's memory directly into the GPU like the console's shared memory, so nothing is copied per frame. Reports ~44 fps at 1080p (Series X profile, ray tracing off). AMD/RADV-specific: the memory-mapping approach does not transfer to the NVIDIA driver.
- **Audio DSP (`chad.dll`) contract**, per its notes:
  - The title connects once with a memory block, activates streams, and submits one command per audio block (gains, input buffer, output buffer).
  - Activation returns a **status block**: word 2 (second dword) = ticket of the last completed command, word 4 = its result. The title checks it one block later and treats a command not yet completed as an overrun.
  - Its implementation completes every command at submit time. It does not compute the DSP transforms (the hardware's partitioned frequency-domain impulse-response layout is unknown): short convolutions (e.g. the phone-speaker voice effect) pass the input through, amplified; other outputs are silence, so reverb returns are dry.
  - Relevance: our `XDspSubmitCommand` stub returned success without completing anything; the title then read a NULL completion at the first story cutscene (analysis/story-loading.md section 12.5).
- **Other settings worth noting:** prepares every pipeline from the dump before the first launch (~6 GiB cache, resumable); optional skipping of one-shot Bink movies (off by default).

## S. 4 GB GPU fork author/4 GB GPU fork (GPL-3.0-or-later, read 2026-12-01; facts only, no code copied)

Source: `4 GB GPU fork author/4 GB GPU fork`. Read: the README, the commit list,
`docs/FORKS.md`, `Reference Loader.example.toml`, and part of `bench/nightlog.md` (German). The tree is a
snapshot of NVIDIA fork author/NVIDIA fork from 2026-11-28 (itself a fork of Upstream author/Reference Loader),
with ports from Whiplash-NVIDIA, NVIDIA base and others. It is Windows-native D3D12 (DLSS), not
Linux.

- **How far it gets (closest to our hardware).** RTX 3050 Laptop 4 GB, i5-12450H, 16 GB RAM.
  - It reaches open-world walking (parking lot, beach, harbour, streets).
  - 7-13 fps in the world at 1,400-3,500 draws/frame. The limit is CPU-bound command submission:
    descriptor sync, page mapping and the submit path.
  - Settings: Series S profile, DLSS Balanced (1113x626 -> 1080p).
  - Menus and loading run at 30 fps.
  - First start shows 1-2 fps and a black window for minutes while ~25,800 shaders translate.
  - For our goal: a mature D3D12 port on the same GPU class is CPU-bound far below 30 fps in the
    world. Our submit and descriptor path needs the same profiling before frame-rate claims.
- **Ray tracing** is off by default (`scripts\rt_off_hashes.txt`, `REFERENCE_BVH_MISS=1`, opt-in
  with `-RayTracing`). Compare our 62 skipped `image_bvh*_intersect_ray` dispatches: they keep it
  off and do not emulate it.
- **Wave size.** WaveSize-64 compute PSOs were rejected by the NVIDIA driver (32-lane hardware).
  Upstream translates to wave32 (`REFERENCE_HOST_WAVE=32`). Our translator already handles wave64
  by emulation; keep it.
- **Black faces and walls** were fixed by keeping the previous texture view until the new upload
  lands (`REFERENCE_KEEP_SHOWN=2`, `REFERENCE_KEEP_FULL`). Relevant to our texture residency path.
- **Dropped draws went to 0** once compute pipelines were built from precompiled console code
  (device method 0x218, from Whiplash-NVIDIA), i.e. that create path must be handled.
- **Memory.** With a 3.37 GB budget, the process held 14-18 GB (shared 5.3-6.1 GB) and paged.
  - Upload and scratch pooling (`REFERENCE_SCRATCH_KEEP` 256 MB, `REFERENCE_UPLOAD_POOL` max 128 MB)
    helped.
  - A spare-memory reserve under pressure (`REFERENCE_SPARE_FLOOR`) gave the largest gain
    (median 6.8 -> 8.1 fps).
  - Several memory options caused device loss (`REFERENCE_LEVELS_ON_DEMAND=1`,
    `REFERENCE_KEEP_RAM_GB=8`) and were left off.
- **Submission.** Joining at most 4 submissions as one, signalling the title sooner when the GPU
  finishes, and letting it run 3 frames ahead were each kept as small gains.
- **Root constants.** Putting constants in 256-byte CBVs (`PORT_CBV=1`) broke the scene (only
  671 of 14k fit) and was rejected.
- **Not mentioned anywhere:** GPU timeouts (TDR/Xid), robustness, or unbounded mesh-shader reads.
  Reference Loader also translates the console shaders (about 25,800 on first start), so it must resolve
  the same inline-V# / root-VA base addresses somehow. The read did not show how: its source
  would have to be read for facts.
