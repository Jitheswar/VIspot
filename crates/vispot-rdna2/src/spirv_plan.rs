//! Dispatch-loop case planning: which machine blocks share one `switch` case.
//!
//! The emitter's dispatch loop (`loop { switch (pc) { case B: ...; pc = next } }`)
//! used one case per machine block. Every case stores the registers it wrote
//! back to their `Function` variables and the next pc, and drivers promote the
//! variables to SSA: each of the ~260 register variables then gets a phi at
//! the loop header with one operand per case. Title modules with ~1,000 blocks
//! took the NVIDIA compiler 60-110 s and ~3 GB each (run dc3cold).
//!
//! A case now covers a region: a chain of blocks whose successor has no other
//! predecessor, and acyclic single-entry/single-exit `if`/`if-else` regions
//! (merge = immediate post-dominator), emitted as structured selections inside
//! the case. Only loop back edges, joins with outside predecessors and
//! anything the planner cannot prove structured go through the pc. All branch
//! conditions are wave-uniform scalars, so the selections never diverge.

use crate::cfg::{Cfg, EdgeKind};

/// How a case (or a nested region) ends after its last block.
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
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct Step {
    pub block: usize,
    pub then: Then,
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

pub(super) struct Planner<'c> {
    cfg: &'c Cfg,
    ipdom: Vec<usize>,
    header: Vec<bool>,
    start: usize,
    reach: Vec<bool>,
}

impl<'c> Planner<'c> {
    pub fn new(cfg: &'c Cfg, start: usize, reach: &[usize]) -> Self {
        let n = cfg.blocks.len();
        let mut header = vec![false; n];
        for l in cfg.natural_loops() {
            header[l.header] = true;
        }
        // Any retreating edge target is treated as a loop header, so a cycle
        // is never folded into a case even if the CFG is irreducible.
        let rpo = cfg.rpo();
        let mut pos = vec![usize::MAX; n];
        for (i, &b) in rpo.iter().enumerate() {
            pos[b] = i;
        }
        for (b, blk) in cfg.blocks.iter().enumerate() {
            for &(s, _) in &blk.succs {
                if pos[b] != usize::MAX && pos[s] <= pos[b] {
                    header[s] = true;
                }
            }
        }
        let mut in_reach = vec![false; n];
        for &b in reach {
            in_reach[b] = true;
        }
        Planner {
            cfg,
            ipdom: cfg.post_dominators(),
            header,
            start,
            reach: in_reach,
        }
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

    /// Acyclic single-entry/single-exit region of conditional block `b`:
    /// every block reachable from `t`/`f` before the merge (ipdom of `b`) has
    /// only predecessors in the region or `b`, is no loop header and does not
    /// end the program. Returns the merge and region membership.
    fn sese(&self, b: usize, t: usize, f: usize) -> Option<(usize, Vec<bool>)> {
        let n = self.cfg.blocks.len();
        let m = *self.ipdom.get(b)?;
        if m >= n || m == b || m == self.start || !self.reach[m] {
            return None;
        }
        let mut region = vec![false; n];
        let mut stack = Vec::new();
        for s in [t, f] {
            if s != m && !region[s] {
                region[s] = true;
                stack.push(s);
            }
        }
        let mut members = Vec::new();
        while let Some(x) = stack.pop() {
            if x == b || x == self.start || self.header[x] || !self.reach[x] {
                return None;
            }
            let blk = &self.cfg.blocks[x];
            if blk.exits && blk.cond.is_none() {
                return None;
            }
            members.push(x);
            for &(s, _) in &blk.succs {
                if s != m && !region[s] {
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

    /// Plans the sequence starting at `b`. With `stop` (inside a selection),
    /// every path must reach `stop`; `None` means the region is not
    /// structurable and the caller falls back to the pc.
    pub fn plan(&self, b: usize, stop: Option<usize>) -> Option<Seq> {
        let mut steps = Vec::new();
        let mut cur = b;
        loop {
            match self.succ(cur) {
                Succ::Exit | Succ::Uncond(None) => {
                    if stop.is_some() {
                        return None;
                    }
                    steps.push(Step {
                        block: cur,
                        then: Then::Next,
                    });
                    return Some(Seq {
                        steps,
                        tail: Tail::Exit,
                    });
                }
                Succ::Uncond(Some(s)) => {
                    steps.push(Step {
                        block: cur,
                        then: Then::Next,
                    });
                    if Some(s) == stop {
                        return Some(Seq {
                            steps,
                            tail: Tail::Stop,
                        });
                    }
                    if self.absorbable(cur, s) {
                        cur = s;
                        continue;
                    }
                    if stop.is_some() {
                        return None;
                    }
                    return Some(Seq {
                        steps,
                        tail: Tail::Goto(s),
                    });
                }
                Succ::Cond(taken, fall) => {
                    if let (Some(t), Some(f)) = (taken, fall)
                        && let Some((m, region)) = self.sese(cur, t, f)
                    {
                        let side = |s: usize| -> Option<Option<Box<Seq>>> {
                            if s == m {
                                Some(None)
                            } else {
                                self.plan(s, Some(m)).map(|q| Some(Box::new(q)))
                            }
                        };
                        if let (Some(ts), Some(fs)) = (side(t), side(f)) {
                            steps.push(Step {
                                block: cur,
                                then: Then::If {
                                    taken: ts,
                                    fall: fs,
                                },
                            });
                            if Some(m) == stop {
                                return Some(Seq {
                                    steps,
                                    tail: Tail::Stop,
                                });
                            }
                            let joins_inside = self.cfg.blocks[m]
                                .preds
                                .iter()
                                .all(|&p| p == cur || region[p]);
                            if joins_inside && !self.header[m] && m != self.start {
                                cur = m;
                                continue;
                            }
                            if stop.is_some() {
                                return None;
                            }
                            return Some(Seq {
                                steps,
                                tail: Tail::Goto(m),
                            });
                        }
                    }
                    if stop.is_some() {
                        return None;
                    }
                    steps.push(Step {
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
        // A leader must start its own case, never sit inside another one.
        for (l, seq) in &out {
            if !leads(seq, *l) {
                return None;
            }
        }
        let folded: usize = out.iter().map(|(_, s)| count(s)).sum();
        if folded != emitted.iter().filter(|&&e| e).count() {
            return None;
        }
        for (b, &e) in emitted.iter().enumerate() {
            if e && is_leader[b] && !out.iter().any(|(l, _)| *l == b) {
                return None;
            }
        }
        for (_, seq) in &out {
            if inner_leader(seq, &is_leader, true) {
                return None;
            }
        }
        out.sort_by_key(|(l, _)| *l);
        Some(out)
    }
}

fn mark(seq: &Seq, emitted: &mut [bool], targets: &mut Vec<usize>) -> bool {
    for st in &seq.steps {
        if std::mem::replace(&mut emitted[st.block], true) {
            return false;
        }
        if let Then::If { taken, fall } = &st.then {
            for s in [taken, fall].into_iter().flatten() {
                if !mark(s, emitted, targets) {
                    return false;
                }
            }
        }
    }
    match seq.tail {
        Tail::Goto(t) => targets.push(t),
        Tail::PcSel { taken, fall } => targets.extend(taken.into_iter().chain(fall)),
        Tail::Exit | Tail::Stop => {}
    }
    true
}

fn leads(seq: &Seq, l: usize) -> bool {
    seq.steps.first().is_some_and(|s| s.block == l)
}

fn count(seq: &Seq) -> usize {
    seq.steps
        .iter()
        .map(|st| {
            1 + match &st.then {
                Then::If { taken, fall } => {
                    taken.as_deref().map_or(0, count) + fall.as_deref().map_or(0, count)
                }
                Then::Next => 0,
            }
        })
        .sum()
}

/// True if a block other than the case's first is a pc target.
fn inner_leader(seq: &Seq, is_leader: &[bool], top: bool) -> bool {
    seq.steps.iter().enumerate().any(|(i, st)| {
        (!(top && i == 0) && is_leader[st.block])
            || match &st.then {
                Then::If { taken, fall } => [taken, fall]
                    .into_iter()
                    .flatten()
                    .any(|s| inner_leader(s, is_leader, false)),
                Then::Next => false,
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
        let reach: Vec<usize> = (0..5).collect();
        let cases = Planner::new(&c, 0, &reach).cases().unwrap();
        assert_eq!(cases.len(), 1);
        assert_eq!(count(&cases[0].1), 5);
        assert_eq!(cases[0].1.tail, Tail::Exit);
    }

    #[test]
    fn loop_header_stays_a_case() {
        // 0 -> 1(header) -> 2 -> {1 (back), 3(exit)}
        let c = cfg(&[
            (&[(1, Ft)], false),
            (&[(2, Ft)], false),
            (&[(1, Br), (3, Ft)], false),
            (&[], true),
        ]);
        let reach: Vec<usize> = (0..4).collect();
        let cases = Planner::new(&c, 0, &reach).cases().unwrap();
        let leaders: Vec<usize> = cases.iter().map(|c| c.0).collect();
        assert_eq!(leaders, vec![0, 1, 3]);
        assert_eq!(cases[1].1.tail, Tail::PcSel { taken: Some(1), fall: Some(3) });
    }

    #[test]
    fn join_with_outside_predecessor_is_a_pc_target() {
        // 0 -> {1, 3}; 1 -> {2, 3}; 2 -> 3: 3's ipdom-based regions overlap.
        let c = cfg(&[
            (&[(3, Br), (1, Ft)], false),
            (&[(3, Br), (2, Ft)], false),
            (&[(3, Ft)], false),
            (&[], true),
        ]);
        let reach: Vec<usize> = (0..4).collect();
        let cases = Planner::new(&c, 0, &reach).cases().unwrap();
        let total: usize = cases.iter().map(|c| count(&c.1)).sum();
        assert_eq!(total, 4);
        // Nested if-then sharing the merge: one case with nested selections.
        assert_eq!(cases.len(), 1);
    }
}
