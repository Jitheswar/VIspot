//! Dispatch-loop case planning: which machine blocks share one `switch` case.
//!
//! The emitter's dispatch loop (`loop { switch (pc) { case B: ...; pc = next } }`)
//! used one case per machine block. Every case stores the registers it wrote
//! back to their `Function` variables and the next pc, and drivers promote the
//! variables to SSA: each of the ~260 register variables then gets a phi at
//! the loop header with one operand per case. Title modules with ~1,000 blocks
//! took the NVIDIA compiler 60-110 s and ~3 GB each (run dc3cold).
//!
//! A case now covers a region:
//! * a chain of blocks whose successor has no other predecessor;
//! * acyclic single-entry/single-exit `if`/`if-else` regions (merge = immediate
//!   post-dominator), emitted as structured selections inside the case;
//! * natural loops with one latch and one exit block (e.g. waterfall loops),
//!   emitted as structured SPIR-V loops: the back edge is a `continue`, exit
//!   edges are `break`s (when `loops` is enabled).
//!
//! Joins with outside predecessors, irreducible or multi-exit loops and
//! anything else the planner cannot prove structured go through the pc. All
//! branch conditions are wave-uniform scalars, so the constructs never diverge.

use crate::cfg::{Cfg, EdgeKind};
use std::collections::BTreeSet;

/// How a case (or a nested region) ends after its last step.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum Tail {
    /// `pc = EXIT`.
    Exit,
    /// `pc = target`.
    Goto(usize),
    /// `pc = cond ? taken : fall` (`None` = EXIT), as the block-per-case form.
    PcSel {
        taken: Option<usize>,
        fall: Option<usize>,
    },
    /// Branch to the enclosing selection's merge.
    Stop,
    /// Branch to the innermost structured loop's continue target (back edge).
    Continue,
    /// Branch to the innermost structured loop's merge (its exit block).
    Break,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Esc {
    Break,
    Continue,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum Then {
    /// Continue with the next step (or the tail).
    Next,
    /// Structured selection on the block's branch condition; a `None` side
    /// branches straight to the merge. The merge block continues the sequence.
    If {
        taken: Option<Box<Seq>>,
        fall: Option<Box<Seq>>,
    },
    /// `if (cond == taken) break/continue;` then the sequence continues with
    /// the other successor.
    Escape { taken: bool, to: Esc },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum Step {
    /// One machine block, then `then`.
    Block { block: usize, then: Then },
    /// A structured loop whose body starts at its header; the sequence
    /// continues with the loop's exit block after it.
    Loop { header: usize, body: Box<Seq> },
}

impl Step {
    pub fn first_block(&self) -> usize {
        match self {
            Step::Block { block, .. } => *block,
            Step::Loop { header, .. } => *header,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct Seq {
    pub steps: Vec<Step>,
    pub tail: Tail,
}

enum Succ {
    Exit,
    Uncond(Option<usize>),
    Cond(Option<usize>, Option<usize>),
}

/// Innermost structured loop: header (`continue` target) and exit (`break`).
#[derive(Clone, Copy)]
struct LoopCtx {
    header: usize,
    exit: usize,
}

#[derive(Clone, Copy)]
struct Ctx {
    /// Enclosing selection merge.
    stop: Option<usize>,
    lp: Option<LoopCtx>,
}

impl Ctx {
    /// Inside a structured construct: pc tails are impossible.
    fn nested(&self) -> bool {
        self.stop.is_some() || self.lp.is_some()
    }
    fn escape(&self, s: usize) -> Option<Esc> {
        let lp = self.lp?;
        if s == lp.header {
            Some(Esc::Continue)
        } else if s == lp.exit {
            Some(Esc::Break)
        } else {
            None
        }
    }
}

struct LoopInfo {
    exit: usize,
    body: BTreeSet<usize>,
}

pub(super) struct Planner<'c> {
    cfg: &'c Cfg,
    ipdom: Vec<usize>,
    header: Vec<bool>,
    /// Structurable natural loop per header (one latch, one exit block).
    loops: Vec<Option<LoopInfo>>,
    start: usize,
    reach: Vec<bool>,
    /// Whether a top-level selection's merge continues in the same case
    /// (`false`: the case ends at the merge; see `top_level_joins`).
    join_top: bool,
}

impl<'c> Planner<'c> {
    pub fn new(cfg: &'c Cfg, start: usize, reach: &[usize], loops: bool) -> Self {
        let n = cfg.blocks.len();
        let mut header = vec![false; n];
        let natural = cfg.natural_loops();
        let mut latches = vec![0usize; n];
        for l in &natural {
            header[l.header] = true;
            latches[l.header] += 1;
        }
        // Any retreating edge target is treated as a loop header, so a cycle
        // is never folded into a case even if the CFG is irreducible.
        let rpo = cfg.rpo();
        let mut pos = vec![usize::MAX; n];
        for (i, &b) in rpo.iter().enumerate() {
            pos[b] = i;
        }
        let mut retreat = vec![0usize; n];
        for (b, blk) in cfg.blocks.iter().enumerate() {
            for &(s, _) in &blk.succs {
                if pos[b] != usize::MAX && pos[s] <= pos[b] {
                    header[s] = true;
                    retreat[s] += 1;
                }
            }
        }
        let mut in_reach = vec![false; n];
        for &b in reach {
            in_reach[b] = true;
        }
        let mut infos: Vec<Option<LoopInfo>> = (0..n).map(|_| None).collect();
        if loops {
            for l in natural {
                let h = l.header;
                // One latch (one back edge, which is also the only retreating
                // edge into the header) and one exit block, all in reach.
                if latches[h] != 1 || retreat[h] != 1 || l.exits.len() != 1 {
                    continue;
                }
                let exit = *l.exits.iter().next().unwrap();
                if !l.body.iter().all(|&b| in_reach[b]) || !in_reach[exit] || exit == start {
                    continue;
                }
                infos[h] = Some(LoopInfo { exit, body: l.body });
            }
        }
        Planner {
            cfg,
            ipdom: cfg.post_dominators(),
            header,
            loops: infos,
            start,
            reach: in_reach,
            join_top: true,
        }
    }

    /// `false`: a top-level (not loop-nested) planned selection ends its
    /// case at the merge instead of continuing there. Pixel shaders need
    /// this on NVIDIA (615.78): with the merge continuing in the same case,
    /// a later `image_sample_lz` in title PS 9 returned one texel for every
    /// pixel although its coordinates, descriptors and the SPIR-V (identical
    /// apart from the case split, spirv-val clean) were unchanged; maximal
    /// reconvergence, NonUniform handles and disabled pipeline optimization
    /// did not change it. Compute and mesh stages pass the GPU differential
    /// suites with joins, and their giant kernels compile ~27% slower
    /// without them (760243fd: 29.9 s -> 38.0 s), so they keep them.
    pub fn top_level_joins(mut self, on: bool) -> Self {
        self.join_top = on;
        self
    }

    /// Mirrors `emit_block`'s choice of next pc.
    fn succ(&self, b: usize) -> Succ {
        let blk = &self.cfg.blocks[b];
        let fall = blk
            .succs
            .iter()
            .find(|s| s.1 == EdgeKind::Fallthrough)
            .map(|s| s.0);
        let taken = blk
            .succs
            .iter()
            .find(|s| s.1 != EdgeKind::Fallthrough)
            .map(|s| s.0);
        if blk.cond.is_some() {
            if taken == fall {
                Succ::Uncond(taken)
            } else {
                Succ::Cond(taken, fall)
            }
        } else if blk.exits {
            Succ::Exit
        } else {
            Succ::Uncond(taken.or(fall))
        }
    }

    /// `s` can follow `from` in the same case: `from` is its only predecessor.
    fn absorbable(&self, from: usize, s: usize) -> bool {
        let p = &self.cfg.blocks[s].preds;
        s != self.start
            && !self.header[s]
            && self.reach[s]
            && !p.is_empty()
            && p.iter().all(|&q| q == from)
    }

    /// Loop at header `s` entered only from `inside` blocks (outside the loop).
    fn loop_entry_from(&self, s: usize, inside: impl Fn(usize) -> bool) -> bool {
        let Some(info) = &self.loops[s] else {
            return false;
        };
        s != self.start
            && self.cfg.blocks[s]
                .preds
                .iter()
                .all(|&p| info.body.contains(&p) || inside(p))
    }

    /// The structurable loop at `s` can be entered here: its only outside
    /// predecessors satisfy `inside` and its body plans in `ctx`.
    fn enter_loop(&self, s: usize, ctx: Ctx, inside: impl Fn(usize) -> bool) -> bool {
        self.header[s] && self.loop_entry_from(s, inside) && self.plan_loop(s, ctx).is_some()
    }

    /// Acyclic-at-this-level single-entry/single-exit region of conditional
    /// block `b`: every block reachable from `t`/`f` before the merge (ipdom
    /// of `b`) has only predecessors in the region or `b`, and does not end
    /// the program. Edges to the innermost loop's header/exit are `continue`/
    /// `break` escapes. Nested loops must lie wholly inside the region.
    fn sese(&self, b: usize, t: usize, f: usize, ctx: Ctx) -> Option<(usize, Vec<bool>)> {
        let n = self.cfg.blocks.len();
        let m = *self.ipdom.get(b)?;
        if m >= n || m == b || m == self.start || !self.reach[m] || ctx.escape(m).is_some() {
            return None;
        }
        let mut region = vec![false; n];
        let mut stack = Vec::new();
        for s in [t, f] {
            if s != m && ctx.escape(s).is_none() && !region[s] {
                region[s] = true;
                stack.push(s);
            }
        }
        let mut members = Vec::new();
        while let Some(x) = stack.pop() {
            if x == b || x == self.start || !self.reach[x] {
                return None;
            }
            if self.header[x] && self.loops[x].is_none() {
                return None;
            }
            let blk = &self.cfg.blocks[x];
            if blk.exits && blk.cond.is_none() {
                return None;
            }
            members.push(x);
            for &(s, _) in &blk.succs {
                if s != m && ctx.escape(s).is_none() && !region[s] {
                    region[s] = true;
                    stack.push(s);
                }
            }
        }
        for &x in &members {
            if !self.cfg.blocks[x]
                .preds
                .iter()
                .all(|&p| p == b || region[p])
            {
                return None;
            }
        }
        Some((m, region))
    }

    /// Tail for an edge to `s` that leaves the current construct, if any.
    fn leave(&self, s: usize, ctx: Ctx) -> Option<Tail> {
        if Some(s) == ctx.stop {
            return Some(Tail::Stop);
        }
        match ctx.escape(s) {
            Some(Esc::Break) => Some(Tail::Break),
            Some(Esc::Continue) => Some(Tail::Continue),
            None => None,
        }
    }

    /// Plans the structured loop headed by `h`. Its body is planned with `h`
    /// as `continue` and its exit as `break`; the outer construct `outer`
    /// (selection merge / enclosing loop) is not reachable from inside.
    fn plan_loop(&self, h: usize, outer: Ctx) -> Option<(Step, usize)> {
        let info = self.loops[h].as_ref()?;
        if let Some(lp) = outer.lp
            && (info.body.contains(&lp.header) || info.exit == lp.header)
        {
            // The enclosing loop's header inside this one: not nested.
            return None;
        }
        let ctx = Ctx {
            stop: None,
            lp: Some(LoopCtx {
                header: h,
                exit: info.exit,
            }),
        };
        let body = self.plan_in(h, ctx, true)?;
        Some((
            Step::Loop {
                header: h,
                body: Box::new(body),
            },
            info.exit,
        ))
    }

    /// Plans the sequence starting at `b` at the top of a case.
    pub fn plan(&self, b: usize, stop: Option<usize>) -> Option<Seq> {
        self.plan_in(b, Ctx { stop, lp: None }, false)
    }

    /// `body_start`: `b` is the header of the innermost loop and starts its body.
    fn plan_in(&self, b: usize, ctx: Ctx, body_start: bool) -> Option<Seq> {
        let mut steps = Vec::new();
        let mut cur = b;
        let mut first = true;
        loop {
            // A structurable loop at `cur` (not the body start of the loop
            // being planned) becomes a loop step.
            if self.loops[cur].is_some() && !(first && body_start) {
                if let Some((step, exit)) = self.plan_loop(cur, ctx) {
                    steps.push(step);
                    if let Some(t) = self.leave(exit, ctx) {
                        return Some(Seq { steps, tail: t });
                    }
                    let body = &self.loops[cur].as_ref().unwrap().body;
                    let joins_inside = self.cfg.blocks[exit].preds.iter().all(|p| body.contains(p));
                    if joins_inside && exit != self.start {
                        if self.header[exit] {
                            if self.enter_loop(exit, ctx, |p| body.contains(&p)) {
                                cur = exit;
                                first = false;
                                continue;
                            }
                        } else {
                            cur = exit;
                            first = false;
                            continue;
                        }
                    }
                    if ctx.nested() {
                        return None;
                    }
                    return Some(Seq {
                        steps,
                        tail: Tail::Goto(exit),
                    });
                }
                if !first || ctx.nested() {
                    return None;
                }
                // Top of a case: an unstructurable loop header stays a
                // block whose back edge goes through the pc.
            }
            first = false;
            match self.succ(cur) {
                Succ::Exit | Succ::Uncond(None) => {
                    if ctx.nested() {
                        return None;
                    }
                    steps.push(Step::Block {
                        block: cur,
                        then: Then::Next,
                    });
                    return Some(Seq {
                        steps,
                        tail: Tail::Exit,
                    });
                }
                Succ::Uncond(Some(s)) => {
                    steps.push(Step::Block {
                        block: cur,
                        then: Then::Next,
                    });
                    if let Some(t) = self.leave(s, ctx) {
                        return Some(Seq { steps, tail: t });
                    }
                    if self.absorbable(cur, s) || self.enter_loop(s, ctx, |p| p == cur) {
                        cur = s;
                        continue;
                    }
                    if ctx.nested() {
                        return None;
                    }
                    return Some(Seq {
                        steps,
                        tail: Tail::Goto(s),
                    });
                }
                Succ::Cond(taken, fall) => {
                    // `if (c) break/continue;` with the other side continuing.
                    if let (Some(t), Some(f)) = (taken, fall) {
                        let (et, ef) = (self.leave(t, ctx), self.leave(f, ctx));
                        let esc = |x: &Option<Tail>| match x {
                            Some(Tail::Break) => Some(Esc::Break),
                            Some(Tail::Continue) => Some(Esc::Continue),
                            _ => None,
                        };
                        let one = match (esc(&et), esc(&ef)) {
                            (Some(e), _) => Some((true, e, f, ef)),
                            (None, Some(e)) => Some((false, e, t, et)),
                            _ => None,
                        };
                        if let Some((on_taken, to, other, other_leave)) = one {
                            steps.push(Step::Block {
                                block: cur,
                                then: Then::Escape { taken: on_taken, to },
                            });
                            if let Some(tl) = other_leave {
                                return Some(Seq { steps, tail: tl });
                            }
                            if self.absorbable(cur, other) || self.enter_loop(other, ctx, |p| p == cur) {
                                cur = other;
                                continue;
                            }
                            if ctx.nested() {
                                return None;
                            }
                            // Top level: the escape cannot happen outside a
                            // loop, so this is unreachable; fall back.
                            return None;
                        }
                    }
                    if let (Some(t), Some(f)) = (taken, fall)
                        && let Some((m, region)) = self.sese(cur, t, f, ctx)
                    {
                        let sub = Ctx {
                            stop: Some(m),
                            lp: ctx.lp,
                        };
                        let side = |s: usize| -> Option<Option<Box<Seq>>> {
                            if s == m {
                                Some(None)
                            } else {
                                self.plan_in(s, sub, false).map(|q| Some(Box::new(q)))
                            }
                        };
                        if let (Some(ts), Some(fs)) = (side(t), side(f)) {
                            steps.push(Step::Block {
                                block: cur,
                                then: Then::If {
                                    taken: ts,
                                    fall: fs,
                                },
                            });
                            if let Some(tl) = self.leave(m, ctx) {
                                return Some(Seq { steps, tail: tl });
                            }
                            let joins_inside = self.cfg.blocks[m]
                                .preds
                                .iter()
                                .all(|&p| p == cur || region[p]);
                            let joins_inside = joins_inside && (ctx.nested() || self.join_top);
                            if joins_inside && m != self.start {
                                if !self.header[m] {
                                    cur = m;
                                    continue;
                                }
                                if self.enter_loop(m, ctx, |p| p == cur || region[p]) {
                                    cur = m;
                                    continue;
                                }
                            }
                            if ctx.nested() {
                                return None;
                            }
                            return Some(Seq {
                                steps,
                                tail: Tail::Goto(m),
                            });
                        }
                    }
                    if ctx.nested() {
                        return None;
                    }
                    steps.push(Step::Block {
                        block: cur,
                        then: Then::Next,
                    });
                    return Some(Seq {
                        steps,
                        tail: Tail::PcSel { taken, fall },
                    });
                }
            }
        }
    }

    /// Cases for the dispatch loop starting at `start`: (leader, plan) in
    /// leader order. `None` if any block would be emitted twice or a pc
    /// target is also folded into another case (the caller then uses one
    /// case per block).
    pub fn cases(&self) -> Option<Vec<(usize, Seq)>> {
        let n = self.cfg.blocks.len();
        let mut emitted = vec![false; n];
        let mut is_leader = vec![false; n];
        let mut out = Vec::new();
        let mut work = vec![self.start];
        is_leader[self.start] = true;
        while let Some(l) = work.pop() {
            let seq = self.plan(l, None)?;
            let mut targets = Vec::new();
            if !mark(&seq, &mut emitted, &mut targets) {
                return None;
            }
            for t in targets {
                if t >= n || !self.reach[t] {
                    return None;
                }
                if !is_leader[t] {
                    is_leader[t] = true;
                    work.push(t);
                }
            }
            out.push((l, seq));
        }
        for (l, seq) in &out {
            if seq.steps.first().map(Step::first_block) != Some(*l) {
                return None;
            }
            if inner_leader(seq, &is_leader, true) {
                return None;
            }
        }
        out.sort_by_key(|(l, _)| *l);
        if std::env::var_os("VISPOT_RDNA2_PLAN_STATS").is_some() {
            self.stats(&out);
        }
        Some(out)
    }

    /// Diagnostic (`VISPOT_RDNA2_PLAN_STATS`, stderr): why each case exists.
    fn stats(&self, cases: &[(usize, Seq)]) {
        let (mut hdr, mut pcsel, mut goto, mut exit) = (0, 0, 0, 0);
        let natural = self.cfg.natural_loops();
        let structured = self.loops.iter().filter(|l| l.is_some()).count();
        for (l, seq) in cases {
            if self.header[*l] {
                hdr += 1;
            }
            match seq.tail {
                Tail::PcSel { .. } => pcsel += 1,
                Tail::Goto(_) => goto += 1,
                _ => exit += 1,
            }
        }
        eprintln!(
            "plan: {} blocks, {} cases ({} loop headers), tails pcsel {} goto {} exit {}, \
             natural loops {} ({} structurable)",
            self.cfg.blocks.len(),
            cases.len(),
            hdr,
            pcsel,
            goto,
            exit,
            natural.len(),
            structured
        );
        if std::env::var_os("VISPOT_RDNA2_PLAN_STATS").is_some_and(|v| v == "2") {
            for (b, blk) in self.cfg.blocks.iter().enumerate() {
                eprintln!(
                    "  block {b}: {:#x}..{:#x} cond {:?} exits {} succs {:?} preds {:?} ipdom {}",
                    blk.start, blk.end, blk.cond, blk.exits, blk.succs, blk.preds, self.ipdom[b]
                );
            }
            for (l, seq) in cases {
                eprintln!("  case {l}: {seq:?}");
            }
        }
    }
}

fn mark(seq: &Seq, emitted: &mut [bool], targets: &mut Vec<usize>) -> bool {
    for st in &seq.steps {
        match st {
            Step::Block { block, then } => {
                if std::mem::replace(&mut emitted[*block], true) {
                    return false;
                }
                if let Then::If { taken, fall } = then {
                    for s in [taken, fall].into_iter().flatten() {
                        if !mark(s, emitted, targets) {
                            return false;
                        }
                    }
                }
            }
            Step::Loop { body, .. } => {
                if !mark(body, emitted, targets) {
                    return false;
                }
            }
        }
    }
    match seq.tail {
        Tail::Goto(t) => targets.push(t),
        Tail::PcSel { taken, fall } => targets.extend(taken.into_iter().chain(fall)),
        Tail::Exit | Tail::Stop | Tail::Break | Tail::Continue => {}
    }
    true
}

#[cfg(test)]
fn count(seq: &Seq) -> usize {
    seq.steps
        .iter()
        .map(|st| match st {
            Step::Block { then, .. } => {
                1 + match then {
                    Then::If { taken, fall } => {
                        taken.as_deref().map_or(0, count) + fall.as_deref().map_or(0, count)
                    }
                    Then::Next | Then::Escape { .. } => 0,
                }
            }
            Step::Loop { body, .. } => count(body),
        })
        .sum()
}

/// True if a block other than the case's first is a pc target.
fn inner_leader(seq: &Seq, is_leader: &[bool], top: bool) -> bool {
    seq.steps.iter().enumerate().any(|(i, st)| match st {
        Step::Block { block, then } => {
            (!(top && i == 0) && is_leader[*block])
                || match then {
                    Then::If { taken, fall } => [taken, fall]
                        .into_iter()
                        .flatten()
                        .any(|s| inner_leader(s, is_leader, false)),
                    Then::Next | Then::Escape { .. } => false,
                }
        }
        Step::Loop { header, body } => {
            (!(top && i == 0) && is_leader[*header])
                || body
                    .steps
                    .iter()
                    .skip(1)
                    .any(|s| is_leader[s.first_block()])
                || inner_leader_rest(body, is_leader)
        }
    })
}

/// Leaders anywhere inside a loop body (its header excepted).
fn inner_leader_rest(body: &Seq, is_leader: &[bool]) -> bool {
    let mut first = true;
    body.steps.iter().any(|st| {
        let skip = std::mem::replace(&mut first, false);
        match st {
            Step::Block { block, then } => {
                (!skip && is_leader[*block])
                    || match then {
                        Then::If { taken, fall } => [taken, fall]
                            .into_iter()
                            .flatten()
                            .any(|s| inner_leader(s, is_leader, false)),
                        Then::Next | Then::Escape { .. } => false,
                    }
            }
            Step::Loop { header, body } => {
                is_leader[*header] || inner_leader_rest(body, is_leader)
            }
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::cfg::{Block, BranchCond};

    fn cfg(edges: &[(&[(usize, EdgeKind)], bool)]) -> Cfg {
        let n = edges.len();
        let mut blocks: Vec<Block> = (0..n)
            .map(|i| Block {
                start: i as u32 * 4,
                end: i as u32 * 4 + 4,
                first: i,
                last: i,
                succs: edges[i].0.to_vec(),
                preds: vec![],
                cond: if edges[i].0.len() == 2 {
                    Some(BranchCond::Scc1)
                } else {
                    None
                },
                exits: edges[i].1,
            })
            .collect();
        for b in 0..n {
            for &(s, _) in &blocks[b].succs.clone() {
                blocks[s].preds.push(b);
            }
        }
        Cfg {
            blocks,
            resolved_indirect: vec![],
        }
    }
    use EdgeKind::{Fallthrough as Ft, Taken as Br};

    fn cases(c: &Cfg, loops: bool) -> Vec<(usize, Seq)> {
        let reach: Vec<usize> = (0..c.blocks.len()).collect();
        Planner::new(c, 0, &reach, loops).cases().unwrap()
    }

    #[test]
    fn diamond_and_chain_fold_into_one_case() {
        // 0 -> {1, 2} -> 3 -> 4(exit)
        let c = cfg(&[
            (&[(2, Br), (1, Ft)], false),
            (&[(3, Br)], false),
            (&[(3, Ft)], false),
            (&[(4, Ft)], false),
            (&[], true),
        ]);
        let cs = cases(&c, true);
        assert_eq!(cs.len(), 1);
        assert_eq!(count(&cs[0].1), 5);
        assert_eq!(cs[0].1.tail, Tail::Exit);
    }

    #[test]
    fn do_while_loop_header_stays_a_case_without_loops() {
        // 0 -> 1(header) -> 2 -> {1 (back), 3(exit)}
        let c = cfg(&[
            (&[(1, Ft)], false),
            (&[(2, Ft)], false),
            (&[(1, Br), (3, Ft)], false),
            (&[], true),
        ]);
        let cs = cases(&c, false);
        let leaders: Vec<usize> = cs.iter().map(|c| c.0).collect();
        assert_eq!(leaders, vec![0, 1, 3]);
        assert_eq!(
            cs[1].1.tail,
            Tail::PcSel {
                taken: Some(1),
                fall: Some(3)
            }
        );
    }

    #[test]
    fn do_while_loop_is_structured() {
        let c = cfg(&[
            (&[(1, Ft)], false),
            (&[(2, Ft)], false),
            (&[(1, Br), (3, Ft)], false),
            (&[], true),
        ]);
        let cs = cases(&c, true);
        assert_eq!(cs.len(), 1);
        assert_eq!(count(&cs[0].1), 4);
        let Step::Loop { header, body } = &cs[0].1.steps[1] else {
            panic!("no loop step: {:?}", cs[0].1);
        };
        assert_eq!(*header, 1);
        assert_eq!(
            body.steps[1],
            Step::Block {
                block: 2,
                then: Then::Escape {
                    taken: true,
                    to: Esc::Continue
                }
            }
        );
        assert_eq!(body.tail, Tail::Break);
    }

    #[test]
    fn while_loop_with_break_at_header_and_if_inside() {
        // 0 -> 1(header: {4 exit, 2}); 2 -> {3, 5}; 3 -> 5; 5 -> 1 (back); 4 exit
        let c = cfg(&[
            (&[(1, Ft)], false),
            (&[(4, Br), (2, Ft)], false),
            (&[(5, Br), (3, Ft)], false),
            (&[(5, Ft)], false),
            (&[], true),
            (&[(1, Br)], false),
        ]);
        let cs = cases(&c, true);
        assert_eq!(cs.len(), 1, "{cs:?}");
        assert_eq!(count(&cs[0].1), 6);
    }

    #[test]
    fn self_loop_is_structured() {
        // 0 -> 1 -> {1, 2}; 2 exit
        let c = cfg(&[(&[(1, Ft)], false), (&[(1, Br), (2, Ft)], false), (&[], true)]);
        let cs = cases(&c, true);
        assert_eq!(cs.len(), 1, "{cs:?}");
        assert_eq!(count(&cs[0].1), 3);
    }

    #[test]
    fn multi_exit_loop_falls_back_to_the_pc() {
        // 0 -> 1(header) -> {5 exit A, 2}; 2 -> {6 exit B, 3}; 3 -> 1
        let c = cfg(&[
            (&[(1, Ft)], false),
            (&[(4, Br), (2, Ft)], false),
            (&[(5, Br), (3, Ft)], false),
            (&[(1, Br)], false),
            (&[], true),
            (&[], true),
        ]);
        let cs = cases(&c, true);
        let total: usize = cs.iter().map(|c| count(&c.1)).sum();
        assert_eq!(total, 6);
        assert!(cs.iter().any(|c| c.0 == 1), "header stays a case");
    }

    #[test]
    fn join_with_outside_predecessor_is_a_pc_target() {
        // 0 -> {1, 3}; 1 -> {2, 3}; 2 -> 3: nested if-then sharing the merge.
        let c = cfg(&[
            (&[(3, Br), (1, Ft)], false),
            (&[(3, Br), (2, Ft)], false),
            (&[(3, Ft)], false),
            (&[], true),
        ]);
        let cs = cases(&c, true);
        let total: usize = cs.iter().map(|c| count(&c.1)).sum();
        assert_eq!(total, 4);
        assert_eq!(cs.len(), 1);
    }
}
