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
//!   atomics), [`BINDING_SAMPLERS`] `sampler[]` (static samplers, in the
//!   order of [`crate::spirv::Emitted::samplers`]). Image index =
//!   `(table_ptr + slot_byte_offset) / 32`.
//! * **Address translation hook**: addresses read from title memory (not from
//!   user SGPRs or V# words) would still be title VAs. None occur in the
//!   FidelityFX corpus; the emitter rejects nothing on that basis, but the
//!   contract reserves push-constant bytes 72..80 for a future
//!   translation-table BDA (`va_map`, sorted `{title_va, size, device_addr}`).

pub const TRANSLATOR_ABI: u32 = 1;

pub const PC_USER_SGPRS: u32 = 0;
pub const MAX_USER_SGPRS: usize = 16;
pub const PC_TABLE_WINDOW: u32 = 64;
pub const PC_VA_MAP: u32 = 72;
pub const PC_SIZE: u32 = 80;

pub const SET: u32 = 0;
pub const BINDING_SAMPLED: u32 = 0;
pub const BINDING_STORAGE: u32 = 1;
pub const BINDING_STORAGE_U32: u32 = 2;
pub const BINDING_SAMPLERS: u32 = 3;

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
