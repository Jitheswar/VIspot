//! Translation IR design: register model, def/use (explicit + implicit),
//! liveness and SSA phi planning, and per-instruction lane semantics.
//!
//! # Execution model mapping (RDNA2 wave -> SPIR-V subgroup)
//!
//! * One wave lane = one SPIR-V invocation. Pipelines are created with
//!   `VK_EXT_subgroup_size_control` `requiredSubgroupSize` = 32 or 64 (from
//!   the ACCC wave flag) and full subgroups, so `gl_SubgroupInvocationID` is
//!   the hardware lane id and `gl_SubgroupSize` the wave size.
//! * **VGPRs** become per-invocation SSA values (`u32`, reinterpreted as
//!   `f32`/`f16x2`/`i8x4` at use sites).
//! * **SGPRs** become *uniform* SSA values (identical in every invocation).
//! * **EXEC** is split into a per-invocation predicate `active: bool` plus,
//!   when EXEC is read as data, the wave mask `subgroupBallot(active)`.
//!   Writing EXEC from an SGPR mask sets `active = (mask >> lane) & 1`.
//! * **VCC** and any SGPR written by `v_cmp*` are lane masks: they are kept as
//!   a per-invocation `bool` when only consumed per-lane (`v_cndmask`,
//!   carry-in) and materialised as `subgroupBallot` when used as scalar data.
//! * **SCC** is a uniform `bool`.
//! * Divergence: SPIR-V control flow mirrors the *uniform* machine CFG
//!   ([`crate::cfg`]); per-lane effects are predicated on `active` with
//!   `OpSelect` (VGPR writes keep the old value in inactive lanes) or guarded
//!   stores/atomics. Cross-lane operations (`v_readlane`, `v_readfirstlane`,
//!   DPP, `v_permlane*`, `ds_swizzle`/`ds_(b)permute`, `v_mbcnt`) therefore
//!   always execute in uniform control flow with all invocations present,
//!   which matches hardware behaviour of reading inactive lanes.

use crate::cfg::Cfg;
use crate::isa::{Dpp, Encoding, Extra, Instruction, Operand, sreg};
use std::collections::{BTreeMap, BTreeSet};

/// One 32-bit architectural register (or flag).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum Reg {
    S(u8),
    V(u8),
    VccLo,
    VccHi,
    ExecLo,
    ExecHi,
    M0,
    Ttmp(u8),
    Scc,
}

impl Reg {
    pub fn class(&self) -> RegClass {
        match self {
            Reg::S(_) | Reg::Ttmp(_) | Reg::M0 => RegClass::Scalar,
            Reg::V(_) => RegClass::Vector,
            Reg::VccLo | Reg::VccHi => RegClass::Vcc,
            Reg::ExecLo | Reg::ExecHi => RegClass::Exec,
            Reg::Scc => RegClass::Scc,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum RegClass {
    Scalar,
    Vector,
    Vcc,
    Exec,
    Scc,
}

/// Expands an operand into the 32-bit registers it names.
pub fn regs_of(o: &Operand) -> Vec<Reg> {
    match *o {
        Operand::Vreg { idx, count } => (0..count).map(|k| Reg::V(idx.wrapping_add(k))).collect(),
        Operand::Sreg { idx, count } => (0..count)
            .filter_map(|k| {
                let r = idx.wrapping_add(k);
                Some(match r {
                    0..=105 => Reg::S(r),
                    sreg::VCC_LO => Reg::VccLo,
                    sreg::VCC_HI => Reg::VccHi,
                    108..=123 => Reg::Ttmp(r - sreg::TTMP0),
                    sreg::M0 => Reg::M0,
                    sreg::EXEC_LO => Reg::ExecLo,
                    sreg::EXEC_HI => Reg::ExecHi,
                    _ => return None, // null
                })
            })
            .collect(),
        _ => vec![],
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DefUse {
    pub defs: BTreeSet<Reg>,
    pub uses: BTreeSet<Reg>,
}

fn scalar_writes_scc(i: &Instruction) -> bool {
    let n = i.name;
    match i.enc {
        Encoding::Sopc => true,
        Encoding::Sopk => n.starts_with("s_cmpk_") || n == "s_addk_i32",
        Encoding::Sop2 => {
            !(n.starts_with("s_cselect")
                || n.starts_with("s_bfm")
                || n.starts_with("s_mul")
                || n.starts_with("s_pack"))
        }
        Encoding::Sop1 => {
            ["s_not_", "s_wqm_", "s_bcnt", "s_quadmask", "s_abs_"]
                .iter()
                .any(|p| n.starts_with(p))
                || n.contains("saveexec")
                || n.contains("wrexec")
        }
        _ => false,
    }
}

fn reads_scc(i: &Instruction) -> bool {
    matches!(
        i.name,
        "s_addc_u32" | "s_subb_u32" | "s_cbranch_scc0" | "s_cbranch_scc1" | "s_cmovk_i32"
    ) || i.name.starts_with("s_cselect")
        || i.name.starts_with("s_cmov_")
}

fn is_vector(i: &Instruction) -> bool {
    matches!(
        i.enc,
        Encoding::Vop1
            | Encoding::Vop2
            | Encoding::Vopc
            | Encoding::Vop3
            | Encoding::Vop3p
            | Encoding::Vintrp
            | Encoding::Ds
            | Encoding::Mubuf
            | Encoding::Mtbuf
            | Encoding::Mimg
            | Encoding::Flat
            | Encoding::Exp
    )
}

/// Explicit plus implicit register definitions and uses of `i`.
pub fn def_use(i: &Instruction, wave64: bool) -> DefUse {
    let mut du = DefUse::default();
    for d in &i.dst {
        du.defs.extend(regs_of(d));
    }
    for s in &i.src {
        du.uses.extend(regs_of(s));
    }
    let exec = |set: &mut BTreeSet<Reg>| {
        set.insert(Reg::ExecLo);
        if wave64 {
            set.insert(Reg::ExecHi);
        }
    };
    let vcc = |set: &mut BTreeSet<Reg>| {
        set.insert(Reg::VccLo);
        if wave64 {
            set.insert(Reg::VccHi);
        }
    };
    if scalar_writes_scc(i) {
        du.defs.insert(Reg::Scc);
    }
    if reads_scc(i) {
        du.uses.insert(Reg::Scc);
    }
    if is_vector(i) && i.name != "v_nop" {
        exec(&mut du.uses);
    }
    if i.name.starts_with("v_cmpx") || i.name.contains("saveexec") || i.name.contains("wrexec") {
        exec(&mut du.defs);
        exec(&mut du.uses);
    }
    match i.name {
        "s_cbranch_execz" | "s_cbranch_execnz" => exec(&mut du.uses),
        "s_cbranch_vccz" | "s_cbranch_vccnz" | "v_div_fmas_f32" | "v_div_fmas_f64" => {
            vcc(&mut du.uses)
        }
        "s_sendmsg" | "s_sendmsghalt" => {
            du.uses.insert(Reg::M0);
        }
        n if n.contains("movrel") || n.starts_with("v_interp") || n.starts_with("ds_gws") => {
            du.uses.insert(Reg::M0);
        }
        _ => {}
    }
    // Fused-multiply-accumulate forms read their destination.
    if i.name.contains("fmac") || i.name.starts_with("v_dot2c") || i.name.starts_with("v_dot4c") {
        for d in &i.dst {
            du.uses.extend(regs_of(d));
        }
    }
    // Partial writes (SDWA dst_unused:PRESERVE, d16_hi loads, DPP) read the old value.
    if let Extra::Valu { sdwa: Some(s), .. } = i.extra
        && s.dst_unused == 2
    {
        for d in &i.dst {
            du.uses.extend(regs_of(d));
        }
    }
    du
}

/// Per-block liveness over the machine CFG.
#[derive(Debug, Clone)]
pub struct Liveness {
    pub live_in: Vec<BTreeSet<Reg>>,
    pub live_out: Vec<BTreeSet<Reg>>,
    pub defs: Vec<BTreeSet<Reg>>,
}

pub fn liveness(cfg: &Cfg, insts: &[Instruction], wave64: bool) -> Liveness {
    let n = cfg.blocks.len();
    let mut gen_ = vec![BTreeSet::new(); n];
    let mut kill = vec![BTreeSet::new(); n];
    for (b, blk) in cfg.blocks.iter().enumerate() {
        for i in &insts[blk.first..=blk.last] {
            let du = def_use(i, wave64);
            for u in du.uses {
                if !kill[b].contains(&u) {
                    gen_[b].insert(u);
                }
            }
            kill[b].extend(du.defs);
        }
    }
    let mut live_in = vec![BTreeSet::new(); n];
    let mut live_out: Vec<BTreeSet<Reg>> = vec![BTreeSet::new(); n];
    let order: Vec<usize> = cfg.rpo().into_iter().rev().collect();
    let mut changed = true;
    while changed {
        changed = false;
        for &b in &order {
            let out: BTreeSet<Reg> = cfg.blocks[b]
                .succs
                .iter()
                .flat_map(|&(s, _)| live_in[s].iter().copied())
                .collect();
            let inn: BTreeSet<Reg> = gen_[b]
                .iter()
                .copied()
                .chain(out.difference(&kill[b]).copied())
                .collect();
            if inn != live_in[b] || out != live_out[b] {
                live_in[b] = inn;
                live_out[b] = out;
                changed = true;
            }
        }
    }
    Liveness {
        live_in,
        live_out,
        defs: kill,
    }
}

/// Minimal (pruned) SSA phi placement: iterated dominance frontiers of each
/// register's defining blocks, restricted to blocks where it is live-in.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct SsaPlan {
    /// (block, register) pairs needing a phi.
    pub phis: BTreeSet<(usize, Reg)>,
}

impl SsaPlan {
    pub fn count_by_class(&self) -> BTreeMap<RegClass, usize> {
        let mut m = BTreeMap::new();
        for (_, r) in &self.phis {
            *m.entry(r.class()).or_default() += 1;
        }
        m
    }
}

pub fn ssa_plan(cfg: &Cfg, live: &Liveness) -> SsaPlan {
    let n = cfg.blocks.len();
    let idom = cfg.dominators();
    let mut df = vec![BTreeSet::new(); n];
    for (b, blk) in cfg.blocks.iter().enumerate() {
        if blk.preds.len() < 2 || idom[b] == usize::MAX {
            continue;
        }
        for &p in &blk.preds {
            let mut runner = p;
            while runner != idom[b] && idom[runner] != usize::MAX {
                df[runner].insert(b);
                if idom[runner] == runner {
                    break;
                }
                runner = idom[runner];
            }
        }
    }
    let mut def_sites: BTreeMap<Reg, BTreeSet<usize>> = BTreeMap::new();
    for (b, d) in live.defs.iter().enumerate() {
        for r in d {
            def_sites.entry(*r).or_default().insert(b);
        }
    }
    let mut plan = SsaPlan::default();
    for (r, sites) in def_sites {
        let mut work: Vec<usize> = sites.iter().copied().collect();
        let mut has_phi = BTreeSet::new();
        while let Some(x) = work.pop() {
            for &y in &df[x] {
                if live.live_in[y].contains(&r) && has_phi.insert(y) {
                    plan.phis.insert((y, r));
                    if !sites.contains(&y) {
                        work.push(y);
                    }
                }
            }
        }
    }
    plan
}

/// How an instruction maps onto the SPIR-V execution model.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum LaneClass {
    /// Scalar ALU / SMEM: uniform values, no lane predication.
    Uniform,
    /// Per-lane ALU: plain SPIR-V arithmetic, result selected by `active`.
    PerLane,
    /// Reads other lanes: `v_readlane`, `v_readfirstlane`, `v_writelane`,
    /// DPP, `v_permlane*`, `v_mbcnt*`, `ds_swizzle`, `ds_(b)permute`
    /// -> subgroup shuffle / broadcast / ballot operations.
    CrossLane,
    /// Produces a wave mask consumed as scalar data (VOPC writing an SGPR
    /// pair or VCC) -> `subgroupBallot`.
    Ballot,
    /// Writes EXEC (predicate update).
    ExecWrite,
    /// Vector memory (buffer/image/flat): guarded by `active`.
    Memory,
    /// LDS (`ds_*`) -> `Workgroup` storage class.
    Lds,
    /// Branches, waits, barriers, program end.
    Control,
}

pub fn lane_class(i: &Instruction) -> LaneClass {
    let n = i.name;
    if matches!(
        n,
        "v_readlane_b32"
            | "v_readfirstlane_b32"
            | "v_writelane_b32"
            | "v_mbcnt_lo_u32_b32"
            | "v_mbcnt_hi_u32_b32"
    ) || n.starts_with("v_permlane")
        || matches!(n, "ds_swizzle_b32" | "ds_permute_b32" | "ds_bpermute_b32")
        || matches!(
            i.extra,
            Extra::Valu {
                dpp: Some(Dpp::Dpp16 { .. } | Dpp::Dpp8 { .. }),
                ..
            }
        )
    {
        return LaneClass::CrossLane;
    }
    if n.starts_with("v_cmpx")
        || n.contains("saveexec")
        || n.contains("wrexec")
        || i.dst.iter().any(Operand::is_exec)
    {
        return LaneClass::ExecWrite;
    }
    match i.enc {
        Encoding::Sopp => LaneClass::Control,
        Encoding::Sop1 | Encoding::Sop2 | Encoding::Sopk | Encoding::Sopc | Encoding::Smem => {
            LaneClass::Uniform
        }
        Encoding::Ds => LaneClass::Lds,
        Encoding::Mubuf | Encoding::Mtbuf | Encoding::Mimg | Encoding::Flat | Encoding::Exp => {
            LaneClass::Memory
        }
        Encoding::Vopc => LaneClass::Ballot,
        Encoding::Vop3 if i.opcode < 0x100 => LaneClass::Ballot,
        _ => {
            // VOP3b carry-out / div_scale masks are lane bools used per lane.
            LaneClass::PerLane
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::isa::decode_all;

    fn asm(words: &[u32], wave64: bool) -> Vec<Instruction> {
        let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        decode_all(&bytes, wave64).unwrap()
    }

    #[test]
    fn implicit_operands() {
        // s_add_u32 s10, s8, 1 ; s_addc_u32 s11, s9, 0 ; v_cmpx_gt_u32 s13, v0
        let i = asm(&[0x800a_8108, 0x820b_8009, 0x7da8_000d], true);
        let a = def_use(&i[0], true);
        assert!(a.defs.contains(&Reg::Scc) && a.defs.contains(&Reg::S(10)));
        let b = def_use(&i[1], true);
        assert!(b.uses.contains(&Reg::Scc));
        let c = def_use(&i[2], true);
        assert!(c.defs.contains(&Reg::ExecLo) && c.defs.contains(&Reg::ExecHi));
        assert!(c.uses.contains(&Reg::V(0)) && c.uses.contains(&Reg::S(13)));
        assert_eq!(lane_class(&i[2]), LaneClass::ExecWrite);
        assert_eq!(lane_class(&i[0]), LaneClass::Uniform);
    }

    #[test]
    fn lane_classes() {
        // v_readlane_b32 s0, v1, s2 ; v_add_f32 v0, v1, v2 ; v_cmp_gt_u32 vcc_lo, s14, v0
        let i = asm(&[0xd760_0000, 0x0200_0501, 0x0600_0501, 0x7d88_000e], false);
        assert_eq!(lane_class(&i[0]), LaneClass::CrossLane);
        assert_eq!(lane_class(&i[1]), LaneClass::PerLane);
        assert_eq!(lane_class(&i[2]), LaneClass::Ballot);
        let du = def_use(&i[2], false);
        assert!(du.defs.contains(&Reg::VccLo) && !du.defs.contains(&Reg::VccHi));
    }

    #[test]
    fn liveness_and_phis() {
        // 0: s_cmp_eq_u32 s0, 0 ; 1: s_cbranch_scc1 +1 ; 2: s_mov_b32 s1, 1 ; 3: s_add_u32 s2, s1, s1 ; 4: s_endpgm
        // s1 is defined on one path only and live into block 2 -> one phi.
        let i = asm(
            &[
                0xbf06_8000,
                0xbf85_0001,
                0xbe81_0381,
                0x8002_0101,
                0xbf81_0000,
            ],
            false,
        );
        let cfg = Cfg::build(&i).unwrap();
        let live = liveness(&cfg, &i, false);
        assert!(live.live_in[0].contains(&Reg::S(0)));
        assert!(live.live_in[0].contains(&Reg::S(1)));
        let plan = ssa_plan(&cfg, &live);
        assert!(plan.phis.contains(&(2, Reg::S(1))));
        assert_eq!(plan.count_by_class().get(&RegClass::Scalar), Some(&1));
    }
}
