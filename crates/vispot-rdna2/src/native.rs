//! Xbox-native pipeline descriptors: the D3D12.X device methods that create a
//! pipeline from shader parts already resident in title (GPU-visible) memory
//! instead of from DXBC. Recovered from the title's calls (REA/Ghidra on the
//! two creating functions, plus runtime dumps); see `analysis/native-pso.md`.
//!
//! Both descriptors are arrays of `u64` words of `{pointer, byte size}` pairs
//! after a leading root-signature object pointer.
//!
//! ```text
//! device +0x218 (slot 67), compute, 9 words:
//!   [0] root signature   [1,2] HwState (0x1c)   [3,4] ShaderId (0x14)
//!   [5,6] code (ISA in title GPU memory)        [7,8] Bindings (24 + 32n)
//! device +0x1c8 (slot 57), graphics, 13 words:
//!   [0] root signature   [1,2] graphics register state (0x17c / 0x184)
//!   [3,4] stage interface / input layout (0xbc)
//!   [5,6] PS code (absent: 0, 0 = depth-only)   [7,8] PS bindings
//!   [9,10] VS code       [11,12] VS bindings
//! ```
//!
//! The compute parts are exactly the bodies of the `FSPX` sections of an
//! `ACCC` chunk (kinds 0, 1, 6, 7); [`crate::accc::Accc::from_parts`] takes
//! them as they are.

/// A `{address, length}` span of title memory.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Span {
    pub addr: u64,
    pub len: u64,
}

impl Span {
    fn at(w: &[u64], i: usize) -> Span {
        Span {
            addr: w[i],
            len: w[i + 1],
        }
    }

    pub fn is_empty(&self) -> bool {
        self.addr == 0 || self.len == 0
    }
}

/// Upper bound accepted for a code span (1 MiB).
pub const MAX_CODE: u64 = 1 << 20;
/// Upper bound accepted for a metadata span.
pub const MAX_META: u64 = 0x1_0000;

/// Device `+0x218` (slot 67) descriptor.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ComputeDesc {
    pub root_signature: u64,
    pub hw: Span,
    pub id: Span,
    pub code: Span,
    pub bindings: Span,
}

impl ComputeDesc {
    pub const WORDS: usize = 9;
    pub const HW_BYTES: u64 = 0x1c;
    pub const ID_BYTES: u64 = 0x14;

    /// Validates the layout (sizes and non-null parts); does not touch memory.
    pub fn parse(w: &[u64]) -> Result<Self, &'static str> {
        if w.len() < Self::WORDS {
            return Err("compute descriptor too short");
        }
        let d = ComputeDesc {
            root_signature: w[0],
            hw: Span::at(w, 1),
            id: Span::at(w, 3),
            code: Span::at(w, 5),
            bindings: Span::at(w, 7),
        };
        if d.hw.len != Self::HW_BYTES || d.id.len != Self::ID_BYTES {
            return Err("HwState/ShaderId sizes are not 0x1c/0x14");
        }
        if [d.hw, d.id, d.code, d.bindings].iter().any(Span::is_empty) {
            return Err("null part");
        }
        if !d.code.len.is_multiple_of(4) || d.code.len > MAX_CODE {
            return Err("code size");
        }
        // Bindings: a 24-byte header plus 32-byte records.
        if d.bindings.len < 24
            || !(d.bindings.len - 24).is_multiple_of(32)
            || d.bindings.len > MAX_META
        {
            return Err("bindings size");
        }
        Ok(d)
    }

    /// The four parts in `Accc::from_parts` order.
    pub fn parts(&self) -> [Span; 4] {
        [self.hw, self.id, self.code, self.bindings]
    }
}

/// Device `+0x1c8` (slot 57) descriptor; the host translates it in
/// `shims/d3d12_xs/native_gfx.c` (stages looked up in `shaders.rpf` by digest).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct GraphicsDesc {
    pub root_signature: u64,
    pub state: Span,
    pub interface: Span,
    pub vs_code: Span,
    pub vs_bindings: Span,
    pub ps_code: Span,
    pub ps_bindings: Span,
}

impl GraphicsDesc {
    pub const WORDS: usize = 13;
    pub const INTERFACE_BYTES: u64 = 0xbc;

    pub fn parse(w: &[u64]) -> Result<Self, &'static str> {
        if w.len() < Self::WORDS {
            return Err("graphics descriptor too short");
        }
        let d = GraphicsDesc {
            root_signature: w[0],
            state: Span::at(w, 1),
            interface: Span::at(w, 3),
            ps_code: Span::at(w, 5),
            ps_bindings: Span::at(w, 7),
            vs_code: Span::at(w, 9),
            vs_bindings: Span::at(w, 11),
        };
        if d.state.is_empty() || d.state.len > MAX_META || d.interface.len != Self::INTERFACE_BYTES
        {
            return Err("state/interface sizes");
        }
        for (code, bind) in [(d.vs_code, d.vs_bindings), (d.ps_code, d.ps_bindings)] {
            if !code.is_empty() && (code.len % 4 != 0 || code.len > MAX_CODE) {
                return Err("code size");
            }
            // Graphics binding blocks: a 16-byte header plus 32-byte records.
            if !bind.is_empty() && (bind.len < 16 || (bind.len - 16) % 32 != 0) {
                return Err("bindings size");
            }
        }
        if d.vs_code.is_empty() {
            return Err("no vertex shader");
        }
        Ok(d)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Shape of a logged slot-67 descriptor (addresses are arbitrary).
    const COMPUTE: [u64; 9] = [
        0xc6d5_0a10,
        0x05b3_a6e0,
        0x1c,
        0x05b3_a6fc,
        0x14,
        0x1_4b07_a000,
        0x180,
        0x05b3_a710,
        0x118,
    ];

    #[test]
    fn compute_descriptor_decodes() {
        let d = ComputeDesc::parse(&COMPUTE).unwrap();
        assert_eq!(d.root_signature, 0xc6d5_0a10);
        assert_eq!(
            d.code,
            Span {
                addr: 0x1_4b07_a000,
                len: 0x180
            }
        );
        // ShaderId follows HwState and Bindings follow ShaderId in memory.
        assert_eq!(d.id.addr, d.hw.addr + d.hw.len);
        assert_eq!(d.bindings.addr, d.id.addr + d.id.len);
        assert_eq!((d.bindings.len - 24) / 32, 8);
        assert_eq!(d.parts()[2], d.code);
    }

    #[test]
    fn compute_descriptor_rejects_bad_layouts() {
        let mut w = COMPUTE;
        w[2] = 0x20;
        assert!(ComputeDesc::parse(&w).is_err());
        let mut w = COMPUTE;
        w[8] = 0x119;
        assert!(ComputeDesc::parse(&w).is_err());
        let mut w = COMPUTE;
        w[5] = 0;
        assert!(ComputeDesc::parse(&w).is_err());
        assert!(ComputeDesc::parse(&COMPUTE[..8]).is_err());
    }

    #[test]
    fn graphics_descriptor_decodes() {
        // Shape of a logged slot-57 descriptor, then a depth-only one (no PS).
        let mut w = [
            0xcf7e_a4c0,
            0x05b3_e614,
            0x184,
            0x05b3_e798,
            0xbc,
            0x1_4b08_1300,
            0x200,
            0x05b3_e854,
            0xd0,
            0x1_4b08_1500,
            0x200,
            0x05b3_e924,
            0xb0,
        ];
        let d = GraphicsDesc::parse(&w).unwrap();
        assert_eq!(d.ps_bindings.len, 0xd0);
        assert_eq!((d.vs_bindings.len - 16) / 32, 5);
        w[5] = 0;
        w[6] = 0;
        assert!(GraphicsDesc::parse(&w).unwrap().ps_code.is_empty());
        w[9] = 0;
        assert!(GraphicsDesc::parse(&w).is_err());
    }
}
