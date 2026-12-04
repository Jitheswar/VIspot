//! Binding contract between translated shaders and the host (`d3d12_xs` over
//! vkd3d-proton, or the test harness). Bump [`TRANSLATOR_ABI`] on any change.
//!
//! * **Push constants** (`PC_SIZE` bytes, compute stage):
//!   * `user_sgpr[16]` (u32 at offset 0): the RDNA2 user SGPRs, exactly as the
//!     Xbox driver would load them, except that GPU virtual addresses are
//!     *already translated* to Vulkan buffer device addresses by the host:
//!     root CBV/SRV/UAV VAs are BDAs; descriptor-table pointers are byte
//!     offsets into the shadow descriptor heap (`table_ptr = gpu_handle -
//!     heap_gpu_start`). Traversal modules keep 4-SGPR root V# addresses in
//!     title space because those SGPRs can also be supplied as root constants.
//!   * `table_window` (u64 at offset 64): buffer device address of the
//!     shader-visible shadow descriptor heap. Scalar loads whose base is a
//!     32-bit descriptor-table pointer (proven by the resource analysis) read
//!     `table_window + table_ptr + offset`.
//! * **Shadow descriptor heap**: 32-byte slots, slot index == vkd3d-proton
//!   bindless index. Buffer views hold an AMD V# in dwords 0..3 whose base
//!   (48 bits) is the *Vulkan device address* (CPU-side descriptor rewriting
//!   at `Create*View` time; no per-access translation in the shader),
//!   `num_records` = size in bytes, stride 0, `OOB_SELECT` = 3 (raw).
//!   Image views are referenced only by slot index.
//! * **Descriptor set [`SET`]** (bindless, `UPDATE_AFTER_BIND`, partially bound):
//!   [`BINDING_SAMPLED`] `texture2D[]`, [`BINDING_STORAGE`] `image2D[]`
//!   (format-less float), [`BINDING_STORAGE_U32`] `uimage2D[]` (R32_UINT,
//!   atomics). Image index = `(table_ptr + slot_byte_offset) / 32`.
//! * **Descriptor set [`SAMPLER_SET`]** (per pipeline, ABI 2): binding
//!   [`COMPUTE_SAMPLER_BINDING`] `sampler[]`, the static samplers in the order
//!   of [`crate::spirv::Emitted::samplers`] (the host makes them immutable
//!   samplers from the S# words). ABI 1 had them at set 0 binding 3, which a
//!   shared bindless set cannot hold per pipeline.
//! * **Non-2D compute images** (ABI 3): image slots of the table window hold
//!   `{slot index, class}` (as in graphics); 1D, 2D-array and 3D accesses use
//!   arrays of those types that alias bindings [`BINDING_SAMPLED`] /
//!   [`BINDING_STORAGE`] (descriptor aliasing), indexed by T# dword 0. The
//!   host writes each slot's view with its real view type.
//! * **Sampler tables / bindless sampler heap** (ABI 4, compute): a user
//!   SGPR that is the table base of a sampling instruction's S# (a `0x301`
//!   sampler-table binding, or, with no binding record, the title's bindless
//!   sampler heap; title CS keep it in `s11`, S# 16 bytes apart) holds a byte
//!   offset into the **sampler window** (`sampler_window` u64 at
//!   [`PC_SAMPLER_WINDOW`], its size in bytes at [`PC_SAMPLER_BYTES`]):
//!   [`SAMPLER_SLOT_BYTES`]-byte slots whose dword 0 is the slot index (the
//!   other dwords 0). Heap base = 0; a table = `slot * 16`. The shader reads
//!   the S# through that window (0 past its end) and samples with
//!   `sampler[dword0]` of set [`COMPUTE_SAMPLER_HEAP_SET`] binding 0
//!   (`sampler[SAMPLER_HEAP_SLOTS]`, one VkSampler per heap slot). The host
//!   learns those SGPRs from binding records `VR2_BIND_SAMPLER_HEAP` /
//!   `VR2_BIND_SAMPLER_TABLE`.
//! * **Graphics sampler window / table extents** (ABI 5): graphics (VS, PS,
//!   MS, hybrid layout) read S# the same way through the graphics sampler
//!   window (push constants: `sampler_window` u64 at byte 8, its byte size
//!   at byte 212, after the resource window size at 208): a
//!   table SGPR whose bit 31 is set holds `0x8000_0000 | byte offset` into
//!   it, with the same [`SAMPLER_SLOT_BYTES`]-byte slots (dword 0 = slot
//!   index), since the title steps S# by 16 bytes in every stage. The host
//!   writes `0x8000_0000 | slot * 16` for a `0x301` sampler table and
//!   `0x8000_0000` for a bindless sampler-heap SGPR (binding record
//!   `VR2_BIND_SAMPLER_HEAP`, now reported for graphics too). The C API's
//!   `vr2_table_bytes` reports per table SGPR how far the code's
//!   descriptor fetches reach, which sizes host copies of raw descriptor
//!   tables (title memory, not a heap).
//! * **Bounded table window / resource heap** (ABI 6, compute): the u32 at
//!   [`PC_TABLE_BYTES`] is the table window's byte size; a table-window
//!   descriptor fetch that would end past it reads 0 (0 = unbounded). A
//!   user SGPR the code uses as the base of run-time-offset fetches with no
//!   binding record (the title's bindless resource heap) is reported as
//!   `VR2_BIND_RESOURCE_HEAP` after every other binding; the host writes 0
//!   (the window base) there, so a 4-SGPR root V# span covering it cannot
//!   leave `0xffffffff` in it.
//! * **Typed buffer views** (ABI 7): `buffer_*_format_*` convert per the V#
//!   word 3 `FORMAT` (bits 12..18, gfx10 unified `BUF_FMT_*`) and apply its
//!   `DST_SEL`, as GFX10 does; sub-dword elements may sit at any byte
//!   address (`abi::MubufShape`). Hosts therefore write typed buffer views
//!   (Buffer<T>/RWBuffer<T>) as the console does: stride = element size in
//!   word 1, num_records = elements, the view's format, OOB_SELECT 0. Raw
//!   and structured views keep [`RAW_VSHARP_WORD3`] (FORMAT 32_FLOAT), which
//!   only dword loads use. Before ABI 7 the emitter read raw dwords for
//!   format ops and hosts wrote typed views with stride 0: every lane read
//!   element 0's dword (garbage loop counts: Xid 109, story-loading.md §12).
//! * **Root descriptor size** (ABI 8): for a 4-SGPR root descriptor binding
//!   (`VR2_BIND_ROOT_VSHARP`, kind `0x2` / `0x100`) set from a root VA, the
//!   host writes the raw V# `{va lo, va hi & 0xffff, size, RAW_VSHARP_WORD3}`
//!   where `size` is the byte size of the backend memory behind the VA
//!   (unknown: `u32::MAX`, or 65536 for a graphics root CBV), in compute
//!   and graphics alike. Buffer accesses
//!   (`buffer_*`, `tbuffer_*`, `s_buffer_load*`) through a V# the shader
//!   builds itself from that binding's address words (`{s(u) [+ c],
//!   s(u+1) [| stride bits]}`, any num_records / OOB_SELECT it writes) read 0
//!   / are dropped past `size` (`resources::RootBound`). Title mesh shader
//!   aa2a2ee0d26579bf builds such a V# with num_records -1 and reads at
//!   data-computed offsets; past the end of the root SRV's buffer the GPU
//!   hit unmapped memory (Xid 109, story-loading.md §12.13); 9,178 of the
//!   9,282 title mesh shaders, 1,026 VS and 46 CS build such V#s
//!   (`examples/smem_pointer_report.rs`). Before ABI 8 graphics hosts wrote
//!   65536 (CBV) / `u32::MAX` there.
//! * **2-dword root descriptor bounds** (ABI 9): compute push constants add
//!   `root_sizes[8]` (`u32` at [`PC_ROOT_SIZES`], bytes `96..128`, total
//!   [`PC_SIZE`] = 128). For any 2-SGPR root VA binding (`kind` `0x102` root
//!   CBV, or `0x100`/`0x103` 2-dword root SRV/UAV; `HwBinding::is_root_va2`),
//!   the host writes the backing byte size behind that VA into slot
//!   `user_sgpr / 2` (`0` or `u32::MAX` = unknown/unbounded). Non-overlapping
//!   2-register spans in `s0..s15` map injectively under `u / 2` for both even
//!   and odd `user_sgpr`. Buffer accesses through inline V#s built from those
//!   address words (`s_mov w2, -1`) are bounded to that size, closing both the
//!   `vsharp.root_cbv2` and `vsharp.root_srv_uav2` unbounded access classes.
//! * **Thread-count dispatches** (ABI 10): compute push constants add
//!   `thread_limit[3]` (`u32` at [`PC_THREAD_LIMIT`], bytes `128..140`, total
//!   compute push size was 144). `DispatchX` with
//!   `D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS` gives total thread
//!   counts per dimension (GDKX `D3D12XBOX_DISPATCH_FLAGS`); the console
//!   launches `ceil(n / group)` groups whose last group per dimension is
//!   partial. The host dispatches those groups and writes `n` here; each
//!   compute program clears from EXEC at entry every lane whose global
//!   thread id (`group id * group size + thread id`) is `>= n` in any
//!   dimension, so those lanes never execute (as the console never launches
//!   them), while barriers stay uniform. `0` = unbounded (ordinary dispatches).
//!   [`crate::spirv::Emitted::group_threads`] (C API `vr2_info.group_threads`)
//!   reports the console group size the host divides by.
//! * **Title VA map** (ABI 11): BVH compute modules use a per-recording
//!   control cell whose u64 points to the submission's immutable range table.
//!   Both pointers are Vulkan buffer device addresses. The table contains
//!   a u32 count, 4 bytes of padding, and
//!   `{title_lo: u64, title_hi: u64, device_base: u64}` records with increasing
//!   starts and exclusive ends. The end can extend into the next record.
//!   A null pointer or a request outside one range is an unmapped access.
//! * **VA diagnostics** (ABI 12): control-cell byte 8 holds an optional
//!   debug-record BDA. On a miss the GPU atomically increments its u32 count
//!   at offset 0. The first invocation writes the access size (u32 at 4)
//!   and title VA (u64 at 8). The host reads this after the queue fence.

pub const TRANSLATOR_ABI: u32 = 12;

/// Device address `s_getpc_b64` reports for byte 0 of a program's code image
/// (within the 48-bit V# base range, far from any real allocation). Loads
/// from `[CODE_VA_BASE, CODE_VA_BASE + code bytes)` read the code image the
/// module embeds, never memory.
pub const CODE_VA_BASE: u64 = 0xc0de_0000_0000;

pub const PC_USER_SGPRS: u32 = 0;
pub const MAX_USER_SGPRS: usize = 16;
pub const PC_TABLE_WINDOW: u32 = 64;
/// Compute loop diagnostics (0 = off): device address of a record that the first
/// invocation reaching 2^16 dispatch-loop trips fills: dword 0 = number of
/// invocations that reached it (atomic), 1 = host tag, 2 = [`DIAG_MAGIC`],
/// 3 = block (pc), 4 = trips, from [`DIAG_SGPR_DWORD`] s0..s103. Results
/// never change; a loop that ends by itself is only recorded.
pub const PC_DIAG: u32 = 72;
pub const DIAG_MAGIC: u32 = 0x4744_4956; // "VIDG"
/// Dwords `6..8` (byte offset 24, 8-byte aligned) of the compute `PC_DIAG`
/// record hold an optional `u64` BDA of the `VISPOT_ADDR_CHECK=1` control
/// block (`0` = off).
pub const DIAG_ADDR_CHECK_DWORD: u32 = 6;
pub const DIAG_SGPR_DWORD: u32 = 8;
pub const DIAG_RECORD_BYTES: u32 = 512;

/// GPU out-of-range device-address detector (`VISPOT_ADDR_CHECK=1`, diagnostic
/// runs only, off by default). Control block layout at `addr_check_va`:
/// - `+0`  `flag: u32` (0 = clean, set to 1 by GPU on any hit)
/// - `+4`  `hit_count: u32` (atomic total out-of-range accesses)
/// - `+8`  `active_off: u32` (byte offset from `addr_check_va` to active range
///   table; 0 = disabled). The active table starts with a 16-byte header
///   `{ range_count: u32, _pad: [u32; 3] }` followed by `range_count` sorted
///   non-overlapping `[lo: u64, hi: u64)` entries. Publishing a new snapshot is
///   a single 32-bit write to `+8`, so GPU shaders never see a torn `(count, off)`.
/// - `+12` reserved (`0`)
/// - `+16` (`ADDR_CHECK_HITS_OFF`): `ADDR_CHECK_MAX_HITS` × `ADDR_CHECK_HIT_BYTES`
///   records `{ shader_lo, shader_hi, inst_offset, kind_plus_one, addr_lo, addr_hi }`
///   (`kind_plus_one`: 0 = in progress, 1 = load, 2 = store, 3 = atomic; published last).
pub const ADDR_CHECK_MAX_HITS: u32 = 64;
pub const ADDR_CHECK_HITS_OFF: u32 = 16;
pub const ADDR_CHECK_HIT_BYTES: u32 = 24;
pub const ADDR_CHECK_RANGES_OFF: u32 =
    ADDR_CHECK_HITS_OFF + ADDR_CHECK_MAX_HITS * ADDR_CHECK_HIT_BYTES;
pub const ADDR_CHECK_TABLE_HDR_BYTES: u32 = 16;
pub const ADDR_CHECK_MAX_RANGES: u32 = 8192;

/// FNV-1a 64-bit id of a program's native ISA bytes (matches `vkexec.c` `code_fnv`).
pub fn code_id(code: &[u8]) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for &b in code {
        h ^= b as u64;
        h = h.wrapping_mul(0x0100_0000_01b3);
    }
    h
}
/// Compute sampler window (ABI 4): u64 device address, then its byte size.
pub const PC_SAMPLER_WINDOW: u32 = 80;
pub const PC_SAMPLER_BYTES: u32 = 88;
/// Compute table window size in bytes (ABI 6, u32): table-window fetches
/// that would end past it read 0; 0 = unbounded (hosts before ABI 6).
pub const PC_TABLE_BYTES: u32 = 92;
/// Compute 2-dword root descriptor backing sizes in bytes (ABI 9, `u32[8]`):
/// slot `user_sgpr / 2` holds the backing byte size of a 2-SGPR root CBV/SRV/UAV
/// (`0` or `u32::MAX` = unknown/unbounded).
pub const PC_ROOT_SIZES: u32 = 96;
pub const ROOT_SIZE_SLOTS: usize = MAX_USER_SGPRS / 2;
/// Compute thread-count dispatch limits (ABI 10, `u32[3]`): lanes whose
/// global thread id reaches `thread_limit[d]` in any dimension `d` start with
/// EXEC clear (`0` = unbounded).
pub const PC_THREAD_LIMIT: u32 = 128;
/// BDA of the submission table pointer, consumed by traversal modules.
pub const PC_VA_MAP: u32 = 144;
pub const VA_MAP_HEADER_BYTES: u32 = 8;
pub const VA_MAP_ENTRY_BYTES: u32 = 24;
pub const PC_SIZE: u32 = 152;
/// Sampler-window slot size: the console S# stride the title's ISA uses.
pub const SAMPLER_SLOT_BYTES: u32 = 16;
/// Compute sampler heap: set 2 binding 0 `sampler[SAMPLER_HEAP_SLOTS]`
/// (the D3D12 shader-visible sampler heap maximum); indices are clamped.
pub const COMPUTE_SAMPLER_HEAP_SET: u32 = 2;
pub const COMPUTE_SAMPLER_HEAP_BINDING: u32 = 0;
pub const SAMPLER_HEAP_SLOTS: u32 = 2048;
/// Compute bindless image arrays (set 0 bindings 0..2) hold at most this many
/// elements; the host sizes them `min(device limit, BINDLESS_IMAGE_CAP)` and
/// fills every element with a valid or null descriptor. Emitted code clamps
/// every image index into the array: an index taken from a garbage T# (a
/// buffer slot or data read as a descriptor) must never select an element
/// outside the array, which is undefined and hung NVIDIA GPUs (Xid 109).
pub const BINDLESS_IMAGE_CAP: u32 = 1 << 19;

/// Graphics stages (title VS/PS, same set 0 bindings): one push-constant
/// block shared by both stages of a pipeline:
/// `{ u64 table_window @0; u64 va_map @8; u32 user[2 * GFX_MAX_USER_SGPRS] @16 }`
/// where the VS user SGPRs are `user[0..24]` and the PS ones `user[24..48]`.
pub const GFX_PC_TABLE_WINDOW: u32 = 0;
pub const GFX_PC_VA_MAP: u32 = 8;
pub const GFX_PC_USER: u32 = 16;
pub const GFX_MAX_USER_SGPRS: usize = 24;
/// Index of the first PS user SGPR in `user[]`.
pub const GFX_PS_USER_BASE: usize = GFX_MAX_USER_SGPRS;
pub const GFX_PC_SIZE: u32 = GFX_PC_USER + 8 * GFX_MAX_USER_SGPRS as u32;
/// Hybrid graphics push constant offset of the optional `VISPOT_ADDR_CHECK=1`
/// control block BDA (`u64`, bytes `216..224`, after the two mirror sizes).
pub const GFX_PC_ADDR_CHECK: u32 = GFX_PC_SIZE + 8;
/// Static samplers live in a per-pipeline set (compute and graphics).
pub const SAMPLER_SET: u32 = 1;
pub const GFX_SAMPLER_SET: u32 = SAMPLER_SET;
/// Compute static samplers: set [`SAMPLER_SET`] binding 0.
pub const COMPUTE_SAMPLER_BINDING: u32 = 0;
/// Static samplers of the vertex stage (set 1 binding 0) and of the pixel
/// stage (set 1 binding 1), each in `Emitted::samplers` order.
pub const GFX_SAMPLER_BINDING: u32 = 0;
pub const GFX_SAMPLER_BINDING_PS: u32 = 1;

pub const SET: u32 = 0;
pub const BINDING_SAMPLED: u32 = 0;
pub const BINDING_STORAGE: u32 = 1;
pub const BINDING_STORAGE_U32: u32 = 2;

/// Shadow-heap slot size in bytes.
pub const SLOT_BYTES: u32 = 32;

/// `V#` word 3 for a raw buffer view: DST_SEL XYZW, FORMAT 32 (gfx10 `BUF_FMT_32_FLOAT` = 22),
/// `OOB_SELECT` = 3 (raw), RESOURCE_LEVEL 1.
pub const RAW_VSHARP_WORD3: u32 = 0x3101_6fac;

/// Builds a raw-buffer V# for `device_address` / `size` bytes.
pub fn raw_vsharp(device_address: u64, size: u32) -> [u32; 4] {
    assert!(device_address >> 48 == 0, "V# base is 48 bits");
    [
        device_address as u32,
        (device_address >> 32) as u32 & 0xffff,
        size,
        RAW_VSHARP_WORD3,
    ]
}

/// Decoded static sampler (from an immediate S#).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct SamplerDesc {
    pub words: [u32; 4],
    /// CLAMP_X/Y/Z: 0 wrap, 1 mirror, 2 clamp-to-edge, 3 mirror-once, 4 border...
    pub address: [u8; 3],
    /// XY_MAG/XY_MIN filter: 0 point, 1 bilinear.
    pub mag_linear: bool,
    pub min_linear: bool,
    /// MIP_FILTER: 0 none, 1 point, 2 linear.
    pub mip: u8,
    pub force_unnormalized: bool,
}

impl SamplerDesc {
    pub fn decode(words: [u32; 4]) -> Self {
        let w0 = words[0];
        let w2 = words[2];
        SamplerDesc {
            words,
            address: [(w0 & 7) as u8, (w0 >> 3 & 7) as u8, (w0 >> 6 & 7) as u8],
            force_unnormalized: w0 >> 15 & 1 != 0,
            mag_linear: w2 >> 20 & 3 == 1,
            min_linear: w2 >> 22 & 3 == 1,
            mip: (w2 >> 26 & 3) as u8,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn buffer_formats() {
        use BufNum::*;
        // gfx10 unified formats (LLVM AMDGPUAsmUtils.cpp names).
        for (f, bits, num) in [
            (1, [8, 0, 0, 0], Unorm),
            (6, [8, 0, 0, 0], Sint),
            (11, [16, 0, 0, 0], Uint),
            (13, [16, 0, 0, 0], Float),
            (18, [8, 8, 0, 0], Uint),
            (20, [32, 0, 0, 0], Uint),
            (22, [32, 0, 0, 0], Float),
            (29, [16, 16, 0, 0], Float),
            (36, [11, 11, 10, 0], Float),
            (43, [10, 11, 11, 0], Float),
            (48, [2, 10, 10, 10], Uint),
            (50, [10, 10, 10, 2], Unorm),
            (56, [8, 8, 8, 8], Unorm),
            (59, [8, 8, 8, 8], Sscaled),
            (64, [32, 32, 0, 0], Float),
            (71, [16, 16, 16, 16], Float),
            (74, [32, 32, 32, 0], Float),
            (77, [32, 32, 32, 32], Float),
        ] {
            assert_eq!(buf_format(f), Some((bits, num)), "format {f}");
        }
        for f in [0, 49 + 7, 78, 127] {
            if f != 56 {
                assert_eq!(buf_format(f), None, "format {f}");
            }
        }
        assert_eq!(buf_format_word(0), 0);
        assert_eq!(buf_format_word(11), 16 | 5 << 24);
        // Conversions.
        assert_eq!(buf_load_convert(0xff, 8, Unorm), 1.0f32.to_bits());
        assert_eq!(buf_load_convert(0x80, 8, Snorm), (-1.0f32).to_bits());
        assert_eq!(buf_load_convert(0xffff, 16, Sint), u32::MAX);
        assert_eq!(buf_load_convert(0x3c00, 16, Float), 1.0f32.to_bits());
        assert_eq!(buf_load_convert(0x3c0, 11, Float), 1.0f32.to_bits());
        assert_eq!(buf_load_convert(0x1e0, 10, Float), 1.0f32.to_bits());
        assert_eq!(buf_store_convert(1.0f32.to_bits(), 8, Unorm), 0xff);
        assert_eq!(buf_store_convert(0.5f32.to_bits(), 8, Unorm), 0x80);
        assert_eq!(buf_store_convert((-1.0f32).to_bits(), 8, Snorm), 0x81);
        assert_eq!(buf_store_convert(0x1_2345, 16, Uint), 0x2345);
        assert_eq!(buf_store_convert(1.0f32.to_bits(), 16, Float), 0x3c00);
        assert_eq!(buf_store_convert(1.0f32.to_bits(), 11, Float), 0x3c0);
        assert_eq!(buf_store_convert((-3.0f32).to_bits(), 16, Sscaled), 0xfffd);
    }

    #[test]
    fn vsharp_and_sampler() {
        assert_eq!(
            raw_vsharp(0x1234_5678_9abc, 64),
            [0x5678_9abc, 0x1234, 64, RAW_VSHARP_WORD3]
        );
        assert_eq!(RAW_VSHARP_WORD3 >> 28 & 3, 3);
        assert_eq!(vsharp_format(RAW_VSHARP_WORD3), 22);
        // The FidelityFX prepass static sampler.
        let s = SamplerDesc::decode([0x3092, 0x00ff_f000, 0x1850_0000, 0]);
        assert_eq!(s.address, [2, 2, 2]);
        assert!(s.mag_linear && s.min_linear && !s.force_unnormalized);
    }
}

/// Image dimensionality of a bindless image array.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum ImageDim {
    D1,
    D1Array,
    D2,
    D2Array,
    D3,
    Cube,
}

/// One bindless image array of the graphics binding model.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct ImageKind {
    pub dim: ImageDim,
    /// Numeric class of the view: 0 float, 1 uint, 2 sint.
    pub class: u32,
    /// Depth-comparison (shadow) image type.
    pub depth: bool,
    /// Storage image (UAV) instead of sampled.
    pub storage: bool,
}

/// Graphics descriptor-slot words written by the host into the table window
/// for image and sampler views (instead of AMD T#/S# words): dword 0 is the
/// bindless index of the view in its array, dword 1 the view's numeric class
/// (0 float, 1 uint, 2 sint). Buffer views keep their raw V#.
pub const SLOT_INDEX_DWORD: u32 = 0;
pub const SLOT_CLASS_DWORD: u32 = 1;

/// The pluggable binding model: (set, binding) of each bindless image array.
/// Graphics uses descriptor aliasing (like vkd3d-proton): every sampled image
/// type (any dim/class/shadow) is declared on binding 0 and every storage
/// image type on binding 1; the array index is the descriptor-heap slot, so
/// the host writes each slot's view once, with its real type. A vkd3d-proton
/// root-signature mapping replaces this function (and [`sampler_heap_binding`]).
pub fn image_binding(k: ImageKind) -> (u32, u32) {
    (
        SET,
        if k.storage {
            BINDING_STORAGE
        } else {
            BINDING_SAMPLED
        },
    )
}

/// Sampler descriptor heap (`sampler[]`, indexed by S# dword 0).
pub fn sampler_heap_binding() -> (u32, u32) {
    (SET, 4)
}

/// Numeric conversion of a gfx10 unified buffer format component.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BufNum {
    Unorm,
    Snorm,
    Uscaled,
    Sscaled,
    Uint,
    Sint,
    Float,
}

const BUF_NUMS: [BufNum; 7] = [
    BufNum::Unorm,
    BufNum::Snorm,
    BufNum::Uscaled,
    BufNum::Sscaled,
    BufNum::Uint,
    BufNum::Sint,
    BufNum::Float,
];

/// gfx10 unified `BUF_FMT_*` (V# word 3 `FORMAT`, MTBUF `format`): component
/// bit widths from the lowest bits up (0 = absent component) and the numeric
/// conversion; `None` for `BUF_FMT_INVALID` and unassigned values. Groups
/// list their numeric formats in the order UNORM, SNORM, USCALED, SSCALED,
/// UINT, SINT, FLOAT (LLVM `SIDefines.h` / `AMDGPUAsmUtils.cpp`, gfx10).
/// `10_11_11` is X 11, Y 11, Z 10 bits; `2_10_10_10` is X..Z 10, W 2.
/// Small floats (11 and 10 bits) are unsigned, 5-bit exponent like f16.
pub fn buf_format(f: u8) -> Option<([u32; 4], BufNum)> {
    // (first format, component widths, numeric formats in the group)
    const GROUPS: [(u8, [u32; 4], u8); 14] = [
        (1, [8, 0, 0, 0], 6),
        (7, [16, 0, 0, 0], 7),
        (14, [8, 8, 0, 0], 6),
        (20, [32, 0, 0, 0], 0), // 32_UINT, 32_SINT, 32_FLOAT
        (23, [16, 16, 0, 0], 7),
        (30, [11, 11, 10, 0], 7),
        (37, [10, 11, 11, 0], 7),
        (44, [2, 10, 10, 10], 6),
        (50, [10, 10, 10, 2], 6),
        (56, [8, 8, 8, 8], 6),
        (62, [32, 32, 0, 0], 0),
        (65, [16, 16, 16, 16], 7),
        (72, [32, 32, 32, 0], 0),
        (75, [32, 32, 32, 32], 0),
    ];
    for &(first, bits, n) in &GROUPS {
        if n == 0 {
            // 32-bit groups: UINT, SINT, FLOAT only.
            if (first..first + 3).contains(&f) {
                let num = [BufNum::Uint, BufNum::Sint, BufNum::Float][(f - first) as usize];
                return Some((bits, num));
            }
        } else if (first..first + n).contains(&f) {
            return Some((bits, BUF_NUMS[(f - first) as usize]));
        }
    }
    None
}

/// [`buf_format`] packed for a run-time lookup table: widths in 6-bit fields
/// (bits 0, 6, 12, 18), numeric format + 1 in bits 24..27 (0 = invalid).
pub fn buf_format_word(f: u8) -> u32 {
    let Some((bits, num)) = buf_format(f) else {
        return 0;
    };
    let k = BUF_NUMS.iter().position(|&n| n == num).unwrap() as u32;
    bits[0] | bits[1] << 6 | bits[2] << 12 | bits[3] << 18 | (k + 1) << 24
}

/// V# word 3 `FORMAT` field (bits 12..18, gfx10).
pub fn vsharp_format(word3: u32) -> u8 {
    (word3 >> 12 & 0x7f) as u8
}

/// V# word 3 `DST_SEL_X/Y/Z/W` (3 bits each from bit 0): 0 -> 0, 1 -> 1,
/// 4..7 -> component X..W.
pub fn vsharp_dst_sel(word3: u32, c: usize) -> u32 {
    word3 >> (3 * c) & 7
}

/// One loaded component (`x` = its `width` bits) as the 32-bit VGPR value a
/// `buffer_load_format` returns: integers zero/sign extended, the rest f32.
pub fn buf_load_convert(x: u32, width: u32, num: BufNum) -> u32 {
    let sx = |x: u32| -> i32 {
        if width == 32 {
            x as i32
        } else {
            ((x << (32 - width)) as i32) >> (32 - width)
        }
    };
    let max = |w: u32| ((1u64 << w) - 1) as f32;
    match num {
        BufNum::Uint => x,
        BufNum::Sint => sx(x) as u32,
        BufNum::Unorm => (x as f32 * (1.0 / max(width))).to_bits(),
        BufNum::Snorm => (sx(x) as f32 * (1.0 / max(width - 1))).max(-1.0).to_bits(),
        BufNum::Uscaled => (x as f32).to_bits(),
        BufNum::Sscaled => (sx(x) as f32).to_bits(),
        BufNum::Float => match width {
            32 => x,
            16 => f16_bits_to_f32(x as u16).to_bits(),
            11 => f16_bits_to_f32((x << 4) as u16).to_bits(),
            10 => f16_bits_to_f32((x << 5) as u16).to_bits(),
            _ => 0,
        },
    }
}

/// A 32-bit VGPR value converted to a stored component of `width` bits
/// (`buffer_store_format`): integers truncated, normalized formats clamped
/// and rounded to nearest, floats rounded to nearest even.
pub fn buf_store_convert(v: u32, width: u32, num: BufNum) -> u32 {
    let mask = if width == 32 {
        u32::MAX
    } else {
        (1u32 << width) - 1
    };
    let f = f32::from_bits(v);
    let max = |w: u32| ((1u64 << w) - 1) as f32;
    let r = match num {
        BufNum::Uint | BufNum::Sint => v,
        BufNum::Unorm => {
            let c = if f.is_nan() { 0.0 } else { f.clamp(0.0, 1.0) };
            (c * max(width) + 0.5) as u32
        }
        BufNum::Snorm => {
            let c = if f.is_nan() { 0.0 } else { f.clamp(-1.0, 1.0) };
            let m = max(width - 1);
            let x = c * m;
            (if x < 0.0 { x - 0.5 } else { x + 0.5 }) as i32 as u32
        }
        BufNum::Uscaled => f as u32,
        BufNum::Sscaled => f as i32 as u32,
        BufNum::Float => match width {
            32 => v,
            16 => f32_bits_to_f16(f) as u32,
            11 | 10 => {
                let h = if f > 0.0 || f.is_nan() {
                    f32_bits_to_f16(f) as u32
                } else {
                    0
                };
                h >> (15 - width)
            }
            _ => 0,
        },
    };
    r & mask
}

/// Value of an absent format component: 0, or 1 for W (1.0 for formats
/// that read as floats).
pub fn buf_default(c: usize, num: BufNum) -> u32 {
    match (c, num) {
        (3, BufNum::Uint | BufNum::Sint) => 1,
        (3, _) => 1.0f32.to_bits(),
        _ => 0,
    }
}

/// Whether a format's components read as floats (not raw integers).
pub fn buf_is_float(num: BufNum) -> bool {
    !matches!(num, BufNum::Uint | BufNum::Sint)
}

/// Applies V# `DST_SEL` to the converted components.
pub fn apply_dst_sel(comp: [u32; 4], word3: u32, num: BufNum) -> [u32; 4] {
    let one = if buf_is_float(num) {
        1.0f32.to_bits()
    } else {
        1
    };
    std::array::from_fn(|c| match vsharp_dst_sel(word3, c) {
        1 => one,
        s @ 4..=7 => comp[s as usize - 4],
        _ => 0,
    })
}

/// Where a MUBUF/MTBUF typed or sub-dword access takes its element format.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MubufFormat {
    /// `buffer_*_format_*`: the V# word 3 `FORMAT` (and `DST_SEL`).
    Vsharp,
    /// `tbuffer_*_format_*`: the instruction's `format` (V# `DST_SEL`).
    Instruction,
    /// `buffer_load_ubyte` ... `buffer_store_short_d16_hi`: one unsigned
    /// integer component of this many bits, no swizzle.
    Fixed(u32),
}

/// Shape of a MUBUF/MTBUF access that is not plain dwords: typed
/// (`*_format_*`) and sub-dword ops. GFX10 semantics: the element is
/// `bits` wide at any byte address (`base + index * stride + offset`),
/// range-checked as a whole; `d16` data is 16 bits per component, packed
/// two per VGPR (`hi`: the high half of one VGPR, the low half kept).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MubufShape {
    pub format: MubufFormat,
    pub comps: usize,
    pub d16: bool,
    pub hi: bool,
    /// Sub-dword loads: sign extension (`sbyte`, `sshort`).
    pub signed: bool,
}

impl MubufShape {
    pub fn of(name: &str) -> Option<Self> {
        let d16 = name.contains("_d16");
        let hi = name.contains("d16_hi");
        if let Some(rest) = name
            .strip_prefix("buffer_load_format_")
            .or_else(|| name.strip_prefix("buffer_store_format_"))
            .map(|r| (MubufFormat::Vsharp, r))
            .or_else(|| {
                name.strip_prefix("tbuffer_load_format_")
                    .or_else(|| name.strip_prefix("tbuffer_store_format_"))
                    .map(|r| (MubufFormat::Instruction, r))
            })
        {
            let (format, rest) = rest;
            let comps = rest.rsplit('_').next().map_or(1, str::len).clamp(1, 4);
            return Some(Self {
                format,
                comps,
                d16,
                hi,
                signed: false,
            });
        }
        let (bits, signed) = match name {
            "buffer_load_ubyte"
            | "buffer_load_ubyte_d16"
            | "buffer_load_ubyte_d16_hi"
            | "buffer_store_byte"
            | "buffer_store_byte_d16_hi" => (8, false),
            "buffer_load_sbyte" | "buffer_load_sbyte_d16" | "buffer_load_sbyte_d16_hi" => (8, true),
            "buffer_load_ushort"
            | "buffer_load_short_d16"
            | "buffer_load_short_d16_hi"
            | "buffer_store_short"
            | "buffer_store_short_d16_hi" => (16, false),
            "buffer_load_sshort" => (16, true),
            _ => return None,
        };
        Some(Self {
            format: MubufFormat::Fixed(bits),
            comps: 1,
            d16,
            hi,
            signed,
        })
    }

    /// Component widths and numeric format; `None` for an invalid format
    /// (the access reads zeros and writes nothing).
    pub fn element(
        &self,
        vsharp_word3: u32,
        instruction_format: Option<u8>,
    ) -> Option<([u32; 4], BufNum)> {
        match self.format {
            MubufFormat::Fixed(b) => Some(([b, 0, 0, 0], BufNum::Uint)),
            MubufFormat::Instruction => buf_format(instruction_format?),
            MubufFormat::Vsharp => buf_format(vsharp_format(vsharp_word3)),
        }
    }

    /// The 32-bit value a store converts for component `c` (`vgpr(k)` =
    /// VGPR vdata+k of the lane).
    pub fn store_value(&self, vgpr: impl Fn(usize) -> u32, c: usize, num: BufNum) -> u32 {
        if !self.d16 {
            return vgpr(c);
        }
        let h = if self.hi {
            vgpr(0) >> 16
        } else {
            vgpr(c / 2) >> (16 * (c % 2)) & 0xffff
        };
        match self.format {
            MubufFormat::Fixed(_) => h,
            _ if buf_is_float(num) => f16_bits_to_f32(h as u16).to_bits(),
            _ if num == BufNum::Sint => h as u16 as i16 as i32 as u32,
            _ => h,
        }
    }

    /// The VGPR writes of a load, as (vdata offset, value); `old(k)` is the
    /// current VGPR vdata+k (d16 writes keep the other half).
    pub fn load_result(
        &self,
        comp: [u32; 4],
        num: BufNum,
        old: impl Fn(usize) -> u32,
    ) -> Vec<(usize, u32)> {
        if let MubufFormat::Fixed(b) = self.format {
            let x = comp[0];
            let x = if self.signed {
                (((x << (32 - b)) as i32) >> (32 - b)) as u32
            } else {
                x
            };
            if !self.d16 {
                return vec![(0, x)];
            }
            let h = x & 0xffff;
            return vec![(
                0,
                if self.hi {
                    old(0) & 0xffff | h << 16
                } else {
                    old(0) & 0xffff_0000 | h
                },
            )];
        }
        if !self.d16 {
            return (0..self.comps).map(|c| (c, comp[c])).collect();
        }
        let half = |v: u32| -> u32 {
            if buf_is_float(num) {
                f32_bits_to_f16(f32::from_bits(v)) as u32
            } else {
                v & 0xffff
            }
        };
        if self.hi {
            return vec![(0, old(0) & 0xffff | half(comp[0]) << 16)];
        }
        (0..self.comps.div_ceil(2))
            .map(|k| {
                let lo = half(comp[2 * k]);
                let hi = if 2 * k + 1 < self.comps {
                    half(comp[2 * k + 1]) << 16
                } else {
                    old(k) & 0xffff_0000
                };
                (k, lo | hi)
            })
            .collect()
    }
}

/// f16 bits -> f32 (exact).
pub fn f16_bits_to_f32(h: u16) -> f32 {
    let sign = ((h & 0x8000) as u32) << 16;
    let exp = ((h >> 10) & 0x1f) as u32;
    let man = (h & 0x3ff) as u32;
    let bits = if exp == 0 {
        if man == 0 {
            sign
        } else {
            let mut e = 127 - 15 + 1;
            let mut m = man;
            while m & 0x400 == 0 {
                m <<= 1;
                e -= 1;
            }
            sign | (e << 23) | ((m & 0x3ff) << 13)
        }
    } else if exp == 0x1f {
        sign | 0x7f80_0000 | (man << 13)
    } else {
        sign | ((exp + 127 - 15) << 23) | (man << 13)
    };
    f32::from_bits(bits)
}

/// f32 -> f16 bits, round to nearest even (subnormals, inf, NaN).
pub fn f32_bits_to_f16(x: f32) -> u16 {
    let b = x.to_bits();
    let sign = ((b >> 16) & 0x8000) as u16;
    let exp = ((b >> 23) & 0xff) as i32;
    let man = b & 0x7f_ffff;
    if exp == 0xff {
        return sign
            | 0x7c00
            | if man != 0 {
                0x200 | (man >> 13) as u16
            } else {
                0
            };
    }
    let e = exp - 127 + 15;
    if e >= 0x1f {
        return sign | 0x7c00;
    }
    if e <= 0 {
        if e < -10 {
            return sign;
        }
        let m = man | 0x80_0000;
        let shift = (14 - e) as u32;
        let half = 1u32 << (shift - 1);
        let rem = m & ((1 << shift) - 1);
        let mut r = m >> shift;
        if rem > half || (rem == half && r & 1 == 1) {
            r += 1;
        }
        return sign | r as u16;
    }
    let mut r = ((e as u32) << 10) | (man >> 13);
    let rem = man & 0x1fff;
    if rem > 0x1000 || (rem == 0x1000 && r & 1 == 1) {
        r += 1;
    }
    sign | r as u16
}
