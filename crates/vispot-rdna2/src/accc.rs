//! The Xbox `ACCC` DXBC chunk ("AMD compiled code container").
//!
//! The chunk payload is an `FSPX` v1 package. Layout recovered empirically
//! from the 29 shaders in `amd_fidelityfx_upscaler_xbox.dll` (every field
//! below is validated against all 29 by the game-data tests):
//!
//! ```text
//! FSPX header (16 bytes)
//!   +0x00 u32 magic   'FSPX' (0x58505346)
//!   +0x04 u32 version 1
//!   +0x08 u32 section count (4)
//!   +0x0c u32 total package size (== ACCC chunk size)
//! Section table at +0x10, 16 bytes per entry: { kind, offset, size, 0 }
//!   kind 0  HwState   (28 bytes)   threadgroup size, wave mode, PGM_RSRC1/2
//!   kind 1  ShaderId  (20 bytes)   32-bit id + constant 3 + zero padding
//!   kind 6  Code      (n * 64 B)   hash-marker prologue + gfx10.3 machine code
//!   kind 7  Bindings  (24+32n B)   HW binding / HLSL declaration / digest records
//! ```
//!
//! See `analysis/rdna2-translator.md` for the full field-by-field table.

use crate::bytes::{Le, ParseError};

pub const FSPX_MAGIC: u32 = u32::from_le_bytes(*b"FSPX");

/// Byte size of the hash-marker prologue at the start of the code section.
pub const PROLOGUE_BYTES: usize = 0x24;
/// Literal carried by the third prologue `v_nop_e64` in every observed shader.
pub const PROLOGUE_MARKER: u32 = 0x0000_0ac0;
/// `s_code_end` (SOPP op 31) — padding after the program.
pub const S_CODE_END: u32 = 0xbf9f_0000;
/// `s_endpgm`.
pub const S_ENDPGM: u32 = 0xbf81_0000;

/// FSPX section kinds observed so far.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SectionKind {
    HwState,
    ShaderId,
    Code,
    Bindings,
    Unknown(u32),
}

impl SectionKind {
    fn from_u32(v: u32) -> Self {
        match v {
            0 => SectionKind::HwState,
            1 => SectionKind::ShaderId,
            6 => SectionKind::Code,
            7 => SectionKind::Bindings,
            other => SectionKind::Unknown(other),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Section {
    pub kind: SectionKind,
    pub offset: u32,
    pub size: u32,
}

/// Decoded `COMPUTE_PGM_RSRC1` (RDNA2 register reference).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PgmRsrc1 {
    pub raw: u32,
    pub vgprs: u8,          // [5:0] granulated VGPR count - 1
    pub sgprs: u8,          // [9:6] ignored on gfx10
    pub priority: u8,       // [11:10]
    pub float_mode: u8,     // [19:12]
    pub priv_: bool,        // [20]
    pub dx10_clamp: bool,   // [21]
    pub debug_mode: bool,   // [22]
    pub ieee_mode: bool,    // [23]
    pub bulky: bool,        // [24]
    pub cdbg_user: bool,    // [25]
    pub fp16_ovfl: bool,    // [26]
    pub wgp_mode: bool,     // [29]
    pub mem_ordered: bool,  // [30]
    pub fwd_progress: bool, // [31]
}

impl PgmRsrc1 {
    pub fn decode(raw: u32) -> Self {
        let b = |n: u32| raw >> n & 1 != 0;
        PgmRsrc1 {
            raw,
            vgprs: (raw & 0x3f) as u8,
            sgprs: (raw >> 6 & 0xf) as u8,
            priority: (raw >> 10 & 3) as u8,
            float_mode: (raw >> 12 & 0xff) as u8,
            priv_: b(20),
            dx10_clamp: b(21),
            debug_mode: b(22),
            ieee_mode: b(23),
            bulky: b(24),
            cdbg_user: b(25),
            fp16_ovfl: b(26),
            wgp_mode: b(29),
            mem_ordered: b(30),
            fwd_progress: b(31),
        }
    }

    /// Allocated VGPRs: granule 8 in wave32, 4 in wave64 (gfx10.3).
    pub fn vgpr_count(&self, wave32: bool) -> u32 {
        (self.vgprs as u32 + 1) * if wave32 { 8 } else { 4 }
    }
}

/// Decoded `COMPUTE_PGM_RSRC2`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PgmRsrc2 {
    pub raw: u32,
    pub scratch_en: bool,   // [0]
    pub user_sgpr: u8,      // [5:1]
    pub trap_present: bool, // [6]
    pub tgid_x_en: bool,    // [7]
    pub tgid_y_en: bool,    // [8]
    pub tgid_z_en: bool,    // [9]
    pub tg_size_en: bool,   // [10]
    pub tidig_comp_cnt: u8, // [12:11]
    pub excp_en_msb: u8,    // [14:13]
    pub lds_size: u16,      // [23:15] in 512-byte granules
    pub excp_en: u8,        // [30:24]
}

impl PgmRsrc2 {
    pub fn decode(raw: u32) -> Self {
        let b = |n: u32| raw >> n & 1 != 0;
        PgmRsrc2 {
            raw,
            scratch_en: b(0),
            user_sgpr: (raw >> 1 & 0x1f) as u8,
            trap_present: b(6),
            tgid_x_en: b(7),
            tgid_y_en: b(8),
            tgid_z_en: b(9),
            tg_size_en: b(10),
            tidig_comp_cnt: (raw >> 11 & 3) as u8,
            excp_en_msb: (raw >> 13 & 3) as u8,
            lds_size: (raw >> 15 & 0x1ff) as u16,
            excp_en: (raw >> 24 & 0x7f) as u8,
        }
    }

    pub fn lds_bytes(&self) -> u32 {
        self.lds_size as u32 * 512
    }

    /// First SGPR after the user SGPRs and the enabled system SGPRs, in
    /// hardware order: user SGPRs, TGID.x/y/z, TG_SIZE, (scratch offset).
    pub fn system_sgprs(&self) -> SystemSgprs {
        let mut next = self.user_sgpr;
        let mut take = |en: bool| {
            if en {
                next += 1;
                Some(next - 1)
            } else {
                None
            }
        };
        let tgid_x = take(self.tgid_x_en);
        let tgid_y = take(self.tgid_y_en);
        let tgid_z = take(self.tgid_z_en);
        let tg_size = take(self.tg_size_en);
        let scratch_offset = take(self.scratch_en);
        SystemSgprs {
            tgid: [tgid_x, tgid_y, tgid_z],
            tg_size,
            scratch_offset,
        }
    }
}

/// SGPR indices the hardware initialises after the user SGPRs.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SystemSgprs {
    pub tgid: [Option<u8>; 3],
    pub tg_size: Option<u8>,
    pub scratch_offset: Option<u8>,
}

/// Section kind 0.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HwState {
    /// Words 0..=2, constant in the corpus (`0x4005cf00 0x6c090102 0`);
    /// meaning unknown (compiler / package format id).
    pub ident: [u32; 3],
    pub threads: [u16; 3],
    /// High half of word 4. Bit 4 (`0x10`) selects wave32.
    pub flags: u16,
    pub rsrc1: PgmRsrc1,
    pub rsrc2: PgmRsrc2,
}

impl HwState {
    pub const WAVE32_FLAG: u16 = 0x10;

    pub fn wave32(&self) -> bool {
        self.flags & Self::WAVE32_FLAG != 0
    }

    pub fn wave_size(&self) -> u32 {
        if self.wave32() { 32 } else { 64 }
    }
}

/// Section kind 1.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ShaderId {
    pub id: u32,
    /// Second word, always 3 in the corpus.
    pub tag: u32,
}

/// One 32-byte record of the binding section (kind 7).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BindingRecord {
    /// Tag 0x41: a hardware binding — how the shader finds one descriptor.
    Hw(HwBinding),
    /// Tag 0x42: an HLSL resource declaration (DXIL class/kind/register).
    Decl(ResourceDecl),
    /// Tag 0x43: the 16-byte digest, equal to the `HASH` chunk digest.
    Digest([u8; 16]),
    Unknown {
        tag: u32,
        words: [u32; 7],
    },
}

/// How a descriptor reaches the shader (record tag 0x41).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HwBinding {
    /// Raw kind word: `0x300` SRV in table, `0x303` UAV in table,
    /// `0x102` root CBV (64-bit VA), `0x401` static sampler.
    pub kind: u32,
    /// Dword offset of the descriptor inside the descriptor table
    /// (descriptor slots are 8 dwords / 32 bytes apart).
    pub table_dword_offset: u32,
    /// HLSL register number (`t`/`u`/`b`/`s` index from the kind).
    pub register: u32,
    /// D3D12 SRV/UAV dimension (1 = BUFFER, 4 = TEXTURE2D, 0 = n/a).
    pub dimension: u32,
    /// Descriptor size in dwords (4 = V#/S#, 8 = T#, 2 = 64-bit VA).
    pub dwords: u8,
    /// User SGPR holding the table pointer (or VA low half for root CBVs).
    pub user_sgpr: u8,
    /// Index of the RTS0 root parameter this binding belongs to.
    pub root_param: u8,
}

/// Resource class implied by [`HwBinding::kind`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BindingClass {
    SrvInTable,
    UavInTable,
    RootCbv,
    StaticSampler,
    Unknown,
}

impl HwBinding {
    pub fn class(&self) -> BindingClass {
        match self.kind {
            0x300 => BindingClass::SrvInTable,
            0x303 => BindingClass::UavInTable,
            0x102 => BindingClass::RootCbv,
            0x401 => BindingClass::StaticSampler,
            _ => BindingClass::Unknown,
        }
    }

    /// A 4-SGPR root descriptor / root constants binding (kind `0x2`, `0x100`,
    /// or `0x103`): the host loads a root VA as a raw V# (or the root
    /// constants) into its four user SGPRs (`VR2_BIND_ROOT_VSHARP`).
    pub fn is_root_vsharp(&self) -> bool {
        matches!(self.kind, 0x2 | 0x100 | 0x103) && self.dwords == 4
    }

    /// A 2-SGPR root VA binding (kind `0x102` root CBV, or `0x100`/`0x103`
    /// 2-dword root SRV/UAV): the host writes the 64-bit VA into `user[u..u+2]`
    /// and its backing byte size into `PC_ROOT_SIZES[u / 2]` (`abi.rs` ABI 9).
    pub fn is_root_va2(&self) -> bool {
        matches!(self.kind, 0x100 | 0x102 | 0x103) && self.dwords == 2
    }

    /// Byte offset of the descriptor within its table.
    pub fn table_byte_offset(&self) -> u32 {
        self.table_dword_offset * 4
    }
}

/// HLSL-level declaration (record tag 0x42); fields use DXIL enums.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ResourceDecl {
    /// Low byte of the packed word (always 1 in the corpus; range size?).
    pub count: u8,
    /// DXIL ResourceClass: 0 SRV, 1 UAV, 2 CBuffer, 3 Sampler.
    pub class: u8,
    /// DXIL ResourceKind: 2 Texture2D, 11 RawBuffer, ...
    pub kind: u8,
    pub register: u32,
}

/// Section kind 7 header + records.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Bindings {
    /// Word 0, always `0x403`.
    pub version: u32,
    /// Word 2: code section size in dwords.
    pub code_dwords: u32,
    /// Low 15 bits of word 5 (always `0x440`).
    pub record_format: u32,
    pub records: Vec<BindingRecord>,
}

impl Bindings {
    pub fn hw(&self) -> impl Iterator<Item = &HwBinding> {
        self.records.iter().filter_map(|r| {
            if let BindingRecord::Hw(h) = r {
                Some(h)
            } else {
                None
            }
        })
    }

    pub fn decls(&self) -> impl Iterator<Item = &ResourceDecl> {
        self.records.iter().filter_map(|r| {
            if let BindingRecord::Decl(d) = r {
                Some(d)
            } else {
                None
            }
        })
    }

    pub fn digest(&self) -> Option<[u8; 16]> {
        self.records.iter().find_map(|r| {
            if let BindingRecord::Digest(d) = r {
                Some(*d)
            } else {
                None
            }
        })
    }
}

/// The hash-marker prologue: three `v_nop_e64` with a literal, encoding the
/// 16-byte shader digest in otherwise-ignored operand fields.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Prologue {
    pub words: [u32; 9],
    /// Digest reconstructed from the operand fields.
    pub digest: [u8; 16],
    /// Literal of the third `v_nop` (0xac0 in every shader).
    pub marker: u32,
}

impl Prologue {
    /// Recognises the prologue. Each triple is `0xd580xxxx` (VOP3 opcode
    /// 0x180 = v_nop) + a second dword with src2 = 0xff (literal) + literal.
    pub fn parse(code: &[u8]) -> Option<Prologue> {
        if code.len() < PROLOGUE_BYTES {
            return None;
        }
        let mut words = [0u32; 9];
        for (i, w) in words.iter_mut().enumerate() {
            *w = u32::from_le_bytes(code[4 * i..4 * i + 4].try_into().unwrap());
        }
        for t in 0..3 {
            let (w0, w1) = (words[3 * t], words[3 * t + 1]);
            if w0 >> 16 != 0xd580 || (w1 >> 18 & 0x1ff) != 0xff {
                return None;
            }
        }
        // w0[15:0] = d0 d1 ; w1 src0[7:0] = d2, src1[7:0] = d3 ; w2 = d4..d7
        // w3[15:0] = d8 d9 ; w4 src0/src1 = d10 d11 ; w5 = d12..d15
        let mut d = [0u8; 16];
        for half in 0..2 {
            let (w0, w1, w2) = (words[3 * half], words[3 * half + 1], words[3 * half + 2]);
            let o = 8 * half;
            d[o] = w0 as u8;
            d[o + 1] = (w0 >> 8) as u8;
            d[o + 2] = w1 as u8;
            d[o + 3] = (w1 >> 9) as u8;
            d[o + 4..o + 8].copy_from_slice(&w2.to_le_bytes());
        }
        Some(Prologue {
            words,
            digest: d,
            marker: words[8],
        })
    }
}

/// A parsed `ACCC` chunk.
#[derive(Debug, Clone)]
pub struct Accc<'a> {
    pub bytes: &'a [u8],
    pub version: u32,
    pub sections: Vec<Section>,
    pub hw: HwState,
    pub id: ShaderId,
    /// The whole code section (prologue + program + padding).
    pub code_section: &'a [u8],
    pub prologue: Option<Prologue>,
    /// Byte offset (within `code_section`) of the first real instruction.
    pub program_start: usize,
    /// Byte offset of the first `s_code_end` padding word after the program
    /// (scanning dword-aligned from the last `s_endpgm`).
    pub program_end: usize,
    /// Dword following the post-program `s_code_end` run (low byte 1);
    /// observed `value >> 9 == program_end / 4 + 5`.
    pub trailer: Option<u32>,
    pub bindings: Bindings,
}

impl<'a> Accc<'a> {
    pub fn parse(data: &'a [u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "ACCC/FSPX");
        let magic = r.u32(0)?;
        if magic != FSPX_MAGIC {
            return Err(ParseError::BadMagic {
                what: "FSPX",
                found: magic,
            });
        }
        let version = r.u32(4)?;
        if version != 1 {
            return Err(ParseError::Invalid {
                what: "FSPX version",
                value: version as u64,
            });
        }
        let count = r.u32(8)?;
        if count > 32 {
            return Err(ParseError::Invalid {
                what: "FSPX section count",
                value: count as u64,
            });
        }
        let total = r.u32(12)? as usize;
        if total != data.len() {
            return Err(ParseError::Invalid {
                what: "FSPX total size",
                value: total as u64,
            });
        }
        let mut sections = Vec::new();
        for i in 0..count as usize {
            let base = 0x10 + 16 * i;
            let s = Section {
                kind: SectionKind::from_u32(r.u32(base)?),
                offset: r.u32(base + 4)?,
                size: r.u32(base + 8)?,
            };
            r.bytes(s.offset as usize, s.size as usize)?;
            sections.push(s);
        }
        let body = |kind: SectionKind| -> Result<&'a [u8], ParseError> {
            let s = sections
                .iter()
                .find(|s| s.kind == kind)
                .ok_or(ParseError::Invalid {
                    what: "FSPX missing section",
                    value: 0,
                })?;
            r.bytes(s.offset as usize, s.size as usize)
        };

        let mut a = Self::from_parts(
            body(SectionKind::HwState)?,
            body(SectionKind::ShaderId)?,
            body(SectionKind::Code)?,
            body(SectionKind::Bindings)?,
        )?;
        a.bytes = data;
        a.version = version;
        a.sections = sections;
        Ok(a)
    }

    /// Builds the package from its four section bodies held separately. This
    /// is how Xbox-native compute PSOs describe a shader (device method
    /// `+0x218`, `analysis/native-pso.md`): `{root signature, HwState, 0x1c,
    /// ShaderId, 0x14, code VA, code size, Bindings, size}`. `bytes` is then the
    /// code section and `sections` is empty.
    pub fn from_parts(
        hw: &[u8],
        id: &[u8],
        code_section: &'a [u8],
        bindings: &[u8],
    ) -> Result<Self, ParseError> {
        let hw_bytes = Le::new(hw, "FSPX hw state");
        let w = |i: usize| hw_bytes.u32(4 * i);
        let hw = HwState {
            ident: [w(0)?, w(1)?, w(2)?],
            threads: [w(3)? as u16, (w(3)? >> 16) as u16, w(4)? as u16],
            flags: (w(4)? >> 16) as u16,
            rsrc1: PgmRsrc1::decode(w(5)?),
            rsrc2: PgmRsrc2::decode(w(6)?),
        };

        let id_bytes = Le::new(id, "FSPX shader id");
        let id = ShaderId {
            id: id_bytes.u32(0)?,
            tag: id_bytes.u32(4)?,
        };

        if !code_section.len().is_multiple_of(4) {
            return Err(ParseError::Invalid {
                what: "FSPX code size",
                value: code_section.len() as u64,
            });
        }
        let prologue = Prologue::parse(code_section);
        let program_start = if prologue.is_some() {
            PROLOGUE_BYTES
        } else {
            0
        };
        let words: Vec<u32> = code_section
            .as_chunks::<4>()
            .0
            .iter()
            .map(|c| u32::from_le_bytes(*c))
            .collect();
        let last_end = words
            .iter()
            .rposition(|&w| w == S_ENDPGM)
            .ok_or(ParseError::Invalid {
                what: "FSPX code without s_endpgm",
                value: 0,
            })?;
        // The last `s_endpgm` word can lie in inline constant data after the
        // program (code-relative tables read via `s_getpc_b64`): end the
        // program where the code reachable from the start ends instead.
        let program_end = crate::fssm::reachable_end(code_section, program_start, !hw.wave32())
            .ok()
            .filter(|&e| e > program_start && e <= 4 * (last_end + 1))
            .unwrap_or(4 * (last_end + 1));
        let run = words[last_end + 1..]
            .iter()
            .take_while(|&&w| w == S_CODE_END)
            .count();
        let trailer = words.get(last_end + 1 + run).copied().filter(|_| run > 0);

        let bindings = parse_bindings(bindings)?;
        Ok(Accc {
            bytes: code_section,
            version: 1,
            sections: vec![],
            hw,
            id,
            code_section,
            prologue,
            program_start,
            program_end,
            trailer,
            bindings,
        })
    }

    /// The executable program bytes (prologue and padding removed).
    pub fn program(&self) -> &'a [u8] {
        &self.code_section[self.program_start..self.program_end]
    }
}

fn parse_bindings(data: &[u8]) -> Result<Bindings, ParseError> {
    let r = Le::new(data, "FSPX bindings");
    let version = r.u32(0)?;
    let payload = r.u32(4)? as usize;
    if payload + 20 != data.len() {
        return Err(ParseError::Invalid {
            what: "FSPX bindings size",
            value: payload as u64,
        });
    }
    let code_dwords = r.u32(8)?;
    let packed = r.u32(20)?;
    let n = (packed >> 15) as usize;
    if 24 + 32 * n > data.len() {
        return Err(ParseError::Invalid {
            what: "FSPX binding count",
            value: n as u64,
        });
    }
    let mut records = Vec::with_capacity(n);
    for i in 0..n {
        let base = 24 + 32 * i;
        let mut e = [0u32; 8];
        for (k, v) in e.iter_mut().enumerate() {
            *v = r.u32(base + 4 * k)?;
        }
        records.push(match e[0] {
            0x41 => BindingRecord::Hw(HwBinding {
                kind: e[1],
                table_dword_offset: e[2],
                register: e[3],
                dimension: e[4],
                dwords: e[5] as u8,
                user_sgpr: (e[5] >> 8) as u8,
                root_param: (e[5] >> 16) as u8,
            }),
            0x42 => BindingRecord::Decl(ResourceDecl {
                count: e[2] as u8,
                class: (e[2] >> 8) as u8,
                kind: (e[2] >> 16) as u8,
                register: e[3],
            }),
            0x43 => {
                let mut d = [0u8; 16];
                for k in 0..4 {
                    d[4 * k..4 * k + 4].copy_from_slice(&e[1 + k].to_le_bytes());
                }
                BindingRecord::Digest(d)
            }
            tag => BindingRecord::Unknown {
                tag,
                words: e[1..].try_into().unwrap(),
            },
        });
    }
    Ok(Bindings {
        version,
        code_dwords,
        record_format: packed & 0x7fff,
        records,
    })
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// Encodes the hash prologue for a digest exactly as observed.
    pub fn prologue_for(d: &[u8; 16]) -> [u32; 9] {
        let mut w = [0u32; 9];
        for half in 0..2 {
            let o = 8 * half;
            w[3 * half] = 0xd580_0000 | d[o] as u32 | (d[o + 1] as u32) << 8;
            w[3 * half + 1] =
                0x03fc_0000 | 0x100 | d[o + 2] as u32 | (0x100 | d[o + 3] as u32) << 9;
            w[3 * half + 2] = u32::from_le_bytes(d[o + 4..o + 8].try_into().unwrap());
        }
        w[6] = 0xd580_0000;
        w[7] = 0x03fe_0100;
        w[8] = PROLOGUE_MARKER;
        w
    }

    /// Builds a synthetic FSPX package mirroring the observed layout.
    pub fn build_fspx(digest: &[u8; 16], program: &[u32], wave32: bool) -> Vec<u8> {
        let mut code: Vec<u32> = prologue_for(digest).to_vec();
        code.extend_from_slice(program);
        code.extend(std::iter::repeat_n(S_CODE_END, 10));
        let trailer = 1 | ((9 + program.len() as u32) + 5) << 9;
        code.push(trailer);
        code.extend([0u32; 4]);
        while !code.len().is_multiple_of(16) {
            code.push(S_CODE_END);
        }
        let hw: [u32; 7] = [
            0x4005cf00,
            0x6c090102,
            0,
            0x0001_0040,
            1 | if wave32 { 0x10 << 16 } else { 0 },
            0x402c_0349,
            0x0001_8190,
        ];
        let id: [u32; 5] = [0xdead_beef, 3, 0, 0, 0];
        let mut binds: Vec<u32> = vec![0x403, 0, code.len() as u32, 0, 0, 3 << 15 | 0x440];
        binds.extend([0x41, 0x303, 0x58, 11, 1, 0x0000_0404, u32::MAX, 0]);
        binds.extend([0x42, 0, 0x000b_0101, 11, 0, 0, u32::MAX, 0]);
        let mut dig = vec![0x43];
        for k in 0..4 {
            dig.push(u32::from_le_bytes(
                digest[4 * k..4 * k + 4].try_into().unwrap(),
            ));
        }
        dig.extend([0, 0, 0]);
        binds.extend(dig);
        binds[1] = (binds.len() * 4 - 20) as u32;

        let sec_off = [0x50u32, 0x70, 0x100, 0x100 + 4 * code.len() as u32];
        let total = sec_off[3] + 4 * binds.len() as u32;
        let mut out = vec![0u8; total as usize];
        let put = |out: &mut Vec<u8>, at: usize, ws: &[u32]| {
            for (i, w) in ws.iter().enumerate() {
                out[at + 4 * i..at + 4 * i + 4].copy_from_slice(&w.to_le_bytes());
            }
        };
        put(&mut out, 0, &[FSPX_MAGIC, 1, 4, total]);
        let sizes = [28u32, 20, 4 * code.len() as u32, 4 * binds.len() as u32];
        for (i, kind) in [0u32, 1, 6, 7].iter().enumerate() {
            put(&mut out, 0x10 + 16 * i, &[*kind, sec_off[i], sizes[i], 0]);
        }
        put(&mut out, 0x50, &hw);
        put(&mut out, 0x70, &id);
        put(&mut out, 0x100, &code);
        put(&mut out, sec_off[3] as usize, &binds);
        out
    }

    #[test]
    fn rsrc_decode_matches_observed_words() {
        // 0x402c0341 / 0x0000009c: wave32 shader with 14 user SGPRs, TGID.x.
        let r1 = PgmRsrc1::decode(0x402c_0341);
        assert_eq!(r1.vgprs, 1);
        assert_eq!(r1.vgpr_count(true), 16);
        assert_eq!(r1.float_mode, 0xc0);
        assert!(r1.dx10_clamp && r1.mem_ordered && !r1.ieee_mode);
        let r2 = PgmRsrc2::decode(0x0012_039c);
        assert_eq!(r2.user_sgpr, 14);
        assert!(r2.tgid_x_en && r2.tgid_y_en && r2.tgid_z_en && !r2.tg_size_en);
        assert_eq!(r2.lds_bytes(), 36 * 512);
        let sys = r2.system_sgprs();
        assert_eq!(sys.tgid, [Some(14), Some(15), Some(16)]);
        assert_eq!(sys.tg_size, None);
    }

    #[test]
    fn from_parts_matches_the_package() {
        // A native compute PSO hands over the four section bodies separately.
        let digest = [7u8; 16];
        let blob = build_fspx(&digest, &[0xbe80_0380, S_ENDPGM], false);
        let a = Accc::parse(&blob).unwrap();
        let body = |k: SectionKind| {
            let s = a.sections.iter().find(|s| s.kind == k).unwrap();
            &blob[s.offset as usize..(s.offset + s.size) as usize]
        };
        let p = Accc::from_parts(
            body(SectionKind::HwState),
            body(SectionKind::ShaderId),
            body(SectionKind::Code),
            body(SectionKind::Bindings),
        )
        .unwrap();
        assert_eq!((p.hw, p.id), (a.hw, a.id));
        assert_eq!(p.program(), a.program());
        assert_eq!(p.prologue, a.prologue);
        assert_eq!(p.bindings, a.bindings);
        assert!(p.sections.is_empty());
        // Wrong sizes are errors, not panics.
        assert!(
            Accc::from_parts(
                &[0; 8],
                body(SectionKind::ShaderId),
                body(SectionKind::Code),
                body(SectionKind::Bindings)
            )
            .is_err()
        );
        assert!(
            Accc::from_parts(
                body(SectionKind::HwState),
                body(SectionKind::ShaderId),
                &[0; 6],
                body(SectionKind::Bindings)
            )
            .is_err()
        );
    }

    #[test]
    fn parses_synthetic_fspx() {
        let digest: [u8; 16] = core::array::from_fn(|i| (i as u8).wrapping_mul(37).wrapping_add(5));
        // s_mov_b32 s0, 0 ; s_endpgm
        let blob = build_fspx(&digest, &[0xbe80_0380, S_ENDPGM], true);
        let a = Accc::parse(&blob).unwrap();
        assert!(a.hw.wave32());
        assert_eq!(a.hw.threads, [64, 1, 1]);
        assert_eq!(a.hw.rsrc2.user_sgpr, 8);
        assert_eq!(
            a.id,
            ShaderId {
                id: 0xdead_beef,
                tag: 3
            }
        );
        let p = a.prologue.unwrap();
        assert_eq!(p.digest, digest);
        assert_eq!(p.marker, PROLOGUE_MARKER);
        assert_eq!(
            a.program(),
            &[0x80, 0x03, 0x80, 0xbe, 0x00, 0x00, 0x81, 0xbf]
        );
        assert_eq!(a.trailer.unwrap() >> 9, a.program_end as u32 / 4 + 5);
        assert_eq!(a.bindings.digest(), Some(digest));
        let hw: Vec<_> = a.bindings.hw().collect();
        assert_eq!(hw.len(), 1);
        assert_eq!(hw[0].class(), BindingClass::UavInTable);
        assert_eq!((hw[0].user_sgpr, hw[0].root_param, hw[0].dwords), (4, 0, 4));
        assert_eq!(hw[0].table_byte_offset(), 0x160);
        let decl = a.bindings.decls().next().unwrap();
        assert_eq!((decl.class, decl.kind, decl.register), (1, 11, 11));
    }

    #[test]
    fn rejects_bad_fspx() {
        let blob = build_fspx(&[0; 16], &[S_ENDPGM], false);
        let mut bad = blob.clone();
        bad[0] = b'X';
        assert!(matches!(
            Accc::parse(&bad),
            Err(ParseError::BadMagic { .. })
        ));
        assert!(Accc::parse(&blob[..blob.len() - 4]).is_err());
        let mut no_end = blob.clone();
        // Overwrite the s_endpgm with s_nop.
        let at = 0x100 + 4 * 9;
        no_end[at..at + 4].copy_from_slice(&0xbf80_0000u32.to_le_bytes());
        assert!(Accc::parse(&no_end).is_err());
    }
}
