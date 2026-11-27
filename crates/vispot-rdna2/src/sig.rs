//! `ISG1` / `OSG1` input/output signatures (public DXBC layout).
//!
//! `u32 count, u32 element_offset (8)`, then 32-byte elements:
//! `stream, name_offset, semantic_index, system_value, component_type,
//! register, u8 mask, u8 rw_mask, u16 pad, min_precision`. Name offsets are
//! relative to the chunk payload.

use crate::bytes::{Le, ParseError, cstr};

/// D3D_NAME system values used by the translator.
pub mod sv {
    pub const UNDEFINED: u32 = 0;
    pub const POSITION: u32 = 1;
    pub const CLIP_DISTANCE: u32 = 2;
    pub const CULL_DISTANCE: u32 = 3;
    pub const VERTEX_ID: u32 = 6;
    pub const INSTANCE_ID: u32 = 8;
    pub const IS_FRONT_FACE: u32 = 9;
    pub const SAMPLE_INDEX: u32 = 10;
    pub const TARGET: u32 = 64;
    pub const DEPTH: u32 = 65;
    pub const COVERAGE: u32 = 66;
    pub const DEPTH_GE: u32 = 67;
    pub const DEPTH_LE: u32 = 68;
}

/// D3D_REGISTER_COMPONENT_TYPE.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CompType {
    Unknown,
    U32,
    I32,
    F32,
    Other(u32),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Element {
    pub name: String,
    pub index: u32,
    pub system_value: u32,
    pub comp: CompType,
    /// Signature register (`u32::MAX` for non-register outputs like SV_Depth).
    pub register: u32,
    pub mask: u8,
    pub rw_mask: u8,
    pub stream: u32,
}

impl Element {
    pub fn is(&self, name: &str) -> bool {
        self.name.eq_ignore_ascii_case(name)
    }
}

pub fn parse(data: &[u8]) -> Result<Vec<Element>, ParseError> {
    let r = Le::new(data, "signature");
    let n = r.u32(0)? as usize;
    let base = r.u32(4)? as usize;
    if n > 128 {
        return Err(r.invalid(n as u64));
    }
    (0..n)
        .map(|k| {
            let e = base + 32 * k;
            let mask = r.bytes(e + 24, 2)?;
            Ok(Element {
                stream: r.u32(e)?,
                name: cstr(data, r.u32(e + 4)? as usize),
                index: r.u32(e + 8)?,
                system_value: r.u32(e + 12)?,
                comp: match r.u32(e + 16)? {
                    0 => CompType::Unknown,
                    1 => CompType::U32,
                    2 => CompType::I32,
                    3 => CompType::F32,
                    o => CompType::Other(o),
                },
                register: r.u32(e + 20)?,
                mask: mask[0],
                rw_mask: mask[1],
            })
        })
        .collect()
}
