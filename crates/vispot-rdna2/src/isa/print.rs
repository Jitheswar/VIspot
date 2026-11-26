//! Renders [`Instruction`]s in the textual syntax printed by
//! `llvm-mc --disassemble -mcpu=gfx1030`, so the decoder can be checked
//! differentially. The syntax conventions (operand order, modifier spelling,
//! hex vs decimal immediates) follow AMD's ISA guide naming plus observed
//! oracle output; no LLVM code is used.

use super::opcodes::lookup_vop3;
use super::*;
use std::fmt::Write;

pub(crate) fn render(i: &Instruction) -> String {
    let mut s = String::new();
    match i.enc {
        Encoding::Sop1 | Encoding::Sop2 | Encoding::Sopc => {
            s.push_str(i.name);
            let ops: Vec<String> = i.dst.iter().chain(i.src.iter()).map(|o| op(o, i)).collect();
            if !ops.is_empty() {
                let _ = write!(s, " {}", ops.join(", "));
            }
        }
        Encoding::Sopk => sopk(&mut s, i),
        Encoding::Sopp => sopp(&mut s, i),
        Encoding::Smem => smem(&mut s, i),
        Encoding::Vop1 | Encoding::Vop2 | Encoding::Vopc | Encoding::Vop3 => valu(&mut s, i),
        Encoding::Vop3p => vop3p(&mut s, i),
        Encoding::Vintrp => vintrp(&mut s, i),
        Encoding::Ds => ds(&mut s, i),
        Encoding::Mubuf | Encoding::Mtbuf => mubuf(&mut s, i),
        Encoding::Mimg => mimg(&mut s, i),
        Encoding::Flat => flat(&mut s, i),
        Encoding::Exp => exp(&mut s, i),
    }
    s
}

fn range(prefix: &str, idx: u32, count: u8) -> String {
    if count == 1 {
        format!("{prefix}{idx}")
    } else {
        format!("{prefix}[{idx}:{}]", idx + count as u32 - 1)
    }
}

fn sreg_single(idx: u8) -> String {
    match idx {
        0..=105 => format!("s{idx}"),
        sreg::VCC_LO => "vcc_lo".into(),
        sreg::VCC_HI => "vcc_hi".into(),
        108..=123 => format!("ttmp{}", idx - sreg::TTMP0),
        sreg::M0 => "m0".into(),
        sreg::NULL => "null".into(),
        sreg::EXEC_LO => "exec_lo".into(),
        _ => "exec_hi".into(),
    }
}

fn sreg_name(idx: u8, count: u8) -> String {
    if count == 1 {
        return sreg_single(idx);
    }
    let end = idx as u32 + count as u32;
    match idx {
        0..=105 if end <= 106 => range("s", idx as u32, count),
        sreg::VCC_LO if count == 2 => "vcc".into(),
        sreg::EXEC_LO if count == 2 => "exec".into(),
        108..=123 if end <= 124 => range("ttmp", (idx - sreg::TTMP0) as u32, count),
        _ => {
            let parts: Vec<String> = (0..count)
                .map(|k| sreg_single(idx.wrapping_add(k)))
                .collect();
            format!("[{}]", parts.join(","))
        }
    }
}

fn float_text(f: InlineFloat, f64_op: bool) -> &'static str {
    match f {
        InlineFloat::Half => "0.5",
        InlineFloat::NegHalf => "-0.5",
        InlineFloat::One => "1.0",
        InlineFloat::NegOne => "-1.0",
        InlineFloat::Two => "2.0",
        InlineFloat::NegTwo => "-2.0",
        InlineFloat::Four => "4.0",
        InlineFloat::NegFour => "-4.0",
        InlineFloat::InvTwoPi => {
            if f64_op {
                "0.15915494309189532"
            } else {
                "0.15915494"
            }
        }
    }
}

fn special_text(s: SpecialSrc) -> &'static str {
    match s {
        SpecialSrc::SharedBase => "src_shared_base",
        SpecialSrc::SharedLimit => "src_shared_limit",
        SpecialSrc::PrivateBase => "src_private_base",
        SpecialSrc::PrivateLimit => "src_private_limit",
        SpecialSrc::PopsExitingWaveId => "src_pops_exiting_wave_id",
        SpecialSrc::Vccz => "src_vccz",
        SpecialSrc::Execz => "src_execz",
        SpecialSrc::Scc => "src_scc",
        SpecialSrc::LdsDirect => "src_lds_direct",
    }
}

fn op(o: &Operand, i: &Instruction) -> String {
    match *o {
        Operand::Sreg { idx, count } => sreg_name(idx, count),
        Operand::Vreg { idx, count } => range("v", idx as u32, count),
        Operand::Int(v) => v.to_string(),
        Operand::Float(f) => float_text(f, i.name.ends_with("f64")).into(),
        Operand::Special(s) => special_text(s).into(),
        Operand::Literal(v) => format!("0x{v:x}"),
        Operand::Off => "off".into(),
    }
}

fn op_mod(o: &Operand, m: &SrcMods, i: &Instruction) -> String {
    let mut s = op(o, i);
    if m.sext {
        s = format!("sext({s})");
    }
    if m.abs {
        s = format!("|{s}|");
    }
    if m.neg {
        let is_const = matches!(o, Operand::Int(_) | Operand::Float(_) | Operand::Literal(_));
        s = if is_const && !m.abs {
            format!("neg({s})")
        } else {
            format!("-{s}")
        };
    }
    s
}

fn simm(i: &Instruction) -> u16 {
    if let Extra::Simm16(v) = i.extra { v } else { 0 }
}

fn hwreg(imm: u16) -> String {
    let id = imm & 0x3f;
    let offset = imm >> 6 & 0x1f;
    let size = (imm >> 11 & 0x1f) + 1;
    let name = match id {
        1 => "HW_REG_MODE",
        2 => "HW_REG_STATUS",
        3 => "HW_REG_TRAPSTS",
        4 => "HW_REG_HW_ID",
        5 => "HW_REG_GPR_ALLOC",
        6 => "HW_REG_LDS_ALLOC",
        7 => "HW_REG_IB_STS",
        15 => "HW_REG_SH_MEM_BASES",
        16 => "HW_REG_TBA_LO",
        17 => "HW_REG_TBA_HI",
        18 => "HW_REG_TMA_LO",
        19 => "HW_REG_TMA_HI",
        20 => "HW_REG_FLAT_SCR_LO",
        21 => "HW_REG_FLAT_SCR_HI",
        22 => "HW_REG_XNACK_MASK",
        23 => "HW_REG_HW_ID1",
        24 => "HW_REG_HW_ID2",
        25 => "HW_REG_POPS_PACKER",
        29 => "HW_REG_SHADER_CYCLES",
        _ => "",
    };
    let n = if name.is_empty() {
        id.to_string()
    } else {
        name.to_string()
    };
    if offset == 0 && size == 32 {
        format!("hwreg({n})")
    } else {
        format!("hwreg({n}, {offset}, {size})")
    }
}

fn sopk(s: &mut String, i: &Instruction) {
    let imm = simm(i);
    let first = |i: &Instruction| op(i.dst.first().or(i.src.first()).unwrap(), i);
    let _ = match i.name {
        "s_version" if imm == 4 => write!(s, "s_version UC_VERSION_GFX10"),
        "s_version" => write!(s, "s_version 0x{imm:x}"),
        "s_getreg_b32" => write!(s, "{} {}, {}", i.name, first(i), hwreg(imm)),
        "s_setreg_b32" => write!(s, "{} {}, {}", i.name, hwreg(imm), first(i)),
        "s_setreg_imm32_b32" => {
            let lit = i.src[0].const_u32().unwrap_or(0);
            write!(s, "{} {}, {}", i.name, hwreg(imm), lit)
        }
        "s_call_b64" | "s_subvector_loop_begin" | "s_subvector_loop_end" => {
            write!(s, "{} {}, {}", i.name, first(i), imm)
        }
        _ => write!(s, "{} {}, 0x{imm:x}", i.name, first(i)),
    };
}

fn sendmsg(imm: u16) -> String {
    let id = imm & 0xf;
    let opv = imm >> 4 & 7;
    let stream = imm >> 8 & 3;
    let name = match id {
        1 => "MSG_INTERRUPT",
        2 => "MSG_GS",
        3 => "MSG_GS_DONE",
        4 => "MSG_SAVEWAVE",
        5 => "MSG_STALL_WAVE_GEN",
        6 => "MSG_HALT_WAVES",
        7 => "MSG_ORDERED_PS_DONE",
        8 => "MSG_EARLY_PRIM_DEALLOC",
        9 => "MSG_GS_ALLOC_REQ",
        10 => "MSG_GET_DOORBELL",
        11 => "MSG_GET_DDID",
        15 => "MSG_SYSMSG",
        _ => return format!("sendmsg({id}, {opv}, {stream})"),
    };
    if imm >> 10 != 0 {
        return format!("0x{imm:x}");
    }
    match id {
        2 | 3 => {
            let o = ["GS_OP_NOP", "GS_OP_CUT", "GS_OP_EMIT", "GS_OP_EMIT_CUT"]
                .get(opv as usize)
                .copied();
            match o {
                Some(o) if opv == 0 => format!("sendmsg({name}, {o})"),
                Some(o) => format!("sendmsg({name}, {o}, {stream})"),
                None => format!("sendmsg({name}, {opv}, {stream})"),
            }
        }
        15 => {
            let o = [
                "",
                "SYSMSG_OP_ECC_ERR_INTERRUPT",
                "SYSMSG_OP_REG_RD",
                "SYSMSG_OP_HOST_TRAP_ACK",
                "SYSMSG_OP_TTRACE_PC",
            ]
            .get(opv as usize)
            .copied()
            .unwrap_or("");
            if o.is_empty() {
                format!("sendmsg({name}, {opv})")
            } else {
                format!("sendmsg({name}, {o})")
            }
        }
        _ if opv == 0 && stream == 0 => format!("sendmsg({name})"),
        _ => format!("sendmsg({name}, {opv}, {stream})"),
    }
}

fn sopp(s: &mut String, i: &Instruction) {
    let imm = simm(i);
    let n = i.name;
    let _ = match n {
        "s_barrier"
        | "s_wakeup"
        | "s_icache_inv"
        | "s_ttracedata"
        | "s_endpgm_saved"
        | "s_endpgm_ordered_ps_done"
        | "s_code_end" => write!(s, "{n}"),
        "s_endpgm" if imm == 0 => write!(s, "{n}"),
        "s_waitcnt" => {
            let vm = (imm & 0xf) | (imm >> 14 & 3) << 4;
            let exp = imm >> 4 & 7;
            let lgkm = imm >> 8 & 0x3f;
            let mut parts = vec![];
            if vm != 63 {
                parts.push(format!("vmcnt({vm})"));
            }
            if exp != 7 {
                parts.push(format!("expcnt({exp})"));
            }
            if lgkm != 63 {
                parts.push(format!("lgkmcnt({lgkm})"));
            }
            if parts.is_empty() {
                parts = vec![
                    format!("vmcnt({vm})"),
                    format!("expcnt({exp})"),
                    format!("lgkmcnt({lgkm})"),
                ];
            }
            write!(s, "{n} {}", parts.join(" "))
        }
        "s_sendmsg" | "s_sendmsghalt" => write!(s, "{n} {}", sendmsg(imm)),
        "s_waitcnt_depctr" => write!(s, "{n} {}", depctr(imm)),
        "s_round_mode" | "s_inst_prefetch" | "s_clause" | "s_ttracedata_imm" => {
            write!(s, "{n} 0x{imm:x}")
        }
        _ if i.is_branch() => write!(s, "{n} {imm}"),
        // s_endpgm N prints decimal; other plain immediates print decimal
        // when inline-representable (0..=64) and hex otherwise.
        "s_endpgm" => write!(s, "{n} {imm}"),
        _ if imm <= 64 => write!(s, "{n} {imm}"),
        _ => write!(s, "{n} 0x{imm:x}"),
    };
}

/// `s_waitcnt_depctr` operand: symbolic when the reserved bits [6:5] are
/// clear, listing only fields that differ from their "no wait" default.
fn depctr(imm: u16) -> String {
    if imm >> 5 & 3 != 0 {
        return format!("0x{imm:x}");
    }
    let fields = [
        ("depctr_hold_cnt", imm >> 7 & 1, 1),
        ("depctr_va_vdst", imm >> 12 & 0xf, 0xf),
        ("depctr_va_sdst", imm >> 9 & 7, 7),
        ("depctr_va_ssrc", imm >> 8 & 1, 1),
        ("depctr_vm_vsrc", imm >> 2 & 7, 7),
        ("depctr_va_vcc", imm >> 1 & 1, 1),
        ("depctr_sa_sdst", imm & 1, 1),
    ];
    let parts: Vec<String> = fields
        .iter()
        .filter(|f| f.1 != f.2)
        .map(|f| format!("{}({})", f.0, f.1))
        .collect();
    if parts.is_empty() {
        format!("0x{imm:x}")
    } else {
        parts.join(" ")
    }
}

fn smem(s: &mut String, i: &Instruction) {
    let Extra::Smem { offset, glc, dlc } = i.extra else {
        return;
    };
    s.push_str(i.name);
    let mut ops: Vec<String> = i.dst.iter().map(|o| op(o, i)).collect();
    let is_mem = i.name.starts_with("s_load")
        || i.name.starts_with("s_buffer_load")
        || i.name.starts_with("s_atc_probe");
    if is_mem {
        let has_soff = i.src.len()
            == if i.name.starts_with("s_atc_probe") {
                3
            } else {
                2
            };
        ops.extend(i.src.iter().map(|o| op(o, i)));
        let off = if offset < 0 {
            format!("-0x{:x}", -(offset as i64))
        } else {
            format!("0x{offset:x}")
        };
        if has_soff {
            if offset != 0 {
                let last = ops.pop().unwrap();
                ops.push(format!("{last} offset:{off}"));
            }
        } else if offset == 0 && !i.name.starts_with("s_atc_probe") {
            ops.push("null".into());
        } else {
            ops.push(off);
        }
    }
    if !ops.is_empty() {
        let _ = write!(s, " {}", ops.join(", "));
    }
    let loads = i.name.starts_with("s_load") || i.name.starts_with("s_buffer_load");
    let (glc, dlc) = (glc && loads, dlc && loads);
    if glc {
        s.push_str(" glc");
    }
    if dlc {
        s.push_str(" dlc");
    }
}

const SEL: [&str; 7] = [
    "BYTE_0", "BYTE_1", "BYTE_2", "BYTE_3", "WORD_0", "WORD_1", "DWORD",
];
const UNUSED: [&str; 3] = ["UNUSED_PAD", "UNUSED_SEXT", "UNUSED_PRESERVE"];

fn sel(v: u8) -> &'static str {
    SEL.get(v as usize).copied().unwrap_or("?")
}

fn dpp_ctrl(ctrl: u16) -> String {
    match ctrl {
        0x000..=0x0ff => format!(
            "quad_perm:[{},{},{},{}]",
            ctrl & 3,
            ctrl >> 2 & 3,
            ctrl >> 4 & 3,
            ctrl >> 6 & 3
        ),
        0x101..=0x10f => format!("row_shl:{}", ctrl & 0xf),
        0x111..=0x11f => format!("row_shr:{}", ctrl & 0xf),
        0x121..=0x12f => format!("row_ror:{}", ctrl & 0xf),
        0x140 => "row_mirror".into(),
        0x141 => "row_half_mirror".into(),
        0x150..=0x15f => format!("row_share:{}", ctrl & 0xf),
        0x160..=0x16f => format!("row_xmask:{}", ctrl & 0xf),
        _ => format!("dpp_ctrl:0x{ctrl:x}"),
    }
}

fn omod_text(omod: u8) -> &'static str {
    match omod {
        1 => " mul:2",
        2 => " mul:4",
        3 => " div:2",
        _ => "",
    }
}

fn bits(v: u8, n: usize) -> String {
    let parts: Vec<String> = (0..n).map(|k| (v >> k & 1).to_string()).collect();
    format!("[{}]", parts.join(","))
}

fn valu(s: &mut String, i: &Instruction) {
    let Extra::Valu {
        clamp,
        omod,
        op_sel,
        dpp,
        sdwa,
    } = i.extra
    else {
        // v_interp_*_f16 (VOP3 with attribute operand).
        if let Extra::Vintrp { attr, chan, high } = i.extra {
            let _ = write!(
                s,
                "{} {}, {}, attr{attr}.{}",
                i.name,
                op(&i.dst[0], i),
                op_mod(&i.src[0], &i.mods[0], i),
                b"xyzw"[chan as usize] as char
            );
            if i.src.len() > 1 {
                let _ = write!(s, ", {}", op_mod(&i.src[1], &i.mods[1], i));
            }
            if high {
                s.push_str(" high");
            }
        } else {
            s.push_str(i.name);
        }
        return;
    };
    s.push_str(i.name);
    let no_suffix = matches!(
        i.name,
        "v_nop"
            | "v_readfirstlane_b32"
            | "v_swap_b32"
            | "v_swaprel_b32"
            | "v_dot4c_i32_i8"
            | "v_dot2c_f32_f16"
            | "v_pk_fmac_f16"
    ) || i.name.contains("fmamk")
        || i.name.contains("fmaak");
    if sdwa.is_some() {
        s.push_str("_sdwa");
    } else if dpp.is_some() {
        s.push_str("_dpp");
    } else if i.enc == Encoding::Vop3 {
        if i.promoted {
            s.push_str("_e64");
        }
    } else if !no_suffix {
        s.push_str("_e32");
    }
    let mut ops: Vec<String> = i.dst.iter().map(|o| op(o, i)).collect();
    ops.extend(i.src.iter().zip(&i.mods).map(|(o, m)| op_mod(o, m, i)));
    if !ops.is_empty() {
        let _ = write!(s, " {}", ops.join(", "));
    }
    if let Some(sd) = sdwa {
        if clamp {
            s.push_str(" clamp");
        }
        s.push_str(omod_text(omod));
        match i.enc {
            Encoding::Vop2 => {
                let _ = write!(
                    s,
                    " dst_sel:{} dst_unused:{} src0_sel:{} src1_sel:{}",
                    sel(sd.dst_sel),
                    UNUSED.get(sd.dst_unused as usize).unwrap_or(&"?"),
                    sel(sd.src0_sel),
                    sel(sd.src1_sel)
                );
            }
            Encoding::Vop1 => {
                let _ = write!(
                    s,
                    " dst_sel:{} dst_unused:{} src0_sel:{}",
                    sel(sd.dst_sel),
                    UNUSED.get(sd.dst_unused as usize).unwrap_or(&"?"),
                    sel(sd.src0_sel)
                );
            }
            _ => {
                let _ = write!(
                    s,
                    " src0_sel:{} src1_sel:{}",
                    sel(sd.src0_sel),
                    sel(sd.src1_sel)
                );
            }
        }
        return;
    }
    match dpp {
        Some(Dpp::Dpp16 {
            ctrl,
            row_mask,
            bank_mask,
            bound_ctrl,
            fi,
        }) => {
            let _ = write!(
                s,
                " {} row_mask:0x{row_mask:x} bank_mask:0x{bank_mask:x}",
                dpp_ctrl(ctrl)
            );
            if bound_ctrl {
                s.push_str(" bound_ctrl:1");
            }
            if fi {
                s.push_str(" fi:1");
            }
            return;
        }
        Some(Dpp::Dpp8 { sel, fi }) => {
            let v: Vec<String> = sel.iter().map(|x| x.to_string()).collect();
            let _ = write!(s, " dpp8:[{}]", v.join(","));
            if fi {
                s.push_str(" fi:1");
            }
            return;
        }
        None => {}
    }
    if i.enc == Encoding::Vop3 {
        let opsel_ok = !i.promoted && lookup_vop3(i.opcode).is_some_and(|e| e.2);
        if opsel_ok && op_sel != 0 {
            if i.name.starts_with("v_permlane") {
                let _ = write!(s, " op_sel:{}", bits(op_sel, 2));
            } else {
                let n = i.src.len();
                let v = (op_sel & ((1 << n) - 1)) | (op_sel >> 3 & 1) << n;
                let _ = write!(s, " op_sel:{}", bits(v, n + 1));
            }
        }
        if clamp {
            s.push_str(" clamp");
        }
        s.push_str(omod_text(omod));
    }
}

fn vop3p(s: &mut String, i: &Instruction) {
    let Extra::Vop3p {
        clamp,
        op_sel,
        op_sel_hi,
        neg_lo,
        neg_hi,
    } = i.extra
    else {
        return;
    };
    let n = i.src.len();
    let mix = i.name.starts_with("v_fma_mix");
    let all = ((1u16 << n) - 1) as u8;
    let mut ops: Vec<String> = i.dst.iter().map(|o| op(o, i)).collect();
    for (k, (o, m)) in i.src.iter().zip(&i.mods).enumerate() {
        // Mixed-precision sources selected as f16 (op_sel_hi bit set) print
        // their literal as a 16-bit value, as the oracle does. The decoded
        // operand keeps all 32 bits (op_sel may pick the high half).
        match *o {
            Operand::Literal(v) if mix && op_sel_hi >> k & 1 != 0 => {
                ops.push(op_mod(&Operand::Literal(v & 0xffff), m, i))
            }
            _ => ops.push(op_mod(o, m, i)),
        }
    }
    let _ = write!(s, "{} {}", i.name, ops.join(", "));
    // Integer dot products carry no op_sel modifiers in the oracle syntax; the
    // hardware still applies op_sel to inline constants/literals (used by the
    // compiler to place a 16-bit constant in the high half), so print them only
    // when op_sel is non-zero (an encoding the oracle cannot represent).
    let int_dot = matches!(
        i.name,
        "v_dot2_i32_i16"
            | "v_dot2_u32_u16"
            | "v_dot4_i32_i8"
            | "v_dot4_u32_u8"
            | "v_dot8_i32_i4"
            | "v_dot8_u32_u4"
    );
    if int_dot && op_sel & all == 0 {
        if clamp {
            s.push_str(" clamp");
        }
        return;
    }
    if op_sel & all != 0 {
        let _ = write!(s, " op_sel:{}", bits(op_sel & all, n));
    }
    let hi = op_sel_hi & all;
    if (mix && hi != 0) || (!mix && hi != all) {
        let _ = write!(s, " op_sel_hi:{}", bits(hi, n));
    }
    if !mix {
        if neg_lo & all != 0 {
            let _ = write!(s, " neg_lo:{}", bits(neg_lo & all, n));
        }
        if neg_hi & all != 0 {
            let _ = write!(s, " neg_hi:{}", bits(neg_hi & all, n));
        }
    }
    if clamp {
        s.push_str(" clamp");
    }
}

fn vintrp(s: &mut String, i: &Instruction) {
    let Extra::Vintrp { attr, chan, .. } = i.extra else {
        return;
    };
    let src = match (i.name, i.src[0]) {
        ("v_interp_mov_f32", Operand::Int(p)) => ["p10", "p20", "p0"]
            .get(p as usize)
            .copied()
            .unwrap_or("p?")
            .to_string(),
        _ => op(&i.src[0], i),
    };
    let _ = write!(
        s,
        "{}_e32 {}, {}, attr{attr}.{}",
        i.name,
        op(&i.dst[0], i),
        src,
        b"xyzw"[chan as usize] as char
    );
}

fn swizzle(imm: u16) -> String {
    if imm >= 0xc000 {
        return if imm >= 0xe000 {
            format!("swizzle(FFT,{})", imm & 0x1f)
        } else {
            format!("swizzle(ROTATE,{},{})", imm >> 10 & 1, imm >> 5 & 0x1f)
        };
    }
    if imm & 0xff00 == 0x8000 {
        return format!(
            "swizzle(QUAD_PERM,{},{},{},{})",
            imm & 3,
            imm >> 2 & 3,
            imm >> 4 & 3,
            imm >> 6 & 3
        );
    }
    if imm & 0x8000 != 0 {
        return imm.to_string();
    }
    let (and, or, xor) = (imm & 0x1f, imm >> 5 & 0x1f, imm >> 10 & 0x1f);
    if and == 0x1f && or == 0 && xor.count_ones() == 1 {
        return format!("swizzle(SWAP,{xor})");
    }
    if and == 0x1f && or == 0 && xor > 0 && (xor + 1).is_power_of_two() {
        return format!("swizzle(REVERSE,{})", xor + 1);
    }
    let group = 0x1f - and + 1;
    if group > 1 && group.is_power_of_two() && or < group && xor == 0 {
        return format!("swizzle(BROADCAST,{group},{or})");
    }
    let mask: String = (0..5)
        .rev()
        .map(|b| {
            let m = 1 << b;
            match (and & m != 0, or & m != 0, xor & m != 0) {
                (false, false, _) => '0',
                (false, true, _) => '1',
                (true, _, false) => 'p',
                (true, _, true) => 'i',
            }
        })
        .collect();
    format!("swizzle(BITMASK_PERM,\"{mask}\")")
}

fn ds(s: &mut String, i: &Instruction) {
    let Extra::Ds {
        offset0,
        offset1,
        gds,
    } = i.extra
    else {
        return;
    };
    s.push_str(i.name);
    let ops: Vec<String> = i.dst.iter().chain(i.src.iter()).map(|o| op(o, i)).collect();
    if !ops.is_empty() {
        let _ = write!(s, " {}", ops.join(", "));
    }
    let two = i.name.contains("2_") || i.name.contains("2st64");
    if two {
        if offset0 != 0 {
            let _ = write!(s, " offset0:{offset0}");
        }
        if offset1 != 0 {
            let _ = write!(s, " offset1:{offset1}");
        }
    } else {
        let off = (offset1 as u16) << 8 | offset0 as u16;
        if off != 0 {
            if i.name == "ds_swizzle_b32" {
                let _ = write!(s, " offset:{}", swizzle(off));
            } else {
                let _ = write!(s, " offset:{off}");
            }
        }
    }
    if gds {
        s.push_str(" gds");
    }
}

/// gfx10 unified buffer format names (MTBUF `format:`), index = encoding.
const BUF_FMT: [&str; 78] = [
    "BUF_FMT_INVALID",
    "BUF_FMT_8_UNORM",
    "BUF_FMT_8_SNORM",
    "BUF_FMT_8_USCALED",
    "BUF_FMT_8_SSCALED",
    "BUF_FMT_8_UINT",
    "BUF_FMT_8_SINT",
    "BUF_FMT_16_UNORM",
    "BUF_FMT_16_SNORM",
    "BUF_FMT_16_USCALED",
    "BUF_FMT_16_SSCALED",
    "BUF_FMT_16_UINT",
    "BUF_FMT_16_SINT",
    "BUF_FMT_16_FLOAT",
    "BUF_FMT_8_8_UNORM",
    "BUF_FMT_8_8_SNORM",
    "BUF_FMT_8_8_USCALED",
    "BUF_FMT_8_8_SSCALED",
    "BUF_FMT_8_8_UINT",
    "BUF_FMT_8_8_SINT",
    "BUF_FMT_32_UINT",
    "BUF_FMT_32_SINT",
    "BUF_FMT_32_FLOAT",
    "BUF_FMT_16_16_UNORM",
    "BUF_FMT_16_16_SNORM",
    "BUF_FMT_16_16_USCALED",
    "BUF_FMT_16_16_SSCALED",
    "BUF_FMT_16_16_UINT",
    "BUF_FMT_16_16_SINT",
    "BUF_FMT_16_16_FLOAT",
    "BUF_FMT_10_11_11_UNORM",
    "BUF_FMT_10_11_11_SNORM",
    "BUF_FMT_10_11_11_USCALED",
    "BUF_FMT_10_11_11_SSCALED",
    "BUF_FMT_10_11_11_UINT",
    "BUF_FMT_10_11_11_SINT",
    "BUF_FMT_10_11_11_FLOAT",
    "BUF_FMT_11_11_10_UNORM",
    "BUF_FMT_11_11_10_SNORM",
    "BUF_FMT_11_11_10_USCALED",
    "BUF_FMT_11_11_10_SSCALED",
    "BUF_FMT_11_11_10_UINT",
    "BUF_FMT_11_11_10_SINT",
    "BUF_FMT_11_11_10_FLOAT",
    "BUF_FMT_10_10_10_2_UNORM",
    "BUF_FMT_10_10_10_2_SNORM",
    "BUF_FMT_10_10_10_2_USCALED",
    "BUF_FMT_10_10_10_2_SSCALED",
    "BUF_FMT_10_10_10_2_UINT",
    "BUF_FMT_10_10_10_2_SINT",
    "BUF_FMT_2_10_10_10_UNORM",
    "BUF_FMT_2_10_10_10_SNORM",
    "BUF_FMT_2_10_10_10_USCALED",
    "BUF_FMT_2_10_10_10_SSCALED",
    "BUF_FMT_2_10_10_10_UINT",
    "BUF_FMT_2_10_10_10_SINT",
    "BUF_FMT_8_8_8_8_UNORM",
    "BUF_FMT_8_8_8_8_SNORM",
    "BUF_FMT_8_8_8_8_USCALED",
    "BUF_FMT_8_8_8_8_SSCALED",
    "BUF_FMT_8_8_8_8_UINT",
    "BUF_FMT_8_8_8_8_SINT",
    "BUF_FMT_32_32_UINT",
    "BUF_FMT_32_32_SINT",
    "BUF_FMT_32_32_FLOAT",
    "BUF_FMT_16_16_16_16_UNORM",
    "BUF_FMT_16_16_16_16_SNORM",
    "BUF_FMT_16_16_16_16_USCALED",
    "BUF_FMT_16_16_16_16_SSCALED",
    "BUF_FMT_16_16_16_16_UINT",
    "BUF_FMT_16_16_16_16_SINT",
    "BUF_FMT_16_16_16_16_FLOAT",
    "BUF_FMT_32_32_32_UINT",
    "BUF_FMT_32_32_32_SINT",
    "BUF_FMT_32_32_32_FLOAT",
    "BUF_FMT_32_32_32_32_UINT",
    "BUF_FMT_32_32_32_32_SINT",
    "BUF_FMT_32_32_32_32_FLOAT",
];

fn mubuf(s: &mut String, i: &Instruction) {
    let Extra::Mubuf {
        offset,
        offen,
        idxen,
        glc,
        slc,
        dlc,
        lds,
        tfe,
        format,
    } = i.extra
    else {
        return;
    };
    s.push_str(i.name);
    if i.src.is_empty() {
        return;
    }
    let ops: Vec<String> = if i.src.len() == 4 {
        i.src.iter().map(|o| op(o, i)).collect()
    } else {
        i.dst.iter().chain(i.src.iter()).map(|o| op(o, i)).collect()
    };
    let _ = write!(s, " {}", ops.join(", "));
    if let Some(f) = format
        && f != 1
    {
        match BUF_FMT.get(f as usize) {
            Some(n) => {
                let _ = write!(s, " format:[{n}]");
            }
            None => {
                let _ = write!(s, " format:{f}");
            }
        }
    }
    if idxen {
        s.push_str(" idxen");
    }
    if offen {
        s.push_str(" offen");
    }
    if offset != 0 {
        let _ = write!(s, " offset:{offset}");
    }
    for (b, t) in [
        (glc, " glc"),
        (slc, " slc"),
        (dlc, " dlc"),
        (lds, " lds"),
        (tfe, " tfe"),
    ] {
        if b {
            s.push_str(t);
        }
    }
}

const DIM: [&str; 8] = [
    "1D",
    "2D",
    "3D",
    "CUBE",
    "1D_ARRAY",
    "2D_ARRAY",
    "2D_MSAA",
    "2D_MSAA_ARRAY",
];

fn mimg(s: &mut String, i: &Instruction) {
    let Extra::Mimg {
        dmask,
        dim,
        unorm,
        glc,
        slc,
        dlc,
        r128,
        a16,
        tfe,
        lwe,
        d16,
        nsa,
    } = i.extra
    else {
        return;
    };
    let store_like = i.name.starts_with("image_store") || i.name.starts_with("image_atomic");
    let mut regs: Vec<&Operand> = if store_like {
        i.src.iter().collect()
    } else {
        i.dst.iter().chain(i.src.iter()).collect()
    };
    let vdata = op(regs.remove(0), i);
    let sampled =
        i.name.contains("sample") || i.name.contains("gather4") || i.name.contains("get_lod");
    let tail = if sampled { 2 } else { 1 };
    let addrs: Vec<String> = regs[..regs.len() - tail].iter().map(|o| op(o, i)).collect();
    let rest: Vec<String> = regs[regs.len() - tail..].iter().map(|o| op(o, i)).collect();
    let addr = if nsa {
        format!("[{}]", addrs.join(", "))
    } else {
        addrs.join(", ")
    };
    let _ = write!(s, "{} {}, {}, {}", i.name, vdata, addr, rest.join(", "));
    if !i.name.contains("bvh") {
        if dmask != 0 {
            let _ = write!(s, " dmask:0x{dmask:x}");
        }
        let _ = write!(s, " dim:SQ_RSRC_IMG_{}", DIM[dim as usize]);
    }
    let bvh = i.name.contains("bvh");
    for (b, t) in [
        (unorm && !bvh, " unorm"),
        (glc, " glc"),
        (slc, " slc"),
        (dlc, " dlc"),
        (r128 && !i.name.contains("bvh"), " r128"),
        (a16, " a16"),
        (tfe, " tfe"),
        (lwe, " lwe"),
        (d16, " d16"),
    ] {
        if b {
            s.push_str(t);
        }
    }
}

fn flat(s: &mut String, i: &Instruction) {
    let Extra::Flat {
        offset,
        glc,
        slc,
        dlc,
        lds,
        ..
    } = i.extra
    else {
        return;
    };
    let atomic = i.name.contains("atomic");
    let ops: Vec<String> = if atomic {
        i.dst.iter().chain(i.src.iter()).map(|o| op(o, i)).collect()
    } else {
        i.dst.iter().chain(i.src.iter()).map(|o| op(o, i)).collect()
    };
    let _ = write!(s, "{} {}", i.name, ops.join(", "));
    if offset != 0 {
        let _ = write!(s, " offset:{offset}");
    }
    for (b, t) in [(glc, " glc"), (slc, " slc"), (dlc, " dlc"), (lds, " lds")] {
        if b {
            s.push_str(t);
        }
    }
}

fn exp(s: &mut String, i: &Instruction) {
    let Extra::Exp {
        target,
        en,
        compr,
        done,
        vm,
    } = i.extra
    else {
        return;
    };
    let t = match target {
        0..=7 => format!("mrt{target}"),
        8 => "mrtz".into(),
        9 => "null".into(),
        12..=16 => format!("pos{}", target - 12),
        20 => "prim".into(),
        32..=63 => format!("param{}", target - 32),
        _ => format!("invalid_target_{target}"),
    };
    let srcs: Vec<String> = (0..4)
        .map(|k| {
            if en >> k & 1 == 0 {
                "off".to_string()
            } else {
                let r = if compr {
                    if k < 2 { &i.src[0] } else { &i.src[1] }
                } else {
                    &i.src[k]
                };
                op(r, i)
            }
        })
        .collect();
    let _ = write!(s, "exp {t}, {}", srcs.join(", "));
    for (b, x) in [(done, " done"), (compr, " compr"), (vm, " vm")] {
        if b {
            s.push_str(x);
        }
    }
}
