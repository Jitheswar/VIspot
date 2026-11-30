//! Binding contract between translated shaders and the host (`d3d12_xs` over
//! vkd3d-proton, or the test harness). Bump [`TRANSLATOR_ABI`] on any change.
//!
//! * **Push constants** (`PC_SIZE` bytes, compute stage):
//!   * `user_sgpr[16]` (u32 at offset 0): the RDNA2 user SGPRs, exactly as the
//!     Xbox driver would load them, except that GPU virtual addresses are
//!     *already translated* to Vulkan buffer device addresses by the host:
//!     root CBV/SRV/UAV VAs are BDAs; descriptor-table pointers are byte
//!     offsets into the shadow descriptor heap (`table_ptr = gpu_handle -
//!     heap_gpu_start`).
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
//! * **Address translation hook**: addresses read from title memory (not from
//!   user SGPRs or V# words) would still be title VAs. None occur in the
//!   FidelityFX corpus; the emitter rejects nothing on that basis, but the
//!   contract reserves push-constant bytes 72..80 for a future
//!   translation-table BDA (`va_map`, sorted `{title_va, size, device_addr}`).

pub const TRANSLATOR_ABI: u32 = 6;

/// Device address `s_getpc_b64` reports for byte 0 of a program's code image
/// (within the 48-bit V# base range, far from any real allocation). Loads
/// from `[CODE_VA_BASE, CODE_VA_BASE + code bytes)` read the code image the
/// module embeds, never memory.
pub const CODE_VA_BASE: u64 = 0xc0de_0000_0000;

pub const PC_USER_SGPRS: u32 = 0;
pub const MAX_USER_SGPRS: usize = 16;
pub const PC_TABLE_WINDOW: u32 = 64;
pub const PC_VA_MAP: u32 = 72;
/// Compute sampler window (ABI 4): u64 device address, then its byte size.
pub const PC_SAMPLER_WINDOW: u32 = 80;
pub const PC_SAMPLER_BYTES: u32 = 88;
/// Compute table window size in bytes (ABI 6, u32): table-window fetches
/// that would end past it read 0; 0 = unbounded (hosts before ABI 6).
pub const PC_TABLE_BYTES: u32 = 92;
pub const PC_SIZE: u32 = 96;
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
    fn vsharp_and_sampler() {
        assert_eq!(
            raw_vsharp(0x1234_5678_9abc, 64),
            [0x5678_9abc, 0x1234, 64, RAW_VSHARP_WORD3]
        );
        assert_eq!(RAW_VSHARP_WORD3 >> 28 & 3, 3);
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
    Uint,
    Sint,
    Float,
}

/// gfx10 unified `BUF_FMT_*` (MTBUF `format`): component bit widths and numeric
/// conversion; `None` for formats the translator does not implement.
pub fn buf_format(f: u8) -> Option<(&'static [u32], BufNum)> {
    use BufNum::*;
    Some(match f {
        20 => (&[32], Uint),
        21 => (&[32], Sint),
        22 => (&[32], Float),
        23 => (&[16, 16], Unorm),
        24 => (&[16, 16], Snorm),
        27 => (&[16, 16], Uint),
        28 => (&[16, 16], Sint),
        29 => (&[16, 16], Float),
        50 => (&[10, 10, 10, 2], Unorm),
        54 => (&[10, 10, 10, 2], Uint),
        56 => (&[8, 8, 8, 8], Unorm),
        57 => (&[8, 8, 8, 8], Snorm),
        60 => (&[8, 8, 8, 8], Uint),
        61 => (&[8, 8, 8, 8], Sint),
        62 => (&[32, 32], Uint),
        63 => (&[32, 32], Sint),
        64 => (&[32, 32], Float),
        65 => (&[16, 16, 16, 16], Unorm),
        66 => (&[16, 16, 16, 16], Snorm),
        69 => (&[16, 16, 16, 16], Uint),
        70 => (&[16, 16, 16, 16], Sint),
        71 => (&[16, 16, 16, 16], Float),
        72 => (&[32, 32, 32], Uint),
        73 => (&[32, 32, 32], Sint),
        74 => (&[32, 32, 32], Float),
        75 => (&[32, 32, 32, 32], Uint),
        76 => (&[32, 32, 32, 32], Sint),
        77 => (&[32, 32, 32, 32], Float),
        _ => return None,
    })
}
