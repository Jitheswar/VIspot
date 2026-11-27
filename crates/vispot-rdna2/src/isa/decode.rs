//! gfx10.3 instruction decoder.

use super::opcodes::{self as t, lookup};
use super::*;
use std::fmt;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DecodeError {
    /// The instruction (or its literal / extension dword) runs past the buffer.
    Truncated { offset: usize },
    /// Unknown or unsupported opcode / operand encoding.
    Invalid {
        offset: usize,
        enc: Option<Encoding>,
        word: u32,
        why: &'static str,
    },
}

impl fmt::Display for DecodeError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            DecodeError::Truncated { offset } => write!(f, "truncated instruction at {offset:#x}"),
            DecodeError::Invalid {
                offset,
                enc,
                word,
                why,
            } => {
                write!(
                    f,
                    "invalid {enc:?} instruction {word:#010x} at {offset:#x}: {why}"
                )
            }
        }
    }
}

impl std::error::Error for DecodeError {}

/// Decoded VOP src0 with its modifiers and optional DPP / SDWA (+ raw SDWA dword).
type Src0 = (Operand, SrcMods, Option<Dpp>, Option<(Sdwa, u32)>);

/// Stateless decoder; `wave64` selects the width of implicit/explicit lane masks
/// (VCC, VOPC/VOP3b SGPR destinations, v_cndmask selectors).
#[derive(Debug, Clone, Copy)]
pub struct Decoder {
    pub wave64: bool,
}

/// Decodes `code` linearly from offset 0 to the end.
pub fn decode_all(code: &[u8], wave64: bool) -> Result<Vec<Instruction>, DecodeError> {
    let d = Decoder { wave64 };
    let mut out = Vec::new();
    let mut at = 0;
    while at < code.len() {
        let i = d.decode(code, at)?;
        at += i.size as usize;
        out.push(i);
    }
    Ok(out)
}

struct Cur<'a> {
    code: &'a [u8],
    at: usize,
    /// Dwords consumed by the base encoding (+ DPP/SDWA/NSA dwords).
    base: usize,
    literal: Option<u32>,
    enc: Option<Encoding>,
}

impl Cur<'_> {
    fn word(&self, i: usize) -> Result<u32, DecodeError> {
        let o = self.at + 4 * i;
        self.code
            .get(o..o + 4)
            .map(|b| u32::from_le_bytes(b.try_into().unwrap()))
            .ok_or(DecodeError::Truncated { offset: self.at })
    }

    fn literal(&mut self) -> Result<u32, DecodeError> {
        if let Some(l) = self.literal {
            return Ok(l);
        }
        let l = self.word(self.base)?;
        self.literal = Some(l);
        Ok(l)
    }

    fn bad(&self, why: &'static str) -> DecodeError {
        let word = self.word(0).unwrap_or(0);
        DecodeError::Invalid {
            offset: self.at,
            enc: self.enc,
            word,
            why,
        }
    }

    fn size(&self) -> u8 {
        (4 * (self.base + self.literal.is_some() as usize)) as u8
    }
}

fn type_width(tok: &str) -> Option<u8> {
    match tok {
        "f64" | "i64" | "u64" | "b64" => Some(2),
        "f32" | "i32" | "u32" | "b32" | "f16" | "i16" | "u16" | "b16" | "u8" | "i8" | "u4"
        | "i4" | "i24" | "u24" => Some(1),
        _ => None,
    }
}

/// Dword widths `(dst, src0, src1)` of a scalar ALU opcode.
pub(crate) fn scalar_sig(name: &str) -> (u8, u8, u8) {
    match name {
        "s_lshl_b64" | "s_lshr_b64" | "s_ashr_i64" | "s_bfe_u64" | "s_bfe_i64" => (2, 2, 1),
        "s_bfm_b64" => (2, 1, 1),
        "s_bcnt0_i32_b64" | "s_bcnt1_i32_b64" | "s_ff0_i32_b64" | "s_ff1_i32_b64"
        | "s_flbit_i32_b64" | "s_flbit_i32_i64" => (1, 2, 2),
        "s_bitset0_b64" | "s_bitset1_b64" | "s_bitreplicate_b64_b32" => (2, 1, 1),
        "s_bitcmp0_b64" | "s_bitcmp1_b64" => (1, 2, 1),
        _ => {
            let w = name.rsplit('_').next().and_then(type_width).unwrap_or(1);
            (w, w, w)
        }
    }
}

/// Dword widths `(dst, [src0, src1, src2])` of a vector ALU opcode.
pub(crate) fn vector_sig(name: &str) -> (u8, [u8; 3]) {
    match name {
        "v_lshlrev_b64" | "v_lshrrev_b64" | "v_ashrrev_i64" => return (2, [1, 2, 1]),
        "v_ldexp_f64" | "v_trig_preop_f64" => return (2, [2, 1, 1]),
        "v_mad_u64_u32" | "v_mad_i64_i32" => return (2, [1, 1, 2]),
        "v_qsad_pk_u16_u8" | "v_mqsad_pk_u16_u8" => return (2, [2, 1, 2]),
        "v_mqsad_u32_u8" => return (4, [2, 1, 4]),
        "v_cmp_class_f64" | "v_cmpx_class_f64" => return (1, [2, 1, 1]),
        _ => {}
    }
    let types: Vec<u8> = name.split('_').filter_map(type_width).collect();
    if (name.starts_with("v_cvt_") || name.starts_with("v_frexp_exp_")) && types.len() >= 2 {
        return (types[0], [types[1]; 3]);
    }
    let w = types.last().copied().unwrap_or(1);
    if name.starts_with("v_cmp") {
        return (1, [w; 3]);
    }
    (w, [w; 3])
}

impl Decoder {
    fn mask_count(&self) -> u8 {
        if self.wave64 { 2 } else { 1 }
    }

    fn vcc(&self) -> Operand {
        Operand::Sreg {
            idx: sreg::VCC_LO,
            count: self.mask_count(),
        }
    }

    /// Decodes a 9-bit (VOP) or 8-bit (SOP) source operand.
    fn src(&self, c: &mut Cur, v: u16, count: u8) -> Result<Operand, DecodeError> {
        Ok(match v {
            0..=127 => Operand::Sreg {
                idx: v as u8,
                count,
            },
            128..=192 => Operand::Int((v - 128) as i8),
            193..=208 => Operand::Int(-((v - 192) as i8)),
            235 => Operand::Special(SpecialSrc::SharedBase),
            236 => Operand::Special(SpecialSrc::SharedLimit),
            237 => Operand::Special(SpecialSrc::PrivateBase),
            238 => Operand::Special(SpecialSrc::PrivateLimit),
            239 => Operand::Special(SpecialSrc::PopsExitingWaveId),
            240 => Operand::Float(InlineFloat::Half),
            241 => Operand::Float(InlineFloat::NegHalf),
            242 => Operand::Float(InlineFloat::One),
            243 => Operand::Float(InlineFloat::NegOne),
            244 => Operand::Float(InlineFloat::Two),
            245 => Operand::Float(InlineFloat::NegTwo),
            246 => Operand::Float(InlineFloat::Four),
            247 => Operand::Float(InlineFloat::NegFour),
            248 => Operand::Float(InlineFloat::InvTwoPi),
            251 => Operand::Special(SpecialSrc::Vccz),
            252 => Operand::Special(SpecialSrc::Execz),
            253 => Operand::Special(SpecialSrc::Scc),
            254 => Operand::Special(SpecialSrc::LdsDirect),
            255 => Operand::Literal(c.literal()?),
            256..=511 => Operand::Vreg {
                idx: (v - 256) as u8,
                count,
            },
            _ => return Err(c.bad("reserved operand encoding")),
        })
    }

    fn sdst(&self, v: u32, count: u8) -> Operand {
        Operand::Sreg {
            idx: v as u8,
            count,
        }
    }

    fn vreg(v: u32, count: u8) -> Operand {
        Operand::Vreg {
            idx: v as u8,
            count,
        }
    }

    pub fn decode(&self, code: &[u8], at: usize) -> Result<Instruction, DecodeError> {
        let mut c = Cur {
            code,
            at,
            base: 1,
            literal: None,
            enc: None,
        };
        let w0 = c.word(0)?;
        let top6 = w0 >> 26;
        if w0 >> 23 == 0x17d {
            self.sop1(&mut c, w0)
        } else if w0 >> 23 == 0x17e {
            self.sopc(&mut c, w0)
        } else if w0 >> 23 == 0x17f {
            self.sopp(&mut c, w0)
        } else if w0 >> 28 == 0xb {
            self.sopk(&mut c, w0)
        } else if w0 >> 30 == 0x2 {
            self.sop2(&mut c, w0)
        } else if w0 >> 31 == 0 {
            match w0 >> 25 {
                0x3f => self.vop1(&mut c, w0),
                0x3e => self.vopc(&mut c, w0),
                _ => self.vop2(&mut c, w0),
            }
        } else {
            c.base = 2;
            match top6 {
                0x32 => {
                    c.base = 1;
                    self.vintrp(&mut c, w0)
                }
                0x33 => self.vop3p(&mut c, w0),
                0x35 => self.vop3(&mut c, w0),
                0x36 => self.ds(&mut c, w0),
                0x37 => self.flat(&mut c, w0),
                0x38 => self.mubuf(&mut c, w0, false),
                0x3a => self.mubuf(&mut c, w0, true),
                0x3c => self.mimg(&mut c, w0),
                0x3d => self.smem(&mut c, w0),
                0x3e => self.exp(&mut c, w0),
                _ => Err(c.bad("unknown encoding")),
            }
        }
    }

    fn inst(
        c: &Cur,
        enc: Encoding,
        opcode: u16,
        name: &'static str,
        dst: Vec<Operand>,
        src: Vec<Operand>,
        extra: Extra,
    ) -> Instruction {
        let mods = vec![SrcMods::default(); src.len()];
        Instruction {
            offset: c.at as u32,
            size: c.size(),
            enc,
            opcode,
            name,
            promoted: false,
            dst,
            src,
            mods,
            extra,
        }
    }

    fn sop2(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Sop2);
        let op = (w >> 23 & 0x7f) as u16;
        let name = lookup(t::SOP2, op).ok_or_else(|| c.bad("unknown SOP2 opcode"))?;
        let (d, s0, s1) = scalar_sig(name);
        let a = self.src(c, (w & 0xff) as u16, s0)?;
        let b = self.src(c, (w >> 8 & 0xff) as u16, s1)?;
        let dst = vec![self.sdst(w >> 16 & 0x7f, d)];
        Ok(Self::inst(
            c,
            Encoding::Sop2,
            op,
            name,
            dst,
            vec![a, b],
            Extra::None,
        ))
    }

    fn sopk(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Sopk);
        let op = (w >> 23 & 0x1f) as u16;
        let name = lookup(t::SOPK, op).ok_or_else(|| c.bad("unknown SOPK opcode"))?;
        let r = w >> 16 & 0x7f;
        let (mut dst, mut src) = (vec![], vec![]);
        match name {
            "s_version" => {}
            "s_setreg_imm32_b32" => src.push(Operand::Literal(c.literal()?)),
            "s_setreg_b32" | "s_waitcnt_vscnt" | "s_waitcnt_vmcnt" | "s_waitcnt_expcnt"
            | "s_waitcnt_lgkmcnt" => src.push(self.sdst(r, 1)),
            n if n.starts_with("s_cmpk_") => src.push(self.sdst(r, 1)),
            "s_call_b64" => dst.push(self.sdst(r, 2)),
            _ => dst.push(self.sdst(r, 1)),
        }
        Ok(Self::inst(
            c,
            Encoding::Sopk,
            op,
            name,
            dst,
            src,
            Extra::Simm16(w as u16),
        ))
    }

    fn sop1(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Sop1);
        let op = (w >> 8 & 0xff) as u16;
        let name = lookup(t::SOP1, op).ok_or_else(|| c.bad("unknown SOP1 opcode"))?;
        let (d, s, _) = scalar_sig(name);
        let (mut dst, mut src) = (vec![], vec![]);
        if !matches!(name, "s_setpc_b64" | "s_rfe_b64") {
            dst.push(self.sdst(w >> 16 & 0x7f, d));
        }
        if name != "s_getpc_b64" {
            src.push(self.src(c, (w & 0xff) as u16, s)?);
        }
        Ok(Self::inst(
            c,
            Encoding::Sop1,
            op,
            name,
            dst,
            src,
            Extra::None,
        ))
    }

    fn sopc(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Sopc);
        let op = (w >> 16 & 0x7f) as u16;
        let name = lookup(t::SOPC, op).ok_or_else(|| c.bad("unknown SOPC opcode"))?;
        let (_, s0, s1) = scalar_sig(name);
        let a = self.src(c, (w & 0xff) as u16, s0)?;
        let b = self.src(c, (w >> 8 & 0xff) as u16, s1)?;
        Ok(Self::inst(
            c,
            Encoding::Sopc,
            op,
            name,
            vec![],
            vec![a, b],
            Extra::None,
        ))
    }

    fn sopp(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Sopp);
        let op = (w >> 16 & 0x7f) as u16;
        let name = lookup(t::SOPP, op).ok_or_else(|| c.bad("unknown SOPP opcode"))?;
        Ok(Self::inst(
            c,
            Encoding::Sopp,
            op,
            name,
            vec![],
            vec![],
            Extra::Simm16(w as u16),
        ))
    }

    fn smem(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Smem);
        let w1 = c.word(1)?;
        let op = (w >> 18 & 0xff) as u16;
        let name = lookup(t::SMEM, op).ok_or_else(|| c.bad("unknown SMEM opcode"))?;
        let sdata = w >> 6 & 0x7f;
        let sbase = (w & 0x3f) * 2;
        let offset = ((w1 & 0x1f_ffff) << 11) as i32 >> 11;
        let soffset = w1 >> 25;
        let (mut dst, mut src) = (vec![], vec![]);
        let n = |s: &str| -> u8 {
            match s.rsplit('_').next() {
                Some("dwordx2") => 2,
                Some("dwordx4") => 4,
                Some("dwordx8") => 8,
                Some("dwordx16") => 16,
                _ => 1,
            }
        };
        if name.starts_with("s_load_") || name.starts_with("s_buffer_load_") {
            dst.push(self.sdst(sdata, n(name)));
            let quad = name.starts_with("s_buffer");
            src.push(self.sdst(sbase, if quad { 4 } else { 2 }));
            if soffset != sreg::NULL as u32 {
                src.push(self.sdst(soffset, 1));
            }
        } else if matches!(name, "s_memtime" | "s_memrealtime") {
            dst.push(self.sdst(sdata, 2));
        } else if name.starts_with("s_atc_probe") {
            src.push(Operand::Int(sdata as i8));
            src.push(self.sdst(sbase, if name.ends_with("buffer") { 4 } else { 2 }));
            if soffset != sreg::NULL as u32 {
                src.push(self.sdst(soffset, 1));
            }
        }
        let extra = Extra::Smem {
            offset,
            glc: w >> 16 & 1 != 0,
            dlc: w >> 14 & 1 != 0,
        };
        Ok(Self::inst(c, Encoding::Smem, op, name, dst, src, extra))
    }

    /// Handles DPP / SDWA sub-encodings for VOP1/VOP2/VOPC. Returns the
    /// decoded src0 operand and the modifiers.
    fn valu_src0(&self, c: &mut Cur, field: u16, width: u8) -> Result<Src0, DecodeError> {
        match field {
            0xfa => {
                c.base = 2;
                let x = c.word(1)?;
                let dpp = Dpp::Dpp16 {
                    ctrl: (x >> 8 & 0x1ff) as u16,
                    row_mask: (x >> 28) as u8,
                    bank_mask: (x >> 24 & 0xf) as u8,
                    bound_ctrl: x >> 19 & 1 != 0,
                    fi: x >> 18 & 1 != 0,
                };
                let m = SrcMods {
                    neg: x >> 20 & 1 != 0,
                    abs: x >> 21 & 1 != 0,
                    sext: false,
                };
                Ok((Self::vreg(x & 0xff, width), m, Some(dpp), None))
            }
            0xe9 | 0xea => {
                c.base = 2;
                let x = c.word(1)?;
                let sel = core::array::from_fn(|i| (x >> (8 + 3 * i) & 7) as u8);
                Ok((
                    Self::vreg(x & 0xff, width),
                    SrcMods::default(),
                    Some(Dpp::Dpp8 {
                        sel,
                        fi: field == 0xea,
                    }),
                    None,
                ))
            }
            0xf9 => {
                c.base = 2;
                let x = c.word(1)?;
                let sdwa = Sdwa {
                    dst_sel: (x >> 8 & 7) as u8,
                    dst_unused: (x >> 11 & 3) as u8,
                    src0_sel: (x >> 16 & 7) as u8,
                    src1_sel: (x >> 24 & 7) as u8,
                };
                let op = if x >> 23 & 1 != 0 {
                    self.src(c, (x & 0xff) as u16, width)?
                } else {
                    Self::vreg(x & 0xff, width)
                };
                let m = SrcMods {
                    sext: x >> 19 & 1 != 0,
                    neg: x >> 20 & 1 != 0,
                    abs: x >> 21 & 1 != 0,
                };
                Ok((op, m, None, Some((sdwa, x))))
            }
            _ => Ok((self.src(c, field, width)?, SrcMods::default(), None, None)),
        }
    }

    fn sdwa_src1(
        &self,
        c: &mut Cur,
        x: u32,
        vsrc1: u32,
        width: u8,
    ) -> Result<(Operand, SrcMods), DecodeError> {
        let op = if x >> 31 & 1 != 0 {
            self.src(c, vsrc1 as u16, width)?
        } else {
            Self::vreg(vsrc1, width)
        };
        Ok((
            op,
            SrcMods {
                sext: x >> 27 & 1 != 0,
                neg: x >> 28 & 1 != 0,
                abs: x >> 29 & 1 != 0,
            },
        ))
    }

    fn vop2(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Vop2);
        let op = (w >> 25 & 0x3f) as u16;
        let name = lookup(t::VOP2, op).ok_or_else(|| c.bad("unknown VOP2 opcode"))?;
        let (dw, sw) = vector_sig(name);
        let (s0, m0, dpp, sdwa) = self.valu_src0(c, (w & 0x1ff) as u16, sw[0])?;
        let vsrc1 = w >> 9 & 0xff;
        let (s1, m1) = match sdwa {
            Some((_, x)) => self.sdwa_src1(c, x, vsrc1, sw[1])?,
            None => (
                Self::vreg(vsrc1, sw[1]),
                match dpp {
                    Some(Dpp::Dpp16 { .. }) => {
                        let x = c.word(1)?;
                        SrcMods {
                            neg: x >> 22 & 1 != 0,
                            abs: x >> 23 & 1 != 0,
                            sext: false,
                        }
                    }
                    _ => SrcMods::default(),
                },
            ),
        };
        let vdst = Self::vreg(w >> 17 & 0xff, dw);
        let mut dst = vec![vdst];
        let (mut src, mut mods) = (vec![s0, s1], vec![m0, m1]);
        match name {
            "v_fmamk_f32" | "v_fmamk_f16" | "v_madmk_f32" => {
                src.insert(1, Operand::Literal(c.literal()?));
                mods.insert(1, SrcMods::default());
            }
            "v_fmaak_f32" | "v_fmaak_f16" | "v_madak_f32" => {
                src.push(Operand::Literal(c.literal()?));
                mods.push(SrcMods::default());
            }
            "v_cndmask_b32" => {
                src.push(self.vcc());
                mods.push(SrcMods::default());
            }
            "v_add_co_ci_u32" | "v_sub_co_ci_u32" | "v_subrev_co_ci_u32" => {
                dst.push(self.vcc());
                src.push(self.vcc());
                mods.push(SrcMods::default());
            }
            _ => {}
        }
        let (clamp, omod) = match sdwa {
            Some((_, x)) => (x >> 13 & 1 != 0, (x >> 14 & 3) as u8),
            None => (false, 0),
        };
        let extra = Extra::Valu {
            clamp,
            omod,
            op_sel: 0,
            dpp,
            sdwa: sdwa.map(|s| s.0),
        };
        let mut i = Self::inst(c, Encoding::Vop2, op, name, dst, src, extra);
        i.mods = mods;
        Ok(i)
    }

    fn vop1(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Vop1);
        let op = (w >> 9 & 0xff) as u16;
        let name = lookup(t::VOP1, op).ok_or_else(|| c.bad("unknown VOP1 opcode"))?;
        let (dw, sw) = vector_sig(name);
        let vdst = w >> 17 & 0xff;
        if matches!(name, "v_nop" | "v_pipeflush" | "v_clrexcp") {
            return Ok(Self::inst(
                c,
                Encoding::Vop1,
                op,
                name,
                vec![],
                vec![],
                Extra::None,
            ));
        }
        let (s0, m0, dpp, sdwa) = self.valu_src0(c, (w & 0x1ff) as u16, sw[0])?;
        let dst = if name == "v_readfirstlane_b32" {
            vec![self.sdst(vdst, 1)]
        } else {
            vec![Self::vreg(vdst, dw)]
        };
        let (clamp, omod) = match sdwa {
            Some((_, x)) => (x >> 13 & 1 != 0, (x >> 14 & 3) as u8),
            None => (false, 0),
        };
        let extra = Extra::Valu {
            clamp,
            omod,
            op_sel: 0,
            dpp,
            sdwa: sdwa.map(|s| s.0),
        };
        let mut i = Self::inst(c, Encoding::Vop1, op, name, dst, vec![s0], extra);
        i.mods = vec![m0];
        Ok(i)
    }

    fn vopc(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Vopc);
        let op = (w >> 17 & 0xff) as u16;
        let name = t::vopc_name(op).ok_or_else(|| c.bad("unknown VOPC opcode"))?;
        let name: &'static str = intern(name);
        let (_, sw) = vector_sig(name);
        let (s0, m0, dpp, sdwa) = self.valu_src0(c, (w & 0x1ff) as u16, sw[0])?;
        let vsrc1 = w >> 9 & 0xff;
        let (s1, m1) = match sdwa {
            Some((_, x)) => self.sdwa_src1(c, x, vsrc1, sw[1])?,
            None => (Self::vreg(vsrc1, sw[1]), SrcMods::default()),
        };
        let cmpx = name.starts_with("v_cmpx");
        let mut dst = vec![];
        if !cmpx {
            match sdwa {
                Some((_, x)) if x >> 15 & 1 != 0 => {
                    dst.push(self.sdst(x >> 8 & 0x7f, self.mask_count()))
                }
                _ => dst.push(self.vcc()),
            }
        }
        let extra = Extra::Valu {
            clamp: false,
            omod: 0,
            op_sel: 0,
            dpp,
            sdwa: sdwa.map(|s| s.0),
        };
        let mut i = Self::inst(c, Encoding::Vopc, op, name, dst, vec![s0, s1], extra);
        i.mods = vec![m0, m1];
        Ok(i)
    }

    fn vop3(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Vop3);
        let w1 = c.word(1)?;
        let op = (w >> 16 & 0x3ff) as u16;
        let fields = [
            (w1 & 0x1ff) as u16,
            (w1 >> 9 & 0x1ff) as u16,
            (w1 >> 18 & 0x1ff) as u16,
        ];
        let vdst = w & 0xff;
        let sdst = w >> 8 & 0x7f;
        let abs = (w >> 8 & 7) as u8;
        let op_sel = (w >> 11 & 0xf) as u8;
        let clamp = w >> 15 & 1 != 0;
        let omod = (w1 >> 27 & 3) as u8;
        let neg = (w1 >> 29 & 7) as u8;
        let mask = self.mask_count();

        let (name, promoted, nsrc, _opsel): (&'static str, bool, usize, bool) = match op {
            0x000..=0x0ff => (
                intern(t::vopc_name(op).ok_or_else(|| c.bad("unknown VOPC opcode"))?),
                true,
                2,
                false,
            ),
            0x100..=0x13f => {
                let n = lookup(t::VOP2, op - 0x100).ok_or_else(|| c.bad("unknown VOP2 opcode"))?;
                if n.contains("fmamk")
                    || n.contains("fmaak")
                    || n.contains("madmk")
                    || n.contains("madak")
                    || matches!(n, "v_dot2c_f32_f16" | "v_dot4c_i32_i8" | "v_pk_fmac_f16")
                {
                    return Err(c.bad("VOP2 literal opcode in VOP3 form"));
                }
                let ns = if matches!(
                    n,
                    "v_cndmask_b32" | "v_add_co_ci_u32" | "v_sub_co_ci_u32" | "v_subrev_co_ci_u32"
                ) {
                    3
                } else {
                    2
                };
                (n, true, ns, false)
            }
            0x180..=0x1ff => {
                let n = lookup(t::VOP1, op - 0x180).ok_or_else(|| c.bad("unknown VOP1 opcode"))?;
                if matches!(n, "v_readfirstlane_b32" | "v_swap_b32" | "v_swaprel_b32") {
                    return Err(c.bad("VOP1 opcode has no VOP3 form"));
                }
                let ns = if matches!(n, "v_nop" | "v_pipeflush" | "v_clrexcp") {
                    0
                } else {
                    1
                };
                (n, ns != 0, ns, false)
            }
            _ => {
                let (n, ns, os) = t::lookup_vop3(op).ok_or_else(|| c.bad("unknown VOP3 opcode"))?;
                (n, false, ns as usize, os)
            }
        };
        // Literal presence: any consumed source field (or any field for v_nop,
        // which is how the ACCC hash prologue is encoded) equal to 255.
        let used = if name == "v_nop" { 3 } else { nsrc };
        if fields[..used].contains(&255) {
            c.literal()?;
        }
        let (dw, sw) = vector_sig(name);
        let mut src = Vec::with_capacity(nsrc);
        let mut mods = Vec::with_capacity(nsrc);
        // op_sel is kept raw; the renderer prints it only for opcodes that define it.
        let mut extra = Extra::Valu {
            clamp,
            omod,
            op_sel,
            dpp: None,
            sdwa: None,
        };

        if name.starts_with("v_interp_") {
            let a = fields[0] as u32;
            extra = Extra::Vintrp {
                attr: (a & 0x3f) as u8,
                chan: (a >> 6 & 3) as u8,
                high: a >> 8 & 1 != 0,
            };
            src.push(self.src(c, fields[1], 1)?);
            mods.push(SrcMods {
                neg: neg & 2 != 0,
                abs: abs & 2 != 0,
                sext: false,
            });
            if nsrc == 3 {
                src.push(self.src(c, fields[2], 1)?);
                mods.push(SrcMods {
                    neg: neg & 4 != 0,
                    abs: abs & 4 != 0,
                    sext: false,
                });
            }
            let mut i = Self::inst(
                c,
                Encoding::Vop3,
                op,
                name,
                vec![Self::vreg(vdst, 1)],
                src,
                extra,
            );
            i.mods = mods;
            return Ok(i);
        }

        for k in 0..nsrc {
            let width = match (name, k) {
                ("v_cndmask_b32", 2)
                | ("v_add_co_ci_u32" | "v_sub_co_ci_u32" | "v_subrev_co_ci_u32", 2) => mask,
                _ => sw[k],
            };
            src.push(self.src(c, fields[k], width)?);
            mods.push(SrcMods {
                neg: neg >> k & 1 != 0,
                abs: abs >> k & 1 != 0,
                sext: false,
            });
        }
        let vop3b = matches!(
            name,
            "v_add_co_u32"
                | "v_sub_co_u32"
                | "v_subrev_co_u32"
                | "v_add_co_ci_u32"
                | "v_sub_co_ci_u32"
                | "v_subrev_co_ci_u32"
                | "v_div_scale_f32"
                | "v_div_scale_f64"
                | "v_mad_u64_u32"
                | "v_mad_i64_i32"
        );
        let dst = if op < 0x100 {
            if name.starts_with("v_cmpx") {
                vec![]
            } else {
                vec![self.sdst(vdst, mask)]
            }
        } else if nsrc == 0 {
            vec![]
        } else if matches!(name, "v_readlane_b32" | "v_readfirstlane_b32") {
            vec![self.sdst(vdst, 1)]
        } else if vop3b {
            vec![Self::vreg(vdst, dw), self.sdst(sdst, mask)]
        } else {
            vec![Self::vreg(vdst, dw)]
        };
        if vop3b {
            // VOP3b reuses abs/op_sel bits for SDST.
            for m in mods.iter_mut() {
                m.abs = false;
            }
            extra = Extra::Valu {
                clamp,
                omod,
                op_sel: 0,
                dpp: None,
                sdwa: None,
            };
        }
        let mut i = Self::inst(c, Encoding::Vop3, op, name, dst, src, extra);
        i.promoted = promoted;
        i.mods = mods;
        Ok(i)
    }

    fn vop3p(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Vop3p);
        let w1 = c.word(1)?;
        let op = (w >> 16 & 0x7f) as u16;
        let (name, nsrc) = t::lookup_vop3p(op).ok_or_else(|| c.bad("unknown VOP3P opcode"))?;
        let fields = [
            (w1 & 0x1ff) as u16,
            (w1 >> 9 & 0x1ff) as u16,
            (w1 >> 18 & 0x1ff) as u16,
        ];
        if fields[..nsrc as usize].contains(&255) {
            c.literal()?;
        }
        let neg_hi = (w >> 8 & 7) as u8;
        let neg_lo = (w1 >> 29 & 7) as u8;
        let mut src = vec![];
        let mut mods = vec![];
        let mix = name.starts_with("v_fma_mix");
        for (k, &field) in fields.iter().enumerate().take(nsrc as usize) {
            src.push(self.src(c, field, 1)?);
            mods.push(if mix {
                SrcMods {
                    neg: neg_lo >> k & 1 != 0,
                    abs: neg_hi >> k & 1 != 0,
                    sext: false,
                }
            } else {
                SrcMods::default()
            });
        }
        let extra = Extra::Vop3p {
            clamp: w >> 15 & 1 != 0,
            op_sel: (w >> 11 & 7) as u8,
            op_sel_hi: (w1 >> 27 & 3) as u8 | ((w >> 14 & 1) as u8) << 2,
            neg_lo,
            neg_hi,
        };
        let mut i = Self::inst(
            c,
            Encoding::Vop3p,
            op,
            name,
            vec![Self::vreg(w & 0xff, 1)],
            src,
            extra,
        );
        i.mods = mods;
        Ok(i)
    }

    fn vintrp(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Vintrp);
        let op = (w >> 16 & 3) as u16;
        let name = match op {
            0 => "v_interp_p1_f32",
            1 => "v_interp_p2_f32",
            2 => "v_interp_mov_f32",
            _ => return Err(c.bad("unknown VINTRP opcode")),
        };
        let vsrc = w & 0xff;
        // v_interp_mov_f32 selects a parameter slot (p10/p20/p0), encoded as Int.
        let s = if op == 2 {
            Operand::Int(vsrc as i8)
        } else {
            Self::vreg(vsrc, 1)
        };
        let extra = Extra::Vintrp {
            attr: (w >> 10 & 0x3f) as u8,
            chan: (w >> 8 & 3) as u8,
            high: false,
        };
        Ok(Self::inst(
            c,
            Encoding::Vintrp,
            op,
            name,
            vec![Self::vreg(w >> 18 & 0xff, 1)],
            vec![s],
            extra,
        ))
    }

    fn ds(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Ds);
        let w1 = c.word(1)?;
        let op = (w >> 18 & 0xff) as u16;
        let name = lookup(t::DS, op).ok_or_else(|| c.bad("unknown DS opcode"))?;
        let (addr, d0, d1, vd) = (w1 & 0xff, w1 >> 8 & 0xff, w1 >> 16 & 0xff, w1 >> 24);
        let shape = ds_shape(name);
        let (mut dst, mut src) = (vec![], vec![]);
        if shape.vdst > 0 {
            dst.push(Self::vreg(vd, shape.vdst));
        }
        if shape.addr {
            src.push(Self::vreg(addr, 1));
        }
        if shape.data0 > 0 {
            src.push(Self::vreg(d0, shape.data0));
        }
        if shape.data1 > 0 {
            src.push(Self::vreg(d1, shape.data1));
        }
        let extra = Extra::Ds {
            offset0: w as u8,
            offset1: (w >> 8) as u8,
            gds: w >> 17 & 1 != 0,
        };
        Ok(Self::inst(c, Encoding::Ds, op, name, dst, src, extra))
    }

    fn mubuf(&self, c: &mut Cur, w: u32, typed: bool) -> Result<Instruction, DecodeError> {
        let enc = if typed {
            Encoding::Mtbuf
        } else {
            Encoding::Mubuf
        };
        c.enc = Some(enc);
        let w1 = c.word(1)?;
        let (op, name, format) = if typed {
            let op = (w >> 16 & 7 | (w1 >> 21 & 1) << 3) as u16;
            (
                op,
                lookup(t::MTBUF, op).ok_or_else(|| c.bad("unknown MTBUF opcode"))?,
                Some((w >> 19 & 0x7f) as u8),
            )
        } else {
            let op = (w >> 18 & 0xff) as u16;
            (
                op,
                lookup(t::MUBUF, op).ok_or_else(|| c.bad("unknown MUBUF opcode"))?,
                None,
            )
        };
        let offen = w >> 12 & 1 != 0;
        let idxen = w >> 13 & 1 != 0;
        let glc = w >> 14 & 1 != 0;
        let tfe = w1 >> 23 & 1 != 0;
        let extra = Extra::Mubuf {
            offset: (w & 0xfff) as u16,
            offen,
            idxen,
            glc,
            slc: w1 >> 22 & 1 != 0,
            dlc: w >> 15 & 1 != 0,
            lds: !typed && w >> 16 & 1 != 0,
            tfe,
            format,
        };
        if matches!(name, "buffer_gl0_inv" | "buffer_gl1_inv") {
            return Ok(Self::inst(c, enc, op, name, vec![], vec![], extra));
        }
        let n = mem_data_dwords(name) + tfe as u8;
        let vdata = Self::vreg(w1 >> 8 & 0xff, n);
        let vaddr = match (offen, idxen) {
            (false, false) => Operand::Off,
            (true, true) => Self::vreg(w1 & 0xff, 2),
            _ => Self::vreg(w1 & 0xff, 1),
        };
        let srsrc = self.sdst((w1 >> 16 & 0x1f) * 4, 4);
        let soffset = self.src(c, (w1 >> 24) as u16, 1)?;
        let is_load = !name.contains("store") && !name.contains("atomic");
        let (dst, src) = if is_load {
            (vec![vdata], vec![vaddr, srsrc, soffset])
        } else {
            let ret = if name.contains("atomic") && glc {
                vec![vdata]
            } else {
                vec![]
            };
            (ret, vec![vdata, vaddr, srsrc, soffset])
        };
        Ok(Self::inst(c, enc, op, name, dst, src, extra))
    }

    fn mimg(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Mimg);
        let w1 = c.word(1)?;
        let op = ((w >> 18 & 0x7f) | (w & 1) << 7) as u16;
        let name = lookup(t::MIMG, op).ok_or_else(|| c.bad("unknown MIMG opcode"))?;
        let nsa_dwords = (w >> 1 & 3) as usize;
        let dim = (w >> 3 & 7) as u8;
        let dmask = (w >> 8 & 0xf) as u8;
        let r128 = w >> 15 & 1 != 0;
        let tfe = w >> 16 & 1 != 0;
        let lwe = w >> 17 & 1 != 0;
        let a16 = w1 >> 30 & 1 != 0;
        let d16 = w1 >> 31 & 1 != 0;
        let glc = w >> 13 & 1 != 0;
        c.base = 2 + nsa_dwords;
        let bvh = name.contains("bvh");
        let addr_words = mimg_addr_words(name, dim, a16);
        let mut vaddr = vec![];
        if nsa_dwords > 0 {
            vaddr.push(Self::vreg(w1 & 0xff, 1));
            for k in 1..addr_words as usize {
                let dw = c.word(2 + (k - 1) / 4)?;
                vaddr.push(Self::vreg(dw >> (8 * ((k - 1) % 4)) & 0xff, 1));
            }
        } else {
            let n = if addr_words > 12 { 16 } else { addr_words };
            vaddr.push(Self::vreg(w1 & 0xff, n as u8));
        }
        let mut n = if bvh || name.contains("gather4") {
            4
        } else {
            (dmask.count_ones() as u8).max(1)
        };
        if d16 && !bvh {
            n = n.div_ceil(2);
        }
        n += (tfe || lwe) as u8;
        let vdata = Self::vreg(w1 >> 8 & 0xff, n);
        let srsrc = self.sdst((w1 >> 16 & 0x1f) * 4, if bvh { 4 } else { 8 });
        let sampled =
            name.contains("sample") || name.contains("gather4") || name.contains("get_lod");
        let is_store = name.starts_with("image_store");
        let atomic = name.starts_with("image_atomic");
        let mut src = vec![];
        let mut dst = vec![];
        if is_store || atomic {
            src.push(vdata);
            if atomic && glc {
                dst.push(vdata);
            }
        } else {
            dst.push(vdata);
        }
        src.extend(vaddr);
        src.push(srsrc);
        if sampled {
            src.push(self.sdst((w1 >> 21 & 0x1f) * 4, 4));
        }
        let extra = Extra::Mimg {
            dmask,
            dim,
            unorm: w >> 12 & 1 != 0,
            glc,
            slc: w >> 25 & 1 != 0,
            dlc: w >> 7 & 1 != 0,
            r128,
            a16,
            tfe,
            lwe,
            d16,
            nsa: nsa_dwords > 0,
        };
        Ok(Self::inst(c, Encoding::Mimg, op, name, dst, src, extra))
    }

    fn flat(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Flat);
        let w1 = c.word(1)?;
        let op = (w >> 18 & 0x7f) as u16;
        let base = lookup(t::FLAT, op).ok_or_else(|| c.bad("unknown FLAT opcode"))?;
        let seg = match w >> 14 & 3 {
            0 => FlatSeg::Flat,
            1 => FlatSeg::Scratch,
            2 => FlatSeg::Global,
            _ => return Err(c.bad("reserved FLAT segment")),
        };
        let prefix = match seg {
            FlatSeg::Flat => "flat_",
            FlatSeg::Scratch => "scratch_",
            FlatSeg::Global => "global_",
        };
        if seg == FlatSeg::Scratch && base.contains("atomic") {
            return Err(c.bad("no scratch atomics on gfx10"));
        }
        if seg != FlatSeg::Global && base.contains("addtid") {
            return Err(c.bad("addtid is global-only"));
        }
        let name = intern(format!("{prefix}{base}"));
        let glc = w >> 16 & 1 != 0;
        let offset = match seg {
            FlatSeg::Flat => (w & 0x7ff) as i16,
            _ => (((w & 0xfff) << 4) as i16) >> 4,
        };
        let saddr_f = w1 >> 16 & 0x7f;
        let has_saddr = seg != FlatSeg::Flat && saddr_f != sreg::NULL as u32;
        let n = mem_data_dwords(base);
        let vaddr = match seg {
            FlatSeg::Flat => Self::vreg(w1 & 0xff, 2),
            FlatSeg::Global => Self::vreg(w1 & 0xff, if has_saddr { 1 } else { 2 }),
            FlatSeg::Scratch => {
                if has_saddr {
                    Operand::Off
                } else {
                    Self::vreg(w1 & 0xff, 1)
                }
            }
        };
        let saddr = if seg == FlatSeg::Flat {
            None
        } else if has_saddr {
            Some(self.sdst(saddr_f, if seg == FlatSeg::Global { 2 } else { 1 }))
        } else {
            Some(Operand::Off)
        };
        let data = Self::vreg(w1 >> 8 & 0xff, n);
        let vdst = Self::vreg(
            w1 >> 24,
            if base.contains("atomic") {
                n / if base.contains("cmpswap") { 2 } else { 1 }
            } else {
                n
            },
        );
        let (mut dst, mut src) = (vec![], vec![]);
        if base == "load_dword_addtid" {
            dst.push(vdst);
        } else if base == "store_dword_addtid" {
            src.push(data);
        } else if base.starts_with("load") {
            dst.push(vdst);
            src.push(vaddr);
        } else if base.starts_with("store") {
            src.push(vaddr);
            src.push(data);
        } else {
            if glc {
                dst.push(vdst);
            }
            src.push(vaddr);
            src.push(data);
        }
        if let Some(s) = saddr {
            src.push(s);
        }
        let extra = Extra::Flat {
            offset,
            seg,
            glc,
            slc: w >> 17 & 1 != 0,
            dlc: w >> 12 & 1 != 0,
            lds: w >> 13 & 1 != 0,
        };
        Ok(Self::inst(c, Encoding::Flat, op, name, dst, src, extra))
    }

    fn exp(&self, c: &mut Cur, w: u32) -> Result<Instruction, DecodeError> {
        c.enc = Some(Encoding::Exp);
        let w1 = c.word(1)?;
        let src = (0..4)
            .map(|k| Self::vreg(w1 >> (8 * k) & 0xff, 1))
            .collect();
        let extra = Extra::Exp {
            target: (w >> 4 & 0x3f) as u8,
            en: (w & 0xf) as u8,
            compr: w >> 10 & 1 != 0,
            done: w >> 11 & 1 != 0,
            vm: w >> 12 & 1 != 0,
        };
        Ok(Self::inst(c, Encoding::Exp, 0, "exp", vec![], src, extra))
    }
}

/// Interns a dynamically composed mnemonic (VOPC / FLAT prefixes) so
/// [`Instruction::name`] can stay `&'static str`. The set is bounded by the
/// opcode tables (a few hundred strings).
fn intern(s: String) -> &'static str {
    use std::collections::HashSet;
    use std::sync::{Mutex, OnceLock};
    static SET: OnceLock<Mutex<HashSet<&'static str>>> = OnceLock::new();
    let mut set = SET
        .get_or_init(|| Mutex::new(HashSet::new()))
        .lock()
        .unwrap();
    if let Some(&e) = set.get(s.as_str()) {
        return e;
    }
    let leaked: &'static str = Box::leak(s.into_boxed_str());
    set.insert(leaked);
    leaked
}

/// Data dwords moved by a MUBUF/MTBUF/FLAT opcode (excluding TFE).
pub(crate) fn mem_data_dwords(name: &str) -> u8 {
    let comps = if name.contains("format_") {
        name.rsplit('_').next().map_or(1, |c| c.len() as u8)
    } else {
        1
    };
    let n: u8 = if name.contains("dwordx4") {
        4
    } else if name.contains("dwordx3") {
        3
    } else if name.contains("dwordx2") {
        2
    } else {
        comps
    };
    if name.contains("format_d16") && !name.contains("d16_hi") {
        return n.div_ceil(2);
    }
    if name.contains("atomic") {
        let base = if name.ends_with("_x2") { 2 } else { 1 };
        return base * if name.contains("cmpswap") { 2 } else { 1 };
    }
    n
}

struct DsShape {
    vdst: u8,
    addr: bool,
    data0: u8,
    data1: u8,
}

fn ds_shape(name: &str) -> DsShape {
    let w: u8 = if name.contains("b128") {
        4
    } else if name.contains("b96") {
        3
    } else if ["b64", "u64", "i64", "f64"]
        .iter()
        .any(|t| name.ends_with(t))
    {
        2
    } else {
        1
    };
    let two = name.contains("2_") || name.contains("2st64");
    let s = |vdst, addr, data0, data1| DsShape {
        vdst,
        addr,
        data0,
        data1,
    };
    match name {
        "ds_nop" | "ds_gws_sema_v" | "ds_gws_sema_p" | "ds_gws_sema_release_all" => {
            s(0, false, 0, 0)
        }
        "ds_append" | "ds_consume" | "ds_read_addtid_b32" => s(1, false, 0, 0),
        "ds_gws_init" | "ds_gws_sema_br" | "ds_gws_barrier" | "ds_write_addtid_b32" => {
            s(0, false, 1, 0)
        }
        "ds_swizzle_b32" | "ds_ordered_count" => s(1, true, 0, 0),
        "ds_permute_b32" | "ds_bpermute_b32" => s(1, true, 1, 0),
        "ds_condxchg32_rtn_b64" => s(2, true, 2, 0),
        _ if name.starts_with("ds_read") => s(if two { 2 * w } else { w }, true, 0, 0),
        _ if name.starts_with("ds_write") && !name.contains("rtn") => {
            s(0, true, w, if two { w } else { 0 })
        }
        _ => {
            let rtn = name.contains("rtn");
            let has1 =
                two || name.contains("cmpst") || name.contains("mskor") || name.contains("wrap");
            s(
                if rtn { if two { 2 * w } else { w } } else { 0 },
                true,
                w,
                if has1 { w } else { 0 },
            )
        }
    }
}

/// Address dwords of a MIMG instruction (before register-tuple rounding).
pub(crate) fn mimg_addr_words(name: &str, dim: u8, a16: bool) -> u32 {
    match name {
        "image_bvh_intersect_ray" => return if a16 { 8 } else { 11 },
        "image_bvh64_intersect_ray" => return if a16 { 9 } else { 12 },
        _ => {}
    }
    let (coords, grads) = match dim {
        0 => (1, 2),
        1 => (2, 4),
        2 => (3, 6),
        3 => (3, 4),
        4 => (2, 2),
        5 => (3, 4),
        6 => (3, 4),
        _ => (4, 4),
    };
    let base = name.trim_start_matches("image_");
    if base.starts_with("get_resinfo") {
        return 1;
    }
    let (mut extra, mut lod, mut gradients, g16) = (0u32, false, false, base.ends_with("_g16"));
    if base.starts_with("sample") || base.starts_with("gather4") || base.starts_with("get_lod") {
        for p in base.split('_').skip(1) {
            match p {
                "c" | "b" | "o" => extra += 1,
                "d" => gradients = true,
                "l" | "cl" => lod = true,
                _ => {}
            }
        }
    } else if base.contains("mip") {
        lod = true;
    }
    let comps = coords + lod as u32;
    let mut words = extra + if a16 { comps.div_ceil(2) } else { comps };
    if gradients {
        words += if g16 {
            (grads / 2u32).next_multiple_of(2)
        } else {
            grads
        };
    }
    words
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn signatures() {
        assert_eq!(scalar_sig("s_lshl_b64"), (2, 2, 1));
        assert_eq!(scalar_sig("s_mov_b64"), (2, 2, 2));
        assert_eq!(scalar_sig("s_bcnt1_i32_b64"), (1, 2, 2));
        assert_eq!(scalar_sig("s_add_u32"), (1, 1, 1));
        assert_eq!(vector_sig("v_cvt_f64_i32"), (2, [1; 3]));
        assert_eq!(vector_sig("v_cvt_i32_f64"), (1, [2; 3]));
        assert_eq!(vector_sig("v_cmp_lt_f64"), (1, [2; 3]));
        assert_eq!(vector_sig("v_lshrrev_b64"), (2, [1, 2, 1]));
        assert_eq!(vector_sig("v_add_f32"), (1, [1; 3]));
        assert_eq!(vector_sig("v_cvt_pk_u8_f32"), (1, [1; 3]));
    }

    #[test]
    fn mimg_address_sizes() {
        assert_eq!(mimg_addr_words("image_sample", 1, false), 2);
        assert_eq!(mimg_addr_words("image_sample_c_d_o", 1, false), 8);
        assert_eq!(mimg_addr_words("image_sample_l", 2, false), 4);
        assert_eq!(mimg_addr_words("image_load_mip", 5, false), 4);
        assert_eq!(mimg_addr_words("image_load", 1, true), 1);
        assert_eq!(mimg_addr_words("image_get_resinfo", 1, false), 1);
        assert_eq!(mimg_addr_words("image_msaa_load", 6, false), 3);
        assert_eq!(mimg_addr_words("image_sample_d_g16", 1, false), 4);
    }

    #[test]
    fn data_sizes() {
        assert_eq!(mem_data_dwords("buffer_load_dwordx4"), 4);
        assert_eq!(mem_data_dwords("buffer_load_format_d16_xyzw"), 2);
        assert_eq!(mem_data_dwords("buffer_atomic_cmpswap_x2"), 4);
        assert_eq!(mem_data_dwords("tbuffer_load_format_xyz"), 3);
        assert_eq!(mem_data_dwords("load_short_d16_hi"), 1);
    }

    #[test]
    fn truncated_and_invalid() {
        // VOP3 header with no second dword.
        assert_eq!(
            Decoder { wave64: false }.decode(&[0, 0, 0x46, 0xd7], 0),
            Err(DecodeError::Truncated { offset: 0 })
        );
        // s_mov_b32 s0, <literal> without the literal.
        assert!(matches!(
            Decoder { wave64: false }.decode(&[0xff, 0x03, 0x80, 0xbe], 0),
            Err(DecodeError::Truncated { .. })
        ));
        // Unknown SOPP opcode 0x7f.
        assert!(matches!(
            Decoder { wave64: false }.decode(&0xbfff_0000u32.to_le_bytes(), 0),
            Err(DecodeError::Invalid { .. })
        ));
    }

    #[test]
    fn accc_hash_prologue_decodes_as_three_vnop_with_literals() {
        // Synthetic digest bytes laid out like the ACCC prologue.
        let w: [u32; 9] = [
            0xd580_b3d9,
            0x03ff_1dae,
            0x3836_c93d,
            0xd580_d9d3,
            0x03fe_93d7,
            0xf830_c182,
            0xd580_0000,
            0x03fe_0100,
            0xac0,
        ];
        let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        let insts = decode_all(&bytes, false).unwrap();
        assert_eq!(insts.len(), 3);
        assert!(
            insts
                .iter()
                .all(|i| i.name == "v_nop" && i.size == 12 && i.dst.is_empty())
        );
    }

    #[test]
    fn dpp_and_sdwa_modifiers_are_decoded() {
        // v_add_f32_dpp v0, -v1, |v2| row_ror:15 row_mask:0xf bank_mask:0xf
        let i = Decoder { wave64: false }
            .decode(&[0xfa, 0x04, 0x00, 0x06, 0x01, 0x2f, 0x91, 0xff], 0)
            .unwrap();
        assert!(i.mods[0].neg && i.mods[1].abs);
        assert!(matches!(
            i.extra,
            Extra::Valu {
                dpp: Some(Dpp::Dpp16 {
                    ctrl: 0x12f,
                    row_mask: 0xf,
                    ..
                }),
                ..
            }
        ));
        // v_add_nc_u32_sdwa v0, sext(v0), v32 ... src0_sel:WORD_1
        let i = Decoder { wave64: false }
            .decode(&[0xf9, 0x40, 0x00, 0x4a, 0x00, 0x06, 0x0d, 0x06], 0)
            .unwrap();
        assert!(i.mods[0].sext);
        let Extra::Valu { sdwa: Some(s), .. } = i.extra else {
            panic!()
        };
        assert_eq!((s.src0_sel, s.dst_sel, s.src1_sel), (5, 6, 6));
    }
}
