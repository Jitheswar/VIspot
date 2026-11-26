//! gfx10.3 (RDNA2) instruction set: typed representation, decoder and an
//! LLVM-syntax renderer (used for differential testing against `llvm-mc`).
//!
//! Coverage: SOP1, SOP2, SOPK, SOPC, SOPP, SMEM, VOP1, VOP2, VOPC, VOP3
//! (a/b), VOP3P, VINTRP, DPP16/DPP8/SDWA sub-encodings, 32-bit literals, DS,
//! MUBUF, MTBUF, MIMG (incl. NSA), FLAT/GLOBAL/SCRATCH and EXP.

mod decode;
pub mod opcodes;
mod print;

pub(crate) use decode::mem_data_dwords as mem_dwords;
pub use decode::{DecodeError, Decoder, decode_all};

/// Top-level microcode format.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum Encoding {
    Sop1,
    Sop2,
    Sopk,
    Sopc,
    Sopp,
    Smem,
    Vop1,
    Vop2,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Flat,
    Exp,
}

/// Inline floating-point constants (operand codes 240..=248).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum InlineFloat {
    Half,
    NegHalf,
    One,
    NegOne,
    Two,
    NegTwo,
    Four,
    NegFour,
    InvTwoPi,
}

impl InlineFloat {
    pub fn value(self) -> f64 {
        match self {
            InlineFloat::Half => 0.5,
            InlineFloat::NegHalf => -0.5,
            InlineFloat::One => 1.0,
            InlineFloat::NegOne => -1.0,
            InlineFloat::Two => 2.0,
            InlineFloat::NegTwo => -2.0,
            InlineFloat::Four => 4.0,
            InlineFloat::NegFour => -4.0,
            InlineFloat::InvTwoPi => 0.15915494309189532,
        }
    }

    /// Bit pattern of this constant as an IEEE f32.
    pub fn f32_bits(self) -> u32 {
        match self {
            InlineFloat::InvTwoPi => 0x3e22f983,
            other => (other.value() as f32).to_bits(),
        }
    }
}

/// Special read-only scalar sources.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum SpecialSrc {
    SharedBase,
    SharedLimit,
    PrivateBase,
    PrivateLimit,
    PopsExitingWaveId,
    Vccz,
    Execz,
    Scc,
    LdsDirect,
}

/// Scalar register-file indices with fixed meaning.
pub mod sreg {
    pub const VCC_LO: u8 = 106;
    pub const VCC_HI: u8 = 107;
    pub const TTMP0: u8 = 108;
    pub const M0: u8 = 124;
    pub const NULL: u8 = 125;
    pub const EXEC_LO: u8 = 126;
    pub const EXEC_HI: u8 = 127;
}

/// A decoded operand.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Operand {
    /// Scalar register file (encoding 0..=127: SGPRs, VCC, TTMP, M0, NULL, EXEC)
    /// spanning `count` consecutive dwords.
    Sreg {
        idx: u8,
        count: u8,
    },
    /// Vector registers `v[idx .. idx+count)`.
    Vreg {
        idx: u8,
        count: u8,
    },
    /// Inline integer constant -16..=64.
    Int(i8),
    Float(InlineFloat),
    Special(SpecialSrc),
    /// 32-bit literal following the instruction.
    Literal(u32),
    /// Absent address operand printed as `off`.
    Off,
}

impl Operand {
    pub fn sgpr(idx: u8) -> Self {
        Operand::Sreg { idx, count: 1 }
    }

    pub fn vgpr(idx: u8) -> Self {
        Operand::Vreg { idx, count: 1 }
    }

    /// Returns `(first_sgpr, count)` for plain SGPRs s0..s105 (VCC excluded).
    pub fn as_sgpr_range(&self) -> Option<(u8, u8)> {
        match *self {
            Operand::Sreg { idx, count } if idx < sreg::VCC_LO => Some((idx, count)),
            _ => None,
        }
    }

    pub fn is_vcc(&self) -> bool {
        matches!(
            self,
            Operand::Sreg {
                idx: sreg::VCC_LO,
                ..
            }
        )
    }

    pub fn is_exec(&self) -> bool {
        matches!(
            self,
            Operand::Sreg {
                idx: sreg::EXEC_LO,
                ..
            }
        )
    }

    /// Constant value, when the operand is an inline constant or literal (as 32-bit pattern).
    pub fn const_u32(&self) -> Option<u32> {
        match *self {
            Operand::Int(v) => Some(v as i32 as u32),
            Operand::Float(f) => Some(f.f32_bits()),
            Operand::Literal(v) => Some(v),
            _ => None,
        }
    }
}

/// Per-source input modifiers (VOP3 neg/abs, SDWA sext, VOP3P neg_hi).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash)]
pub struct SrcMods {
    pub neg: bool,
    pub abs: bool,
    pub sext: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Dpp {
    /// DPP16: `dpp_ctrl` (9 bits), row/bank masks, bound_ctrl, fetch-inactive.
    Dpp16 {
        ctrl: u16,
        row_mask: u8,
        bank_mask: u8,
        bound_ctrl: bool,
        fi: bool,
    },
    /// DPP8: lane selects for each of 8 lanes.
    Dpp8 { sel: [u8; 8], fi: bool },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Sdwa {
    pub dst_sel: u8,
    pub dst_unused: u8,
    pub src0_sel: u8,
    pub src1_sel: u8,
}

/// Encoding-specific modifier fields.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Extra {
    None,
    /// SOPK / SOPP 16-bit immediate.
    Simm16(u16),
    /// VOP1/VOP2/VOPC/VOP3 arithmetic modifiers + optional DPP/SDWA.
    Valu {
        clamp: bool,
        omod: u8,
        op_sel: u8,
        dpp: Option<Dpp>,
        sdwa: Option<Sdwa>,
    },
    Vop3p {
        clamp: bool,
        op_sel: u8,
        op_sel_hi: u8,
        neg_lo: u8,
        neg_hi: u8,
    },
    Vintrp {
        attr: u8,
        chan: u8,
        high: bool,
    },
    Smem {
        offset: i32,
        glc: bool,
        dlc: bool,
    },
    Ds {
        offset0: u8,
        offset1: u8,
        gds: bool,
    },
    Mubuf {
        offset: u16,
        offen: bool,
        idxen: bool,
        glc: bool,
        slc: bool,
        dlc: bool,
        lds: bool,
        tfe: bool,
        format: Option<u8>,
    },
    Mimg {
        dmask: u8,
        dim: u8,
        unorm: bool,
        glc: bool,
        slc: bool,
        dlc: bool,
        r128: bool,
        a16: bool,
        tfe: bool,
        lwe: bool,
        d16: bool,
        nsa: bool,
    },
    Flat {
        offset: i16,
        seg: FlatSeg,
        glc: bool,
        slc: bool,
        dlc: bool,
        lds: bool,
    },
    Exp {
        target: u8,
        en: u8,
        compr: bool,
        done: bool,
        vm: bool,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum FlatSeg {
    Flat,
    Scratch,
    Global,
}

/// One decoded instruction.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Instruction {
    /// Byte offset within the decoded program.
    pub offset: u32,
    /// Size in bytes including DPP/SDWA/NSA/literal dwords.
    pub size: u8,
    pub enc: Encoding,
    pub opcode: u16,
    /// Canonical mnemonic without `_e32`/`_e64`/`_dpp`/`_sdwa` suffix.
    pub name: &'static str,
    /// True when a VOP1/VOP2/VOPC opcode is encoded in VOP3 form (`_e64`).
    pub promoted: bool,
    /// Explicit destination operands, in assembly order.
    pub dst: Vec<Operand>,
    /// Explicit source operands, in assembly order.
    pub src: Vec<Operand>,
    /// Input modifiers, parallel to `src`.
    pub mods: Vec<SrcMods>,
    pub extra: Extra,
}

impl Instruction {
    pub fn is_branch(&self) -> bool {
        self.enc == Encoding::Sopp
            && (self.name == "s_branch" || self.name.starts_with("s_cbranch_"))
    }

    pub fn is_conditional_branch(&self) -> bool {
        self.enc == Encoding::Sopp && self.name.starts_with("s_cbranch_")
    }

    /// Byte target of a PC-relative SOPP branch: `pc + 4 + simm16 * 4`.
    pub fn branch_target(&self) -> Option<u32> {
        if !self.is_branch() {
            return None;
        }
        let Extra::Simm16(imm) = self.extra else {
            return None;
        };
        let t = self.offset as i64 + 4 + 4 * (imm as i16) as i64;
        u32::try_from(t).ok()
    }

    /// Ends the program (`s_endpgm*`).
    pub fn is_terminator(&self) -> bool {
        self.enc == Encoding::Sopp && self.name.starts_with("s_endpgm")
    }

    /// Indirect control flow (`s_setpc_b64`, `s_swappc_b64`, `s_rfe_b64`, `s_call_b64`).
    pub fn is_indirect(&self) -> bool {
        matches!(
            self.name,
            "s_setpc_b64" | "s_swappc_b64" | "s_rfe_b64" | "s_call_b64"
        )
    }

    /// Renders the instruction in LLVM `llvm-mc` syntax.
    pub fn to_llvm(&self) -> String {
        print::render(self)
    }
}
