//! Control-flow analysis over decoded gfx10.3 programs.
//!
//! RDNA2 control flow has two layers:
//!
//! * **Wave-uniform branches** (`s_branch`, `s_cbranch_scc0/1`,
//!   `s_cbranch_vccz/vccnz`, `s_cbranch_execz/execnz`, `s_setpc_b64`). Every
//!   branch condition is a scalar value shared by the whole wave, so the
//!   machine CFG built here is *uniform*: all lanes of a wave follow it.
//! * **Per-lane divergence** expressed through the EXEC mask (`v_cmpx_*`,
//!   `s_and_saveexec_*`, `s_andn2_b32 exec, ...`, restores). The compiler has
//!   already linearised divergent if/else and loops; `s_cbranch_execz` only
//!   skips regions in which no lane is active.
//!
//! Translation plan (see `analysis/rdna2-translator.md`): keep SPIR-V control
//! flow uniform (mirroring this CFG, structured with selection/loop merges
//! computed from post-dominators and natural loops) and model EXEC as a
//! per-invocation predicate. This module computes blocks, edges, dominators,
//! post-dominators, natural loops, reducibility, and classifies EXEC events
//! so the structuriser can verify that every construct is well nested.

use crate::isa::{Encoding, Instruction, Operand, sreg};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum EdgeKind {
    Fallthrough,
    Taken,
    Jump,
}

/// Scalar condition of a conditional branch. All are wave-uniform.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum BranchCond {
    Scc0,
    Scc1,
    Vccz,
    Vccnz,
    Execz,
    Execnz,
    /// Debugger / trap conditions (cdbg*).
    Debug,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Block {
    /// Byte offsets `[start, end)` within the program.
    pub start: u32,
    pub end: u32,
    /// Instruction index range.
    pub first: usize,
    pub last: usize,
    pub succs: Vec<(usize, EdgeKind)>,
    pub preds: Vec<usize>,
    /// Condition when the block ends in a conditional branch.
    pub cond: Option<BranchCond>,
    /// Block ends the program (`s_endpgm*`).
    pub exits: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CfgError {
    /// Branch target does not fall on an instruction boundary.
    BadTarget { at: u32, target: u32 },
    /// Indirect control flow that could not be resolved to a constant target.
    Indirect { at: u32 },
}

impl fmt::Display for CfgError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            CfgError::BadTarget { at, target } => {
                write!(f, "branch at {at:#x} targets non-boundary {target:#x}")
            }
            CfgError::Indirect { at } => write!(f, "unresolved indirect branch at {at:#x}"),
        }
    }
}

impl std::error::Error for CfgError {}

#[derive(Debug, Clone)]
pub struct Cfg {
    pub blocks: Vec<Block>,
    /// `s_getpc_b64` + add + `s_setpc_b64` sequences resolved to constants:
    /// (setpc offset, target offset).
    pub resolved_indirect: Vec<(u32, u32)>,
}

fn cond_of(name: &str) -> Option<BranchCond> {
    Some(match name {
        "s_cbranch_scc0" => BranchCond::Scc0,
        "s_cbranch_scc1" => BranchCond::Scc1,
        "s_cbranch_vccz" => BranchCond::Vccz,
        "s_cbranch_vccnz" => BranchCond::Vccnz,
        "s_cbranch_execz" => BranchCond::Execz,
        "s_cbranch_execnz" => BranchCond::Execnz,
        n if n.starts_with("s_cbranch_cdbg") => BranchCond::Debug,
        _ => return None,
    })
}

/// Resolves `s_getpc_b64 s[a:b]; s_add_u32 sa, sa, K; s_addc_u32 sb, sb, 0;
/// s_setpc_b64 s[a:b]` (instructions may be interleaved with unrelated ones
/// that do not write s[a:b]) to an absolute byte target.
pub(crate) fn resolve_setpc(insts: &[Instruction], k: usize) -> Option<u32> {
    let Operand::Sreg { idx, count: 2 } = insts[k].src[0] else {
        return None;
    };
    let mut add: i64 = 0;
    for j in (0..k).rev() {
        let i = &insts[j];
        let writes = i.dst.iter().any(|d| match *d {
            Operand::Sreg { idx: r, count } => r < idx + 2 && idx < r + count,
            _ => false,
        });
        if !writes {
            continue;
        }
        match i.name {
            "s_getpc_b64" if i.dst[0] == (Operand::Sreg { idx, count: 2 }) => {
                return u32::try_from(i.offset as i64 + 4 + add).ok();
            }
            "s_add_u32" | "s_sub_u32"
                if i.dst[0] == Operand::sgpr(idx) && i.src[0] == Operand::sgpr(idx) =>
            {
                let c = i.src[1].const_u32()? as i32 as i64;
                add += if i.name == "s_add_u32" { c } else { -c };
            }
            "s_addc_u32" | "s_subb_u32"
                if i.dst[0] == Operand::sgpr(idx + 1) && i.src[1].const_u32() == Some(0) => {}
            _ => return None,
        }
    }
    None
}

impl Cfg {
    pub fn build(insts: &[Instruction]) -> Result<Cfg, CfgError> {
        let index: BTreeMap<u32, usize> = insts
            .iter()
            .enumerate()
            .map(|(k, i)| (i.offset, k))
            .collect();
        let lookup = |at: u32, t: u32| {
            index
                .get(&t)
                .copied()
                .ok_or(CfgError::BadTarget { at, target: t })
        };
        let mut leaders = BTreeSet::from([0usize]);
        let mut targets = vec![None; insts.len()];
        let mut resolved_indirect = Vec::new();
        for (k, i) in insts.iter().enumerate() {
            let target = if i.is_branch() {
                Some(i.branch_target().ok_or(CfgError::BadTarget {
                    at: i.offset,
                    target: 0,
                })?)
            } else if i.name == "s_setpc_b64" {
                let t = resolve_setpc(insts, k).ok_or(CfgError::Indirect { at: i.offset })?;
                resolved_indirect.push((i.offset, t));
                Some(t)
            } else if i.is_indirect() {
                return Err(CfgError::Indirect { at: i.offset });
            } else {
                None
            };
            if let Some(t) = target {
                let tk = lookup(i.offset, t)?;
                targets[k] = Some(tk);
                leaders.insert(tk);
            }
            if (target.is_some() || i.is_terminator()) && k + 1 < insts.len() {
                leaders.insert(k + 1);
            }
        }
        let starts: Vec<usize> = leaders.into_iter().filter(|&k| k < insts.len()).collect();
        let block_of = |k: usize| starts.partition_point(|&s| s <= k) - 1;
        let mut blocks: Vec<Block> = Vec::with_capacity(starts.len());
        for (b, &first) in starts.iter().enumerate() {
            let last = starts.get(b + 1).map_or(insts.len(), |&n| n) - 1;
            let li = &insts[last];
            let mut succs = Vec::new();
            let cond = cond_of(li.name);
            let jump = li.name == "s_branch" || li.name == "s_setpc_b64";
            if let Some(tk) = targets[last] {
                succs.push((
                    block_of(tk),
                    if jump {
                        EdgeKind::Jump
                    } else {
                        EdgeKind::Taken
                    },
                ));
            }
            let exits = li.is_terminator();
            if !jump && !exits && last + 1 < insts.len() {
                succs.push((b + 1, EdgeKind::Fallthrough));
            }
            blocks.push(Block {
                start: insts[first].offset,
                end: li.offset + li.size as u32,
                first,
                last,
                succs,
                preds: vec![],
                cond,
                exits,
            });
        }
        for b in 0..blocks.len() {
            for (s, _) in blocks[b].succs.clone() {
                if !blocks[s].preds.contains(&b) {
                    blocks[s].preds.push(b);
                }
            }
        }
        Ok(Cfg {
            blocks,
            resolved_indirect,
        })
    }

    /// Reverse post-order from the entry block (unreachable blocks omitted).
    pub fn rpo(&self) -> Vec<usize> {
        let n = self.blocks.len();
        let mut seen = vec![false; n];
        let mut post = Vec::with_capacity(n);
        let mut stack = vec![(0usize, 0usize)];
        if n == 0 {
            return post;
        }
        seen[0] = true;
        while let Some((b, i)) = stack.pop() {
            if let Some(&(s, _)) = self.blocks[b].succs.get(i) {
                stack.push((b, i + 1));
                if !seen[s] {
                    seen[s] = true;
                    stack.push((s, 0));
                }
            } else {
                post.push(b);
            }
        }
        post.reverse();
        post
    }

    /// Immediate dominators (`idom[entry] == entry`; unreachable = usize::MAX),
    /// Cooper-Harvey-Kennedy iterative algorithm.
    pub fn dominators(&self) -> Vec<usize> {
        let order = self.rpo();
        let preds: Vec<Vec<usize>> = self.blocks.iter().map(|b| b.preds.clone()).collect();
        idoms(self.blocks.len(), &order, &preds)
    }

    /// Immediate post-dominators over the reverse graph with a virtual exit
    /// node (index `blocks.len()`), which is the result for blocks whose only
    /// common post-dominator is program exit.
    pub fn post_dominators(&self) -> Vec<usize> {
        let n = self.blocks.len();
        let exit = n;
        // Reverse graph: preds' = succs, plus exit -> every exiting block.
        let mut rpreds: Vec<Vec<usize>> = vec![vec![]; n + 1];
        let mut rsuccs: Vec<Vec<usize>> = vec![vec![]; n + 1];
        for (b, blk) in self.blocks.iter().enumerate() {
            for &(s, _) in &blk.succs {
                rpreds[b].push(s);
                rsuccs[s].push(b);
            }
            if blk.exits || blk.succs.is_empty() {
                rpreds[b].push(exit);
                rsuccs[exit].push(b);
            }
        }
        // RPO of the reverse graph from the virtual exit.
        let mut seen = vec![false; n + 1];
        let mut post = Vec::new();
        let mut stack = vec![(exit, 0usize)];
        seen[exit] = true;
        while let Some((b, i)) = stack.pop() {
            if let Some(&s) = rsuccs[b].get(i) {
                stack.push((b, i + 1));
                if !seen[s] {
                    seen[s] = true;
                    stack.push((s, 0));
                }
            } else {
                post.push(b);
            }
        }
        post.reverse();
        idoms(n + 1, &post, &rpreds)
    }

    /// Natural loops: one per back edge `latch -> header` where the header
    /// dominates the latch. Returns `(header, latch, body blocks)`.
    pub fn natural_loops(&self) -> Vec<Loop> {
        let idom = self.dominators();
        let dominates = |a: usize, mut b: usize| {
            if idom[b] == usize::MAX {
                return false;
            }
            loop {
                if a == b {
                    return true;
                }
                if idom[b] == b {
                    return false;
                }
                b = idom[b];
            }
        };
        let mut loops = Vec::new();
        for (b, blk) in self.blocks.iter().enumerate() {
            for &(h, _) in &blk.succs {
                if dominates(h, b) {
                    let mut body = BTreeSet::from([h, b]);
                    let mut work = vec![b];
                    while let Some(x) = work.pop() {
                        if x == h {
                            continue;
                        }
                        for &p in &self.blocks[x].preds {
                            if body.insert(p) {
                                work.push(p);
                            }
                        }
                    }
                    let exits: BTreeSet<usize> = body
                        .iter()
                        .flat_map(|&x| self.blocks[x].succs.iter().map(|s| s.0))
                        .filter(|s| !body.contains(s))
                        .collect();
                    loops.push(Loop {
                        header: h,
                        latch: b,
                        body,
                        exits,
                    });
                }
            }
        }
        loops
    }

    /// True when every retreating edge (target earlier in RPO) is a back edge
    /// to a dominating header, i.e. the CFG is reducible.
    pub fn is_reducible(&self) -> bool {
        let order = self.rpo();
        let mut pos = vec![usize::MAX; self.blocks.len()];
        for (i, &b) in order.iter().enumerate() {
            pos[b] = i;
        }
        let idom = self.dominators();
        let dominates = |a: usize, mut b: usize| loop {
            if a == b {
                return true;
            }
            if idom[b] == b || idom[b] == usize::MAX {
                return false;
            }
            b = idom[b];
        };
        self.blocks.iter().enumerate().all(|(b, blk)| {
            blk.succs
                .iter()
                .all(|&(s, _)| pos[b] == usize::MAX || pos[s] > pos[b] || dominates(s, b))
        })
    }

    /// Plans SPIR-V structured constructs: a selection merge (immediate
    /// post-dominator) for every conditional branch outside a loop header,
    /// and header/merge/continue for every natural loop.
    pub fn structure(&self) -> Structure {
        let ipdom = self.post_dominators();
        let loops = self.natural_loops();
        let headers: BTreeMap<usize, &Loop> = loops.iter().map(|l| (l.header, l)).collect();
        let mut selections = Vec::new();
        let mut problems = Vec::new();
        for (b, blk) in self.blocks.iter().enumerate() {
            if blk.cond.is_none() || blk.succs.len() < 2 {
                continue;
            }
            // A conditional back edge (loop latch) is the loop's continue construct.
            if loops
                .iter()
                .any(|l| l.latch == b && blk.succs.iter().any(|s| s.0 == l.header))
            {
                continue;
            }
            let merge = ipdom[b];
            if merge == self.blocks.len() {
                selections.push(Selection {
                    block: b,
                    merge: None,
                });
            } else {
                selections.push(Selection {
                    block: b,
                    merge: Some(merge),
                });
            }
        }
        let mut loop_plans = Vec::new();
        for l in &loops {
            let merge = if l.exits.len() == 1 {
                l.exits.iter().next().copied()
            } else {
                None
            };
            if l.exits.len() > 1 {
                problems.push(format!(
                    "loop at block {} has {} exits (needs exit-flag rewrite)",
                    l.header,
                    l.exits.len()
                ));
            }
            loop_plans.push(LoopPlan {
                header: l.header,
                continue_target: l.latch,
                merge,
            });
        }
        let multi_latch = headers.len() != loops.len();
        if multi_latch {
            problems.push("loop header with multiple latches (needs latch merge)".into());
        }
        if !self.is_reducible() {
            problems.push("irreducible control flow (needs node splitting)".into());
        }
        Structure {
            selections,
            loops: loop_plans,
            problems,
        }
    }
}

fn idoms(n: usize, order: &[usize], preds: &[Vec<usize>]) -> Vec<usize> {
    let mut idom = vec![usize::MAX; n];
    if order.is_empty() {
        return idom;
    }
    let mut pos = vec![usize::MAX; n];
    for (i, &b) in order.iter().enumerate() {
        pos[b] = i;
    }
    let entry = order[0];
    idom[entry] = entry;
    let mut changed = true;
    while changed {
        changed = false;
        for &b in &order[1..] {
            let mut new: Option<usize> = None;
            for &p in &preds[b] {
                if idom[p] == usize::MAX {
                    continue;
                }
                new = Some(match new {
                    None => p,
                    Some(mut a) => {
                        let mut c = p;
                        while a != c {
                            while pos[a] > pos[c] {
                                a = idom[a];
                            }
                            while pos[c] > pos[a] {
                                c = idom[c];
                            }
                        }
                        a
                    }
                });
            }
            if let Some(nw) = new
                && idom[b] != nw
            {
                idom[b] = nw;
                changed = true;
            }
        }
    }
    idom
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Loop {
    pub header: usize,
    pub latch: usize,
    pub body: BTreeSet<usize>,
    pub exits: BTreeSet<usize>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Selection {
    pub block: usize,
    /// Merge block (`None` = both paths only reconverge at program exit).
    pub merge: Option<usize>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LoopPlan {
    pub header: usize,
    pub continue_target: usize,
    pub merge: Option<usize>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Structure {
    pub selections: Vec<Selection>,
    pub loops: Vec<LoopPlan>,
    /// Constructs needing a transformation before structured emission.
    pub problems: Vec<String>,
}

/// How an instruction manipulates the EXEC mask.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum ExecEvent {
    /// Copies EXEC into an SGPR (`s_mov_b32 sX, exec_lo`) or saves it as a
    /// side effect (`s_*_saveexec_*`).
    Save,
    /// Narrows EXEC by a per-lane condition: `v_cmpx_*`,
    /// `s_and_saveexec_*`, `s_and_b32 exec, exec, x`.
    Narrow,
    /// Switches to the complementary lanes (else): `s_andn2_b32 exec, sX, exec`,
    /// `s_xor_b32 exec, exec, sX`, `s_andn2_wrexec`.
    Invert,
    /// Restores a saved mask: `s_mov_b32 exec, sX`, `s_or_b32 exec, exec, sX`.
    Restore,
    /// Any other write (e.g. `s_mov_b32 exec_lo, -1`).
    Other,
}

fn writes_exec(i: &Instruction) -> bool {
    i.dst.iter().any(Operand::is_exec)
        || i.name.contains("saveexec")
        || i.name.contains("wrexec")
        || i.name.starts_with("v_cmpx")
}

/// Classifies EXEC manipulation by `i`, if any.
pub fn exec_event(i: &Instruction) -> Option<ExecEvent> {
    let reads_exec = |o: &Operand| o.is_exec();
    if i.name.starts_with("v_cmpx") || i.name.starts_with("s_and_saveexec") {
        return Some(ExecEvent::Narrow);
    }
    if i.name.contains("saveexec") || i.name.contains("wrexec") {
        return Some(if i.name.contains("andn2") || i.name.contains("xor") {
            ExecEvent::Invert
        } else {
            ExecEvent::Other
        });
    }
    if !writes_exec(i) {
        if matches!(i.enc, Encoding::Sop1)
            && i.name.starts_with("s_mov")
            && i.src.iter().any(reads_exec)
        {
            return Some(ExecEvent::Save);
        }
        return None;
    }
    let src_sgpr = i.src.iter().any(|o| o.as_sgpr_range().is_some());
    Some(match i.name {
        "s_mov_b32" | "s_mov_b64" if src_sgpr => ExecEvent::Restore,
        "s_or_b32" | "s_or_b64" if i.src.iter().any(reads_exec) && src_sgpr => ExecEvent::Restore,
        "s_andn2_b32" | "s_andn2_b64" | "s_xor_b32" | "s_xor_b64"
            if src_sgpr || i.src.iter().any(reads_exec) =>
        {
            ExecEvent::Invert
        }
        "s_and_b32" | "s_and_b64" if i.src.iter().any(reads_exec) => ExecEvent::Narrow,
        _ => ExecEvent::Other,
    })
}

/// Per-program summary used by the report and the structuriser.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ExecSummary {
    pub counts: BTreeMap<String, usize>,
    /// `s_cbranch_execz/execnz` used as "skip region if no lane active".
    pub skip_branches: usize,
}

pub fn exec_summary(insts: &[Instruction]) -> ExecSummary {
    let mut s = ExecSummary::default();
    for i in insts {
        if let Some(e) = exec_event(i) {
            *s.counts.entry(format!("{e:?}")).or_default() += 1;
        }
        if matches!(i.name, "s_cbranch_execz" | "s_cbranch_execnz") {
            s.skip_branches += 1;
        }
    }
    s
}

/// True when `o` names the VCC register pair or its low half.
pub fn is_vcc(o: &Operand) -> bool {
    matches!(
        o,
        Operand::Sreg {
            idx: sreg::VCC_LO,
            ..
        }
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::isa::decode_all;

    fn asm(words: &[u32]) -> Vec<Instruction> {
        let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        decode_all(&bytes, false).unwrap()
    }

    const ENDPGM: u32 = 0xbf81_0000;
    const NOP: u32 = 0xbf80_0000;
    fn cbranch_execz(imm: i16) -> u32 {
        0xbf88_0000 | imm as u16 as u32
    }
    fn cbranch_scc1(imm: i16) -> u32 {
        0xbf85_0000 | imm as u16 as u32
    }
    fn branch(imm: i16) -> u32 {
        0xbf82_0000 | imm as u16 as u32
    }

    #[test]
    fn if_region_gets_selection_merge() {
        // 0: v_cmpx_gt_u32 s13, v0 ; 1: s_cbranch_execz +1 ; 2: s_nop ; 3: s_mov exec_lo, -1 ; 4: s_endpgm
        let insts = asm(&[0x7da8_000d, cbranch_execz(1), NOP, 0xbefe_03c1, ENDPGM]);
        let cfg = Cfg::build(&insts).unwrap();
        assert_eq!(cfg.blocks.len(), 3);
        assert_eq!(cfg.blocks[0].cond, Some(BranchCond::Execz));
        assert_eq!(
            cfg.blocks[0].succs,
            vec![(2, EdgeKind::Taken), (1, EdgeKind::Fallthrough)]
        );
        assert!(cfg.is_reducible());
        let st = cfg.structure();
        assert_eq!(
            st.selections,
            vec![Selection {
                block: 0,
                merge: Some(2)
            }]
        );
        assert!(st.problems.is_empty());
        assert_eq!(exec_event(&insts[0]), Some(ExecEvent::Narrow));
        assert_eq!(exec_event(&insts[3]), Some(ExecEvent::Other));
        assert_eq!(exec_summary(&insts).skip_branches, 1);
    }

    #[test]
    fn loop_detection() {
        // 0: s_nop ; 1: s_nop ; 2: s_cbranch_scc1 -3 (-> 0) ; 3: s_endpgm
        let insts = asm(&[NOP, NOP, cbranch_scc1(-3), ENDPGM]);
        let cfg = Cfg::build(&insts).unwrap();
        let loops = cfg.natural_loops();
        assert_eq!(loops.len(), 1);
        assert_eq!(loops[0].header, 0);
        assert_eq!(loops[0].exits, BTreeSet::from([1]));
        let st = cfg.structure();
        assert_eq!(
            st.loops,
            vec![LoopPlan {
                header: 0,
                continue_target: 0,
                merge: Some(1)
            }]
        );
        assert!(st.selections.is_empty());
    }

    #[test]
    fn irreducible_is_flagged() {
        // 0: s_cbranch_scc1 +2 (-> 3) ; 1: s_nop ; 2: s_nop ; 3: s_cbranch_scc1 -3 (-> 1) ; 4: s_endpgm
        let insts = asm(&[cbranch_scc1(2), NOP, NOP, cbranch_scc1(-3), ENDPGM]);
        let cfg = Cfg::build(&insts).unwrap();
        assert!(!cfg.is_reducible());
        assert!(
            cfg.structure()
                .problems
                .iter()
                .any(|p| p.contains("irreducible"))
        );
    }

    #[test]
    fn bad_target_and_getpc_setpc() {
        let insts = asm(&[branch(5), ENDPGM]);
        assert!(matches!(
            Cfg::build(&insts),
            Err(CfgError::BadTarget { .. })
        ));
        // s_getpc_b64 s[0:1] ; s_add_u32 s0, s0, 8 ; s_addc_u32 s1, s1, 0 ; s_setpc_b64 s[0:1] ; s_nop ; s_endpgm
        // getpc at 0 yields 4; +12 -> byte 16 (the s_nop).
        let insts = asm(&[
            0xbe80_1f00,
            0x8000_8c00,
            0x8201_8001,
            0xbe80_2000,
            NOP,
            ENDPGM,
        ]);
        let cfg = Cfg::build(&insts).unwrap();
        assert_eq!(cfg.resolved_indirect, vec![(12, 16)]);
        assert_eq!(cfg.blocks.len(), 2);
        assert_eq!(cfg.blocks[0].succs, vec![(1, EdgeKind::Jump)]);
    }
}
