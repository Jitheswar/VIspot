//! Resource-access analysis: follows descriptors from user SGPRs through
//! scalar loads to the vector memory instructions that consume them, and
//! resolves each one to an `ACCC` hardware binding (and thus an RTS0 root
//! parameter / HLSL register).
//!
//! Abstract interpretation over the uniform CFG: every SGPR holds an
//! [`Sv`] provenance value; joins keep a value only if all predecessors agree.
//! Observed patterns (all 29 FidelityFX shaders):
//!
//! * descriptor tables: a 32-bit table pointer in user SGPR `n` is widened
//!   with `s_mov_b32 s(k+1), 0` and descriptors are fetched with
//!   `s_load_dwordx4/x8 s[..], s[k:k+1], slot*32`;
//! * root CBVs: a 64-bit VA in user SGPRs `n, n+1` is turned into an inline
//!   V# (`s_mov_b64` + `s_mov_b32 -1` + `s_mov_b32 0x31016fac`) read with
//!   `s_buffer_load_dword*`;
//! * descriptor patching: loaded V# words are modified with
//!   `s_and_b32`/`s_or_b32`/`s_bfe_u32`/`s_mul_i32` (stride / OOB mode);
//! * static samplers: S# built from literals (`s_mov_b32` x4).

use crate::accc::{Accc, BindingClass, HwBinding, ResourceDecl};
use crate::cfg::Cfg;
use crate::isa::{Encoding, Instruction, Operand};
use std::collections::{BTreeMap, BTreeSet};

/// Abstract value of one 32-bit SGPR.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Sv {
    Unknown,
    Const(u32),
    /// Initial value of user SGPR `n`.
    User(u8),
    /// Workgroup id component (from COMPUTE_PGM_RSRC2 TGID_*_EN).
    TgId(u8),
    /// `User(n) + offset` (low half of an address).
    Ptr {
        user: u8,
        offset: i32,
    },
    /// `User(n) + v` for a run-time `v` (low half of an address): a table
    /// pointer advanced by a bindless index, e.g. a waterfall loop's
    /// `s_add_u32 s16, s10, s8` with `s8 = v_readfirstlane(index << 5)`.
    DynPtr {
        user: u8,
    },
    /// `0 + SCC` written right after a 32-bit add (`s_add_u32 hi, 0,
    /// src_scc`): the high half of a 32-bit table pointer plus offset.
    Carry,
    /// Dword fetched from a descriptor table at `byte` (relative to the table
    /// base in user SGPR `user`); `modified` once ALU-patched.
    Desc {
        user: u8,
        byte: i32,
        modified: bool,
    },
    /// Dword fetched from a table at a run-time offset.
    DynDesc {
        user: u8,
    },
    /// Scalar read from a constant buffer whose V# came from root VA `user`.
    CbData {
        user: u8,
        byte: i32,
    },
}

fn join(a: Sv, b: Sv) -> Sv {
    match (a, b) {
        _ if a == b => a,
        // Descriptors fetched from the same table at different offsets (e.g.
        // a sampler chosen per branch): still that table, at a run-time slot.
        (Sv::Desc { user: u, .. } | Sv::DynDesc { user: u }, Sv::Desc { user: v, .. })
        | (Sv::Desc { user: u, .. }, Sv::DynDesc { user: v })
            if u == v =>
        {
            Sv::DynDesc { user: u }
        }
        // A pointer into the same table at different offsets (a loop that
        // advances it): that table at a run-time offset.
        (
            Sv::Ptr { user: u, .. } | Sv::DynPtr { user: u },
            Sv::Ptr { user: v, .. } | Sv::DynPtr { user: v },
        ) if u == v => Sv::DynPtr { user: u },
        // The high half of a 32-bit table pointer, with or without a carry.
        (Sv::Const(0) | Sv::Carry, Sv::Const(0) | Sv::Carry) => Sv::Carry,
        _ => Sv::Unknown,
    }
}

/// Where a consumed descriptor came from.
#[derive(Debug, Clone, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum Origin {
    /// Fetched from descriptor table (user SGPR) at a constant byte offset.
    Table {
        user_sgpr: u8,
        byte_offset: i32,
    },
    /// Fetched from a table at a dynamic offset (bindless index).
    DynamicTable {
        user_sgpr: u8,
    },
    /// V# synthesised from a 64-bit root VA held in user SGPRs.
    RootVa {
        user_sgpr: u8,
        byte_offset: i32,
    },
    /// Built from immediates (e.g. static sampler S#).
    Immediate(Vec<u32>),
    Unknown,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum Access {
    /// `s_buffer_load*` (constant-buffer read).
    ScalarLoad,
    Load,
    Store,
    Atomic,
    Sample,
    Gather,
    Query,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum Role {
    /// T# (image) or V# (buffer) operand.
    Resource,
    /// S# operand of a sampling instruction.
    Sampler,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResourceUse {
    pub inst: usize,
    pub offset: u32,
    pub op: &'static str,
    pub access: Access,
    pub role: Role,
    pub origin: Origin,
    /// Descriptor dwords were patched by scalar ALU before use.
    pub modified: bool,
    pub binding: Option<HwBinding>,
    pub decl: Option<ResourceDecl>,
}

/// One `s_load_dword*` that fetches descriptor dwords from a table.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DescFetch {
    pub inst: usize,
    pub user_sgpr: u8,
    /// `None` for dynamic (SGPR) offsets.
    pub byte_offset: Option<i32>,
    pub dwords: u8,
}

/// Byte extent of the descriptor fetches from one table pointer.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TableExtent {
    /// Max `byte_offset + 4 * dwords` over the constant-offset fetches.
    pub bytes: u32,
    /// Some fetch has a run-time (or negative) offset: no static bound.
    pub dynamic: bool,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Report {
    pub uses: Vec<ResourceUse>,
    pub fetches: Vec<DescFetch>,
    /// Constant-buffer byte offsets read per root-VA user SGPR.
    pub cb_reads: BTreeMap<u8, BTreeSet<i32>>,
}

impl Report {
    /// User SGPRs whose descriptor table holds the S# of sampling
    /// instructions (sampler tables, or the title's bindless sampler heap):
    /// the table base of every table-origin (constant or dynamic offset)
    /// sampler. `Err(sgpr)` when such a table also provides a T#/V#
    /// (resource and sampler descriptors live in different host heaps).
    pub fn sampler_tables(&self) -> Result<BTreeSet<u8>, u8> {
        let table = |o: &Origin| match *o {
            Origin::Table { user_sgpr, .. } | Origin::DynamicTable { user_sgpr } => Some(user_sgpr),
            _ => None,
        };
        let samplers: BTreeSet<u8> = self
            .uses
            .iter()
            .filter(|u| u.role == Role::Sampler)
            .filter_map(|u| table(&u.origin))
            .collect();
        match self
            .uses
            .iter()
            .filter(|u| u.role == Role::Resource)
            .filter_map(|u| table(&u.origin))
            .find(|s| samplers.contains(s))
        {
            Some(s) => Err(s),
            None => Ok(samplers),
        }
    }

    /// User SGPRs (below `user_sgprs`) that are the base of run-time-offset
    /// descriptor fetches without a binding record of their own and are not
    /// sampler tables: the title's bindless resource heap (CS `s10` with 12
    /// user SGPRs, `s8` with 10, `s12` with 14). The host must write the
    /// table-window base there even when another binding's SGPR span (a
    /// 4-SGPR root V#) covers the register (ABI 6).
    pub fn resource_heaps(&self, recorded: &[u8], user_sgprs: u8) -> BTreeSet<u8> {
        let samplers = self.sampler_tables().unwrap_or_default();
        self.fetches
            .iter()
            .filter(|f| f.byte_offset.is_none())
            .map(|f| f.user_sgpr)
            .filter(|s| *s < user_sgprs && !recorded.contains(s) && !samplers.contains(s))
            .collect()
    }

    /// Per table user SGPR, how far its descriptor fetches reach (see
    /// [`TableExtent`]). The host sizes copies of raw descriptor tables by it.
    pub fn table_extents(&self) -> BTreeMap<u8, TableExtent> {
        let mut out: BTreeMap<u8, TableExtent> = BTreeMap::new();
        for f in &self.fetches {
            let e = out.entry(f.user_sgpr).or_default();
            match f.byte_offset {
                Some(b) if b >= 0 => {
                    let end = b as u32 + 4 * f.dwords as u32;
                    e.bytes = e.bytes.max(end);
                }
                _ => e.dynamic = true,
            }
        }
        out
    }

    pub fn resolved(&self) -> usize {
        self.uses
            .iter()
            .filter(|u| u.binding.is_some() || matches!(u.origin, Origin::Immediate(_)))
            .count()
    }
}

const NREG: usize = 108; // s0..s105 + vcc_lo/vcc_hi (used as scalar temporaries)

/// Static identity of the value currently held in a scalar register or VGPR
/// spill lane. Used by [`XorPair`] to cancel `a ^ b ^ b == a` during LLVM's
/// 3-instruction temp-free SGPR swap (`a ^= b; b ^= a; a ^= b`), even when
/// one of the swapped values is `Sv::Unknown`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum DefId {
    None,
    Entry(u8),
    Inst(u32, u8),
    Join(u32, u8),
    LaneJoin(u32, u8, u8),
}

/// An intra-block XOR of two exact scalar values (`a ^ b`). Cleared before
/// every CFG edge so stale identities never cancel across loop iterations.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
struct XorPair {
    a: (Sv, DefId),
    b: (Sv, DefId),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
struct Slot {
    val: Sv,
    id: DefId,
    xor: Option<XorPair>,
}

impl Slot {
    const UNKNOWN: Slot = Slot {
        val: Sv::Unknown,
        id: DefId::None,
        xor: None,
    };

    fn fresh(val: Sv, id: DefId) -> Slot {
        Slot { val, id, xor: None }
    }
}

/// Abstract machine state: SGPR provenance plus SGPR values spilled into
/// VGPR lanes with `v_writelane_b32` (restored by `v_readlane_b32`).
#[derive(Debug, Clone, PartialEq, Eq)]
struct State {
    s: [Slot; NREG],
    lanes: BTreeMap<(u8, u8), Slot>,
}

impl State {
    fn get(&self, i: usize) -> Option<Sv> {
        self.s.get(i).map(|s| s.val)
    }

    fn clear_xors(&mut self) {
        for s in &mut self.s {
            s.xor = None;
        }
        for s in self.lanes.values_mut() {
            s.xor = None;
        }
    }

    fn join(&self, o: &State, block: usize) -> State {
        State {
            s: core::array::from_fn(|r| {
                let (a, b) = (self.s[r], o.s[r]);
                Slot {
                    val: join(a.val, b.val),
                    id: if a.id == b.id {
                        a.id
                    } else {
                        DefId::Join(block as u32, r as u8)
                    },
                    xor: None,
                }
            }),
            lanes: self
                .lanes
                .iter()
                .filter_map(|(&(v, l), &a)| {
                    let b = *o.lanes.get(&(v, l))?;
                    let val = join(a.val, b.val);
                    let id = if a.id == b.id {
                        a.id
                    } else {
                        DefId::LaneJoin(block as u32, v, l)
                    };
                    (val != Sv::Unknown || a.id == b.id)
                        .then_some(((v, l), Slot { val, id, xor: None }))
                })
                .collect(),
        }
    }
}

/// Folds the scalar ALU ops seen building immediate descriptors.
fn fold(name: &str, a: u32, b: u32) -> Option<u32> {
    Some(match name {
        "s_and_b32" => a & b,
        "s_or_b32" => a | b,
        "s_xor_b32" => a ^ b,
        "s_andn2_b32" => a & !b,
        "s_orn2_b32" => a | !b,
        "s_nand_b32" => !(a & b),
        "s_nor_b32" => !(a | b),
        "s_xnor_b32" => !(a ^ b),
        "s_lshl_b32" => a.wrapping_shl(b & 31),
        "s_lshr_b32" => a.wrapping_shr(b & 31),
        "s_ashr_i32" => ((a as i32).wrapping_shr(b & 31)) as u32,
        "s_mul_i32" => a.wrapping_mul(b),
        "s_bfm_b32" => (((1u64 << (a & 31)) - 1) as u32).wrapping_shl(b & 31),
        "s_lshl1_add_u32" => a.wrapping_shl(1).wrapping_add(b),
        "s_lshl2_add_u32" => a.wrapping_shl(2).wrapping_add(b),
        "s_lshl3_add_u32" => a.wrapping_shl(3).wrapping_add(b),
        "s_lshl4_add_u32" => a.wrapping_shl(4).wrapping_add(b),
        "s_pack_ll_b32_b16" => (a & 0xffff) | (b << 16),
        "s_pack_lh_b32_b16" => (a & 0xffff) | (b & 0xffff_0000),
        "s_pack_hh_b32_b16" => (a >> 16) | (b & 0xffff_0000),
        _ => return None,
    })
}

/// Folds 64-bit bitwise/shift scalar ops on constants.
fn fold64(name: &str, a: u64, b: u64) -> Option<u64> {
    Some(match name {
        "s_and_b64" => a & b,
        "s_or_b64" => a | b,
        "s_xor_b64" => a ^ b,
        "s_andn2_b64" => a & !b,
        "s_orn2_b64" => a | !b,
        "s_nand_b64" => !(a & b),
        "s_nor_b64" => !(a | b),
        "s_xnor_b64" => !(a ^ b),
        "s_lshl_b64" => a.wrapping_shl((b & 63) as u32),
        "s_lshr_b64" => a.wrapping_shr((b & 63) as u32),
        _ => return None,
    })
}

fn reg_range(o: &Operand) -> Option<(usize, usize)> {
    match *o {
        Operand::Sreg { idx, count } if (idx as usize) < NREG => {
            Some((idx as usize, count as usize))
        }
        _ => None,
    }
}

fn read(st: &State, o: &Operand) -> Sv {
    match *o {
        Operand::Sreg { idx, .. } if (idx as usize) < NREG => st.s[idx as usize].val,
        _ => o.const_u32().map_or(Sv::Unknown, Sv::Const),
    }
}

fn read_slot(st: &State, o: &Operand) -> Slot {
    match *o {
        Operand::Sreg { idx, .. } if (idx as usize) < NREG => st.s[idx as usize],
        _ => Slot::fresh(o.const_u32().map_or(Sv::Unknown, Sv::Const), DefId::None),
    }
}

/// Constant 64-bit widening matching `spirv.rs` / `interp.rs` `cval`:
/// inline integers sign-extend to 64 bits; float/literal constants zero-extend.
fn const_u64_words(o: &Operand) -> Option<[u32; 2]> {
    match *o {
        Operand::Int(v) => {
            let x = v as i64 as u64;
            Some([x as u32, (x >> 32) as u32])
        }
        Operand::Float(f) => Some([f.f32_bits(), 0]),
        Operand::Literal(v) => Some([v, 0]),
        _ => None,
    }
}

fn read_slots_2(st: &State, o: &Operand) -> [Slot; 2] {
    match reg_range(o) {
        Some((b, _)) => [
            st.s.get(b).copied().unwrap_or(Slot::UNKNOWN),
            st.s.get(b + 1).copied().unwrap_or(Slot::UNKNOWN),
        ],
        None => match const_u64_words(o) {
            Some([lo, hi]) => [
                Slot::fresh(Sv::Const(lo), DefId::None),
                Slot::fresh(Sv::Const(hi), DefId::None),
            ],
            None => [Slot::UNKNOWN, Slot::UNKNOWN],
        },
    }
}

fn read_n(st: &State, o: &Operand, n: usize) -> Vec<Sv> {
    match reg_range(o) {
        Some((b, _)) => (0..n)
            .map(|k| st.get(b + k).unwrap_or(Sv::Unknown))
            .collect(),
        None => vec![read(st, o); n],
    }
}

fn write_slots(st: &mut State, o: &Operand, vals: &[Slot], inst: usize) {
    if let Some((b, c)) = reg_range(o) {
        for d in 0..c {
            if b + d < NREG {
                st.s[b + d] = vals
                    .get(d)
                    .copied()
                    .unwrap_or_else(|| Slot::fresh(Sv::Unknown, DefId::Inst(inst as u32, d as u8)));
            }
        }
    }
}

fn write(st: &mut State, o: &Operand, vals: &[Sv], inst: usize) {
    if let Some((b, c)) = reg_range(o) {
        for d in 0..c {
            if b + d < NREG {
                st.s[b + d] = Slot::fresh(
                    vals.get(d).copied().unwrap_or(Sv::Unknown),
                    DefId::Inst(inst as u32, d as u8),
                );
            }
        }
    }
}

fn clobber(st: &mut State, o: &Operand, inst: usize) {
    if let Some((b, c)) = reg_range(o) {
        for d in 0..c {
            if b + d < NREG {
                st.s[b + d] = Slot::fresh(Sv::Unknown, DefId::Inst(inst as u32, d as u8));
            }
        }
    }
    if let Operand::Vreg { idx, count } = *o {
        st.lanes
            .retain(|&(v, _), _| v < idx || v >= idx.saturating_add(count));
    }
}

/// Evaluates `lhs ^ rhs` for one 32-bit scalar word: folds constants, handles
/// identity (`x ^ 0 = x`) and self-cancel (`x ^ x = 0`), and tracks/cancels
/// intra-block XOR-swaps (`a ^= b; b ^= a; a ^= b`).
fn xor_slot(lhs: Slot, rhs: Slot, def: DefId) -> Slot {
    if let (Sv::Const(a), Sv::Const(b)) = (lhs.val, rhs.val) {
        return Slot::fresh(Sv::Const(a ^ b), def);
    }
    if lhs.val == Sv::Const(0) {
        return rhs;
    }
    if rhs.val == Sv::Const(0) {
        return lhs;
    }
    if lhs.id != DefId::None && lhs.id == rhs.id {
        return Slot::fresh(Sv::Const(0), def);
    }
    if let Some(xp) = lhs.xor
        && rhs.id != DefId::None
    {
        if xp.a.1 == rhs.id {
            return Slot::fresh(xp.b.0, xp.b.1);
        }
        if xp.b.1 == rhs.id {
            return Slot::fresh(xp.a.0, xp.a.1);
        }
    }
    if let Some(xp) = rhs.xor
        && lhs.id != DefId::None
    {
        if xp.a.1 == lhs.id {
            return Slot::fresh(xp.b.0, xp.b.1);
        }
        if xp.b.1 == lhs.id {
            return Slot::fresh(xp.a.0, xp.a.1);
        }
    }
    if lhs.id != DefId::None
        && rhs.id != DefId::None
        && lhs.xor.is_none()
        && rhs.xor.is_none()
        && (lhs.val != Sv::Unknown || rhs.val != Sv::Unknown)
    {
        return Slot {
            val: Sv::Unknown,
            id: def,
            xor: Some(XorPair {
                a: (lhs.val, lhs.id),
                b: (rhs.val, rhs.id),
            }),
        };
    }
    Slot::fresh(Sv::Unknown, def)
}

/// Address `(user, byte)` of a 64-bit scalar base pointer pair.
fn base_ptr(lo: Sv, hi: Sv) -> Option<(u8, i32)> {
    let (u, off) = match lo {
        Sv::User(u) => (u, 0),
        Sv::Ptr { user, offset } => (user, offset),
        _ => return None,
    };
    match hi {
        Sv::Const(0) | Sv::Carry => Some((u, off)),
        Sv::User(h) if h == u + 1 => Some((u, off)),
        _ => None,
    }
}

/// Table user SGPR of a 64-bit scalar base `{User(n) + v, 0 [+ carry]}` with
/// a run-time `v`: a fetch from that table at a run-time offset. Only a
/// 32-bit table pointer qualifies (high half 0); a 64-bit root VA advanced by
/// a run-time value stays a raw address.
fn dyn_base_ptr(lo: Sv, hi: Sv) -> Option<u8> {
    match (lo, hi) {
        (Sv::DynPtr { user }, Sv::Const(0) | Sv::Carry) => Some(user),
        _ => None,
    }
}

/// A run-time 32-bit value that may offset a table pointer (not itself a
/// pointer or descriptor word).
fn is_offset(v: Sv) -> bool {
    matches!(
        v,
        Sv::Unknown | Sv::Const(_) | Sv::TgId(_) | Sv::CbData { .. }
    )
}

/// Classifies the provenance of a descriptor occupying `vals`.
fn origin_of(vals: &[Sv]) -> (Origin, bool) {
    if vals.iter().all(|v| matches!(v, Sv::Const(_))) {
        let c = vals
            .iter()
            .map(|v| if let Sv::Const(c) = v { *c } else { 0 })
            .collect();
        return (Origin::Immediate(c), false);
    }
    if let Sv::Desc { user, byte, .. } = vals[0] {
        let consecutive = vals.iter().enumerate().all(|(k, v)| {
            matches!(*v, Sv::Desc { user: u, byte: b, .. } if u == user && b == byte + 4 * k as i32)
        });
        if consecutive {
            let modified = vals
                .iter()
                .any(|v| matches!(v, Sv::Desc { modified: true, .. }));
            return (
                Origin::Table {
                    user_sgpr: user,
                    byte_offset: byte,
                },
                modified,
            );
        }
    }
    if let Sv::DynDesc { user } = vals[0] {
        return (Origin::DynamicTable { user_sgpr: user }, false);
    }
    if vals.len() >= 2
        && let Some((u, off)) = base_ptr(vals[0], vals[1])
    {
        return (
            Origin::RootVa {
                user_sgpr: u,
                byte_offset: off,
            },
            false,
        );
    }
    // A table descriptor with some dwords replaced by immediates still
    // identifies its slot through the first dword.
    if let Sv::Desc { user, byte, .. } = vals[0] {
        return (
            Origin::Table {
                user_sgpr: user,
                byte_offset: byte,
            },
            true,
        );
    }
    (Origin::Unknown, false)
}

fn transfer(
    st: &mut State,
    i: &Instruction,
    fetches: &mut Vec<DescFetch>,
    k: usize,
    cb: &mut BTreeMap<u8, BTreeSet<i32>>,
) {
    let src = |n: usize| i.src.get(n).map_or(Sv::Unknown, |o| read(st, o));
    match (i.enc, i.name) {
        (Encoding::Sop1, "s_mov_b32") => {
            let v = match i.src[0] {
                Operand::Sreg { .. } => read_slot(st, &i.src[0]),
                _ => Slot::fresh(src(0), DefId::Inst(k as u32, 0)),
            };
            write_slots(st, &i.dst[0], &[v], k);
        }
        (Encoding::Sop1, "s_mov_b64") => {
            let v = match i.src[0] {
                Operand::Sreg { .. } => read_slots_2(st, &i.src[0]),
                _ => match const_u64_words(&i.src[0]) {
                    Some([lo, hi]) => [
                        Slot::fresh(Sv::Const(lo), DefId::Inst(k as u32, 0)),
                        Slot::fresh(Sv::Const(hi), DefId::Inst(k as u32, 1)),
                    ],
                    None => [
                        Slot::fresh(src(0), DefId::Inst(k as u32, 0)),
                        Slot::fresh(Sv::Unknown, DefId::Inst(k as u32, 1)),
                    ],
                },
            };
            write_slots(st, &i.dst[0], &v, k);
        }
        (Encoding::Vop3, "v_writelane_b32") => {
            if let (Operand::Vreg { idx, .. }, Some(lane)) = (i.dst[0], i.src[1].const_u32()) {
                let v = match i.src[0] {
                    Operand::Sreg { .. } => read_slot(st, &i.src[0]),
                    _ => Slot::fresh(src(0), DefId::Inst(k as u32, 0)),
                };
                st.lanes.insert((idx, lane as u8), v);
            } else {
                clobber(st, &i.dst[0], k);
            }
        }
        (Encoding::Vop3, "v_readlane_b32") => {
            let v = match (i.src[0], i.src[1].const_u32()) {
                (Operand::Vreg { idx, .. }, Some(lane)) => st
                    .lanes
                    .get(&(idx, lane as u8))
                    .copied()
                    .unwrap_or_else(|| Slot::fresh(Sv::Unknown, DefId::Inst(k as u32, 0))),
                _ => Slot::fresh(Sv::Unknown, DefId::Inst(k as u32, 0)),
            };
            write_slots(st, &i.dst[0], &[v], k);
        }
        (Encoding::Sopk, "s_movk_i32") => {
            if let crate::isa::Extra::Simm16(imm) = i.extra {
                write(st, &i.dst[0], &[Sv::Const(imm as i16 as i32 as u32)], k);
            }
        }
        // Unary constant folds seen building immediate S# words (e.g.
        // `s_brev_b32 s42, 40` = 0x1400_0000).
        (Encoding::Sop1, "s_brev_b32" | "s_not_b32") if matches!(src(0), Sv::Const(_)) => {
            let Sv::Const(c) = src(0) else { unreachable!() };
            let v = if i.name == "s_brev_b32" {
                c.reverse_bits()
            } else {
                !c
            };
            write(st, &i.dst[0], &[Sv::Const(v)], k);
        }
        (Encoding::Sop1, "s_brev_b64" | "s_not_b64") => {
            let a = read_slots_2(st, &i.src[0]);
            if let (Sv::Const(lo), Sv::Const(hi)) = (a[0].val, a[1].val) {
                let x = lo as u64 | (hi as u64) << 32;
                let r = if i.name == "s_brev_b64" {
                    x.reverse_bits()
                } else {
                    !x
                };
                write(
                    st,
                    &i.dst[0],
                    &[Sv::Const(r as u32), Sv::Const((r >> 32) as u32)],
                    k,
                );
            } else {
                clobber(st, &i.dst[0], k);
            }
        }
        // 64-bit bitfield mask (e.g. `s_bfm_b64 s[40:41], 2, 54` building
        // immediate static-sampler words {0, 0x00c0_0000}).
        (Encoding::Sop2, "s_bfm_b64") => {
            if let (Sv::Const(a), Sv::Const(b)) = (src(0), src(1)) {
                let r = (1u64 << (a & 63)).wrapping_sub(1) << (b & 63);
                write(
                    st,
                    &i.dst[0],
                    &[Sv::Const(r as u32), Sv::Const((r >> 32) as u32)],
                    k,
                );
            } else {
                clobber(st, &i.dst[0], k);
            }
        }
        (Encoding::Sop2, "s_xor_b32") => {
            let a = read_slot(st, &i.src[0]);
            let b = read_slot(st, &i.src[1]);
            let v = xor_slot(a, b, DefId::Inst(k as u32, 0));
            write_slots(st, &i.dst[0], &[v], k);
        }
        (Encoding::Sop2, "s_xor_b64") => {
            let a = read_slots_2(st, &i.src[0]);
            let b = read_slots_2(st, &i.src[1]);
            let v = [
                xor_slot(a[0], b[0], DefId::Inst(k as u32, 0)),
                xor_slot(a[1], b[1], DefId::Inst(k as u32, 1)),
            ];
            write_slots(st, &i.dst[0], &v, k);
        }
        (Encoding::Sop2, "s_cselect_b32") => {
            let v = join(src(0), src(1));
            write(st, &i.dst[0], &[v], k);
        }
        (Encoding::Sop2, "s_cselect_b64") => {
            let a = read_slots_2(st, &i.src[0]);
            let b = read_slots_2(st, &i.src[1]);
            write(
                st,
                &i.dst[0],
                &[join(a[0].val, b[0].val), join(a[1].val, b[1].val)],
                k,
            );
        }
        (Encoding::Sop2, n) if fold64(n, 0, 0).is_some() => {
            let a = read_slots_2(st, &i.src[0]);
            let b_val = if matches!(n, "s_lshl_b64" | "s_lshr_b64") {
                match src(1) {
                    Sv::Const(c) => Some(c as u64),
                    _ => None,
                }
            } else {
                let b = read_slots_2(st, &i.src[1]);
                match (b[0].val, b[1].val) {
                    (Sv::Const(lo), Sv::Const(hi)) => Some(lo as u64 | (hi as u64) << 32),
                    _ => None,
                }
            };
            if let (Sv::Const(lo), Sv::Const(hi), Some(bv)) = (a[0].val, a[1].val, b_val) {
                let r = fold64(n, lo as u64 | (hi as u64) << 32, bv).unwrap();
                write(
                    st,
                    &i.dst[0],
                    &[Sv::Const(r as u32), Sv::Const((r >> 32) as u32)],
                    k,
                );
            } else {
                clobber(st, &i.dst[0], k);
            }
        }
        (Encoding::Sop2, "s_add_u32" | "s_add_i32" | "s_sub_u32" | "s_sub_i32") => {
            let sub = i.name.starts_with("s_sub");
            let v = match (src(0), src(1)) {
                (Sv::Const(a), Sv::Const(b)) => Sv::Const(if sub {
                    a.wrapping_sub(b)
                } else {
                    a.wrapping_add(b)
                }),
                (Sv::User(u), Sv::Const(c)) | (Sv::Const(c), Sv::User(u))
                    if !sub || matches!(src(1), Sv::Const(_)) =>
                {
                    Sv::Ptr {
                        user: u,
                        offset: if sub { -(c as i32) } else { c as i32 },
                    }
                }
                (Sv::Ptr { user, offset }, Sv::Const(c)) => Sv::Ptr {
                    user,
                    offset: if sub {
                        offset - c as i32
                    } else {
                        offset + c as i32
                    },
                },
                // Table pointer plus a run-time offset (a bindless index).
                (Sv::User(user) | Sv::Ptr { user, .. } | Sv::DynPtr { user }, o)
                    if is_offset(o) =>
                {
                    Sv::DynPtr { user }
                }
                (o, Sv::User(user) | Sv::Ptr { user, .. } | Sv::DynPtr { user })
                    if !sub && is_offset(o) =>
                {
                    Sv::DynPtr { user }
                }
                // `s_add_u32 hi, 0, src_scc`: carry into the high half.
                (Sv::Const(0), _) | (_, Sv::Const(0))
                    if !sub
                        && i.src.iter().any(|o| {
                            matches!(o, Operand::Special(crate::isa::SpecialSrc::Scc))
                        }) =>
                {
                    Sv::Carry
                }
                _ => Sv::Unknown,
            };
            write(st, &i.dst[0], &[v], k);
        }
        (Encoding::Sop2, "s_addc_u32" | "s_subb_u32") => {
            // High half of a pointer: stays 0 when adding 0 (table pointers are 32-bit).
            let v = match (src(0), src(1)) {
                (Sv::Const(0), Sv::Const(0)) => Sv::Const(0),
                (Sv::User(h), Sv::Const(0)) => Sv::User(h),
                _ => Sv::Unknown,
            };
            write(st, &i.dst[0], &[v], k);
        }
        (Encoding::Smem, n) if n.starts_with("s_load_dword") => {
            let base = read_n(st, &i.src[0], 2);
            let crate::isa::Extra::Smem { offset, .. } = i.extra else {
                return;
            };
            let dyn_off = i.src.get(1).map(|o| read(st, o));
            let count = i.dst.first().and_then(reg_range).map_or(0, |r| r.1);
            let vals: Vec<Sv> = match (base_ptr(base[0], base[1]), dyn_off) {
                (None, _) if let Some(u) = dyn_base_ptr(base[0], base[1]) => {
                    fetches.push(DescFetch {
                        inst: k,
                        user_sgpr: u,
                        byte_offset: None,
                        dwords: count as u8,
                    });
                    vec![Sv::DynDesc { user: u }; count]
                }
                (Some((u, off)), None | Some(Sv::Const(_))) => {
                    let extra = match dyn_off {
                        Some(Sv::Const(c)) => c as i32,
                        _ => 0,
                    };
                    let b = off + offset + extra;
                    fetches.push(DescFetch {
                        inst: k,
                        user_sgpr: u,
                        byte_offset: Some(b),
                        dwords: count as u8,
                    });
                    (0..count)
                        .map(|d| Sv::Desc {
                            user: u,
                            byte: b + 4 * d as i32,
                            modified: false,
                        })
                        .collect()
                }
                (Some((u, _)), Some(_)) => {
                    fetches.push(DescFetch {
                        inst: k,
                        user_sgpr: u,
                        byte_offset: None,
                        dwords: count as u8,
                    });
                    vec![Sv::DynDesc { user: u }; count]
                }
                _ => vec![Sv::Unknown; count],
            };
            write(st, &i.dst[0], &vals, k);
        }
        (Encoding::Smem, n) if n.starts_with("s_buffer_load") => {
            let desc = read_n(st, &i.src[0], 4);
            let crate::isa::Extra::Smem { offset, .. } = i.extra else {
                return;
            };
            let count = i.dst.first().and_then(reg_range).map_or(0, |r| r.1);
            let vals: Vec<Sv> = match (origin_of(&desc).0, i.src.get(1).map(|o| read(st, o))) {
                (
                    Origin::RootVa {
                        user_sgpr,
                        byte_offset,
                    },
                    None,
                ) => {
                    let b = byte_offset + offset;
                    let set = cb.entry(user_sgpr).or_default();
                    (0..count)
                        .map(|d| {
                            set.insert(b + 4 * d as i32);
                            Sv::CbData {
                                user: user_sgpr,
                                byte: b + 4 * d as i32,
                            }
                        })
                        .collect()
                }
                _ => vec![Sv::Unknown; count],
            };
            write(st, &i.dst[0], &vals, k);
        }
        (Encoding::Sop2, n)
            if matches!((src(0), src(1)), (Sv::Const(_), Sv::Const(_)))
                && fold(n, 0, 0).is_some() =>
        {
            let (Sv::Const(a), Sv::Const(b)) = (src(0), src(1)) else {
                unreachable!()
            };
            write(st, &i.dst[0], &[Sv::Const(fold(n, a, b).unwrap())], k);
        }
        (Encoding::Sop1 | Encoding::Sop2 | Encoding::Sopk, _) if !i.dst.is_empty() => {
            // Patching a fetched descriptor dword keeps its provenance.
            let first_desc = i
                .src
                .iter()
                .map(|o| read(st, o))
                .find(|v| matches!(v, Sv::Desc { .. }));
            let same_reg = i
                .src
                .first()
                .is_some_and(|s| reg_range(s) == reg_range(&i.dst[0]));
            match first_desc {
                Some(Sv::Desc { user, byte, .. })
                    if same_reg && reg_range(&i.dst[0]).is_some_and(|r| r.1 == 1) =>
                {
                    write(
                        st,
                        &i.dst[0],
                        &[Sv::Desc {
                            user,
                            byte,
                            modified: true,
                        }],
                        k,
                    );
                }
                _ => {
                    for d in &i.dst {
                        clobber(st, d, k);
                    }
                }
            }
        }
        _ => {
            for d in &i.dst {
                clobber(st, d, k);
            }
        }
    }
}

fn access_of(i: &Instruction) -> Option<Access> {
    let n = i.name;
    Some(match i.enc {
        Encoding::Smem if n.starts_with("s_buffer_load") => Access::ScalarLoad,
        Encoding::Mubuf | Encoding::Mtbuf => {
            if n.contains("atomic") {
                Access::Atomic
            } else if n.contains("store") {
                Access::Store
            } else if n.contains("_gl") {
                return None;
            } else {
                Access::Load
            }
        }
        Encoding::Mimg => {
            if n.contains("atomic") {
                Access::Atomic
            } else if n.contains("store") {
                Access::Store
            } else if n.contains("sample") {
                Access::Sample
            } else if n.contains("gather") {
                Access::Gather
            } else if n.contains("get_") {
                Access::Query
            } else {
                Access::Load
            }
        }
        _ => return None,
    })
}

/// Descriptor operands (`role`, operand, dwords) of a memory instruction.
fn descriptor_operands(i: &Instruction) -> Vec<(Role, Operand, usize)> {
    match i.enc {
        Encoding::Smem => vec![(Role::Resource, i.src[0], 4)],
        Encoding::Mubuf | Encoding::Mtbuf => vec![(Role::Resource, i.src[i.src.len() - 2], 4)],
        Encoding::Mimg => {
            let sampled = i.name.contains("sample")
                || i.name.contains("gather")
                || i.name.contains("get_lod");
            let n = i.src.len();
            if sampled {
                let r = i.src[n - 2];
                let rc = reg_range(&r).map_or(8, |x| x.1);
                vec![(Role::Resource, r, rc), (Role::Sampler, i.src[n - 1], 4)]
            } else {
                let r = i.src[n - 1];
                vec![(Role::Resource, r, reg_range(&r).map_or(8, |x| x.1))]
            }
        }
        _ => vec![],
    }
}

fn resolve_binding(accc: &Accc, origin: &Origin, role: Role) -> Option<HwBinding> {
    let hw: Vec<&HwBinding> = accc.bindings.hw().collect();
    match *origin {
        Origin::Table {
            user_sgpr,
            byte_offset,
        } => hw
            .iter()
            .find(|b| {
                b.user_sgpr == user_sgpr
                    && matches!(
                        b.class(),
                        BindingClass::SrvInTable | BindingClass::UavInTable
                    )
                    && b.table_byte_offset() as i32 == byte_offset
            })
            .copied()
            .copied(),
        Origin::RootVa { user_sgpr, .. } => hw
            .iter()
            .find(|b| b.user_sgpr == user_sgpr && b.class() == BindingClass::RootCbv)
            .copied()
            .copied(),
        Origin::Immediate(_) if role == Role::Sampler => hw
            .iter()
            .find(|b| b.class() == BindingClass::StaticSampler)
            .copied()
            .copied(),
        _ => None,
    }
}

fn decl_for(accc: &Accc, b: &HwBinding) -> Option<ResourceDecl> {
    let class = match b.class() {
        BindingClass::SrvInTable => 0,
        BindingClass::UavInTable => 1,
        _ => return None,
    };
    accc.bindings
        .decls()
        .find(|d| d.class == class && d.register == b.register)
        .copied()
}

/// Runs the analysis on a decoded program.
pub fn analyze(accc: &Accc, insts: &[Instruction], cfg: &Cfg) -> Report {
    let mut entry = State {
        s: core::array::from_fn(|r| Slot::fresh(Sv::Unknown, DefId::Entry(r as u8))),
        lanes: BTreeMap::new(),
    };
    for (u, v) in entry
        .s
        .iter_mut()
        .enumerate()
        .take(accc.hw.rsrc2.user_sgpr as usize)
    {
        v.val = Sv::User(u as u8);
    }
    for (axis, s) in accc.hw.rsrc2.system_sgprs().tgid.iter().enumerate() {
        if let Some(s) = s {
            entry.s[*s as usize].val = Sv::TgId(axis as u8);
        }
    }
    let n = cfg.blocks.len();
    let mut ins: Vec<Option<State>> = vec![None; n];
    ins[0] = Some(entry);
    let order = cfg.rpo();
    let mut scratch = (Vec::new(), BTreeMap::new());
    // Fixpoint over block entry states.
    let mut changed = true;
    while changed {
        changed = false;
        for &b in &order {
            let Some(mut st) = ins[b].clone() else {
                continue;
            };
            let blk = &cfg.blocks[b];
            for (k, i) in insts.iter().enumerate().take(blk.last + 1).skip(blk.first) {
                transfer(&mut st, i, &mut scratch.0, k, &mut scratch.1);
            }
            st.clear_xors();
            for &(s, _) in &cfg.blocks[b].succs {
                let new = match &ins[s] {
                    None => st.clone(),
                    Some(old) => old.join(&st, s),
                };
                if ins[s].as_ref() != Some(&new) {
                    ins[s] = Some(new);
                    changed = true;
                }
            }
        }
    }
    // Final pass: record fetches and uses with converged entry states.
    let mut report = Report::default();
    for &b in &order {
        let Some(mut st) = ins[b].clone() else {
            continue;
        };
        let blk = &cfg.blocks[b];
        for (k, i) in insts.iter().enumerate().take(blk.last + 1).skip(blk.first) {
            if let Some(access) = access_of(i) {
                for (role, op, dwords) in descriptor_operands(i) {
                    let vals = read_n(&st, &op, dwords);
                    let (origin, modified) = origin_of(&vals);
                    let binding = resolve_binding(accc, &origin, role);
                    let decl = binding.as_ref().and_then(|b| decl_for(accc, b));
                    report.uses.push(ResourceUse {
                        inst: k,
                        offset: i.offset,
                        op: i.name,
                        access,
                        role,
                        origin,
                        modified,
                        binding,
                        decl,
                    });
                }
            }
            transfer(&mut st, i, &mut report.fetches, k, &mut report.cb_reads);
        }
    }
    report.uses.sort_by_key(|u| (u.inst, u.role));
    report.fetches.sort_by_key(|f| f.inst);
    report.fetches.dedup();
    report
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::accc::tests::build_fspx;
    use crate::isa::decode_all;

    #[test]
    fn table_and_root_cbv_patterns_resolve() {
        // Mirrors the observed prologue (synthetic encodings, wave32):
        //   s_mov_b64 s[8:9], s[6:7] ; s_mov_b32 s10, -1 ; s_mov_b32 s11, 0x31016fac
        //   s_buffer_load_dwordx2 s[8:9], s[8:11], 0x60
        //   s_mov_b32 s8, s4 ; s_mov_b32 s9, 0 ; s_load_dwordx4 s[8:11], s[8:9], 0x160
        //   s_and_b32 s11, s11, 0xcfffffff
        //   buffer_store_dwordx4 v[0:3], v7, s[8:11], 0 offen ; s_endpgm
        let words: [u32; 15] = [
            0xbe88_0406,
            0xbe8a_03c1,
            0xbe8b_03ff,
            0x3101_6fac,
            0xf424_0204,
            0xfa00_0060,
            0xbe88_0304,
            0xbe89_0380,
            0xf408_0204,
            0xfa00_0160,
            0x870b_ff0b,
            0xcfff_ffff,
            0xe078_1000,
            0x8002_0007,
            0xbf81_0000,
        ];
        let code: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let insts = decode_all(&code, false).unwrap();
        let cfg = Cfg::build(&insts).unwrap();
        // build_fspx declares u11 at table dword 0x58 via user SGPR 4.
        let blob = build_fspx(&[1; 16], &words, true);
        let accc = Accc::parse(&blob).unwrap();
        let r = analyze(&accc, &insts, &cfg);
        assert_eq!(
            r.fetches,
            vec![DescFetch {
                inst: 6,
                user_sgpr: 4,
                byte_offset: Some(0x160),
                dwords: 4
            }]
        );
        assert_eq!(r.uses.len(), 2);
        let cb = &r.uses[0];
        assert_eq!(cb.access, Access::ScalarLoad);
        assert_eq!(
            cb.origin,
            Origin::RootVa {
                user_sgpr: 6,
                byte_offset: 0
            }
        );
        assert_eq!(r.cb_reads[&6], BTreeSet::from([0x60, 0x64]));
        let st = &r.uses[1];
        assert_eq!(st.access, Access::Store);
        assert_eq!(
            st.origin,
            Origin::Table {
                user_sgpr: 4,
                byte_offset: 0x160
            }
        );
        assert!(st.modified);
        let b = st.binding.unwrap();
        assert_eq!((b.register, b.class()), (11, BindingClass::UavInTable));
        assert_eq!(st.decl.unwrap().kind, 11);
    }

    #[test]
    fn table_extents_cover_the_furthest_fetch() {
        let f = |user_sgpr, byte_offset, dwords| DescFetch {
            inst: 0,
            user_sgpr,
            byte_offset,
            dwords,
        };
        let r = Report {
            // s4: a V# at +0x180 and a T# at +0x1e0 (title CS 4e7588021fe867a8
            // style); s11: S# 16 bytes apart plus a run-time index.
            fetches: vec![
                f(4, Some(0x180), 4),
                f(4, Some(0x1e0), 8),
                f(4, Some(0), 8),
                f(11, Some(0x10), 4),
                f(11, None, 4),
                f(6, Some(-4), 1),
            ],
            ..Default::default()
        };
        let e = r.table_extents();
        assert_eq!(
            e[&4],
            TableExtent {
                bytes: 0x200,
                dynamic: false
            }
        );
        assert_eq!(
            e[&11],
            TableExtent {
                bytes: 0x20,
                dynamic: true
            }
        );
        assert!(e[&6].dynamic, "a negative offset has no static bound");
        assert_eq!(e.len(), 3);
    }

    #[test]
    fn join_and_immediates() {
        assert_eq!(join(Sv::Const(1), Sv::Const(1)), Sv::Const(1));
        assert_eq!(join(Sv::Const(1), Sv::User(1)), Sv::Unknown);
        let d = |user, byte| Sv::Desc {
            user,
            byte,
            modified: false,
        };
        // Same table, different slots: a run-time slot of that table.
        assert_eq!(join(d(11, 0x400), d(11, 0x430)), Sv::DynDesc { user: 11 });
        assert_eq!(
            join(Sv::DynDesc { user: 11 }, d(11, 0x400)),
            Sv::DynDesc { user: 11 }
        );
        assert_eq!(join(d(4, 0), d(11, 0)), Sv::Unknown);
        let (o, m) = origin_of(&[Sv::Const(1), Sv::Const(2), Sv::Const(3), Sv::Const(4)]);
        assert_eq!(o, Origin::Immediate(vec![1, 2, 3, 4]));
        assert!(!m);
        assert_eq!(
            origin_of(&[Sv::DynDesc { user: 5 }; 4]).0,
            Origin::DynamicTable { user_sgpr: 5 }
        );
        assert_eq!(
            base_ptr(
                Sv::Ptr {
                    user: 4,
                    offset: 32
                },
                Sv::Const(0)
            ),
            Some((4, 32))
        );
        assert_eq!(base_ptr(Sv::User(6), Sv::User(7)), Some((6, 0)));
        assert_eq!(base_ptr(Sv::User(6), Sv::User(9)), None);
    }

    #[test]
    fn folds_immediate_sampler_and_tracks_lane_spills() {
        // s_movk_i32 s16, 0x3092 ; s_bfm_b32 s17, 12, 12 ; s_mov_b64 s[18:19], 0x18500000
        // v_writelane_b32 v1, s6, 0 ; v_writelane_b32 v1, s7, 1 ; s_mov_b32 s6, 0 ; s_mov_b32 s7, 0
        // v_readlane_b32 s8, v1, 0 ; v_readlane_b32 s9, v1, 1 ; s_mov_b32 s10, -1 ; s_mov_b32 s11, 0
        // s_buffer_load_dword s12, s[8:11], 0x10
        // image_sample_lz v[0:3], v[4:5], s[20:27], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D ; s_endpgm
        let words: [u32; 25] = [
            0xb010_3092,
            0x9211_8c8c,
            0xbe92_04ff,
            0x1850_0000,
            0xd761_0001,
            0x0001_0006,
            0xd761_0001,
            0x0001_0207,
            0xbe86_0380,
            0xbe87_0380,
            0xd760_0008,
            0x0001_0101,
            0xd760_0009,
            0x0001_0301,
            0xbe8a_03c1,
            0xbe8b_0380,
            0xf420_0304,
            0xfa00_0010,
            0xf09c_0f08,
            0x0085_0004,
            0xbf81_0000,
            0,
            0,
            0,
            0,
        ];
        let code: Vec<u8> = words[..21].iter().flat_map(|w| w.to_le_bytes()).collect();
        let insts = decode_all(&code, false).unwrap();
        assert_eq!(insts[1].to_llvm(), "s_bfm_b32 s17, 12, 12");
        assert_eq!(insts[7].to_llvm(), "v_readlane_b32 s8, v1, 0");
        let cfg = Cfg::build(&insts).unwrap();
        let blob = build_fspx(&[1; 16], &words[..21], true);
        let accc = Accc::parse(&blob).unwrap();
        let r = analyze(&accc, &insts, &cfg);
        let cb = r
            .uses
            .iter()
            .find(|u| u.access == Access::ScalarLoad)
            .unwrap();
        assert_eq!(
            cb.origin,
            Origin::RootVa {
                user_sgpr: 6,
                byte_offset: 0
            }
        );
        let samp = r.uses.iter().find(|u| u.role == Role::Sampler).unwrap();
        assert_eq!(
            samp.origin,
            Origin::Immediate(vec![0x3092, 0x00ff_f000, 0x1850_0000, 0])
        );
        assert_eq!(fold("s_bfm_b32", 12, 12), Some(0x00ff_f000));
        assert_eq!(fold("s_lshl_b32", 1, 33), Some(2));
        assert_eq!(fold("s_nand_b32", 1, 1), Some(!1));
        assert_eq!(fold("s_unknown_op", 1, 1), None);
    }

    #[test]
    fn folds_bfm_b64_immediate_sampler_and_tracks_xor_swaps() {
        // Test 1: immediate S# built with `s_bfm_b64 s[24:25], 2, 54` +
        // `s_mov_b64 s[26:27], 0x14500000` (seen across ~800 native title CS).
        let bfm_words: [u32; 18] = [
            0xbe96_0304,
            0xbe97_0380,
            0xf40c_030b,
            0xfa00_0000,
            0x9298_b682,
            0xbe9a_04ff,
            0x1450_0000,
            0x7e02_02ff,
            0x3fa0_0000,
            0x7e04_02f0,
            0xbf8c_c07f,
            0xf09c_0f08,
            0x00c3_0401,
            0x7e06_0280,
            0xbf8c_3f70,
            0xdc78_8000,
            0x0002_0403,
            0xbf81_0000,
        ];
        let code: Vec<u8> = bfm_words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let cs = crate::fssm::ComputeProgram {
            record: 0,
            code: &code,
            wave32: true,
            user_sgprs: 12,
            rsrc2: 0x998,
            threads: [32, 1, 1],
            bindings: vec![],
        };
        let fe = crate::translator::title_compute_frontend(&cs).unwrap();
        let samp = fe
            .resources
            .uses
            .iter()
            .find(|u| u.role == Role::Sampler)
            .unwrap();
        assert_eq!(
            samp.origin,
            Origin::Immediate(vec![0, 0x00c0_0000, 0x1450_0000, 0])
        );

        // Test 2: LLVM temp-free XOR-swap of the sampler-heap pointer `s11`
        // (with an interleaved instruction) AND 64-bit XOR-swap of the fetched
        // S# registers `s[24:27]` <-> `s[28:31]` (where `s[28:31]` are Unknown).
        let xor_words: [u32; 30] = [
            0xbe96_0304,
            0xbe97_0380,
            0xf40c_030b,
            0xfa00_0000,
            0xbe94_030b,
            0x8914_0014,
            0xbe95_0380,
            0x8900_0014,
            0x8914_0014,
            0xbe9e_0300,
            0xbe9f_0380,
            0xf408_060f,
            0xfa00_0020,
            0x899c_181c,
            0x8998_181c,
            0x899c_181c,
            0x899e_1a1e,
            0x899a_1a1e,
            0x899e_1a1e,
            0x7e02_02ff,
            0x3f19_999a,
            0x7e04_02f0,
            0xbf8c_c07f,
            0xf09c_0f08,
            0x00e3_0401,
            0x7e06_0280,
            0xbf8c_3f70,
            0xdc78_8000,
            0x0002_0403,
            0xbf81_0000,
        ];
        let code2: Vec<u8> = xor_words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let cs2 = crate::fssm::ComputeProgram {
            record: 0,
            code: &code2,
            wave32: true,
            user_sgprs: 12,
            rsrc2: 0x998,
            threads: [32, 1, 1],
            bindings: vec![],
        };
        let fe2 = crate::translator::title_compute_frontend(&cs2).unwrap();
        let samp2 = fe2
            .resources
            .uses
            .iter()
            .find(|u| u.role == Role::Sampler)
            .unwrap();
        assert_eq!(
            samp2.origin,
            Origin::Table {
                user_sgpr: 11,
                byte_offset: 0x20,
            }
        );
        assert_eq!(fe2.resources.sampler_tables(), Ok(BTreeSet::from([11])));
    }

    #[test]
    fn lane_join_and_xor_helpers_are_sound() {
        // VGPR spill-lane join preserves table provenance (same table,
        // different offsets -> DynDesc).
        let mut a = State {
            s: [Slot::UNKNOWN; NREG],
            lanes: BTreeMap::new(),
        };
        let mut b = a.clone();
        a.lanes.insert(
            (10, 3),
            Slot::fresh(
                Sv::Desc {
                    user: 11,
                    byte: 0x400,
                    modified: false,
                },
                DefId::Inst(1, 0),
            ),
        );
        b.lanes.insert(
            (10, 3),
            Slot::fresh(
                Sv::Desc {
                    user: 11,
                    byte: 0x430,
                    modified: false,
                },
                DefId::Inst(2, 0),
            ),
        );
        let j = a.join(&b, 5);
        assert_eq!(j.lanes[&(10, 3)].val, Sv::DynDesc { user: 11 });
        assert_eq!(j.lanes[&(10, 3)].id, DefId::LaneJoin(5, 10, 3));

        // Intra-block XOR-swap cancels even when one side is Sv::Unknown, and
        // `clear_xors` prevents stale cancellation across CFG boundaries.
        let x = Slot::fresh(Sv::User(11), DefId::Entry(11));
        let y = Slot::fresh(Sv::Unknown, DefId::Join(7, 20));
        let xy = xor_slot(x, y, DefId::Inst(10, 0));
        assert!(xy.xor.is_some());
        let recovered_x = xor_slot(xy, y, DefId::Inst(11, 0));
        assert_eq!(recovered_x, x);
        let recovered_y = xor_slot(xy, recovered_x, DefId::Inst(12, 0));
        assert_eq!(recovered_y, y);
        // After clearing XORs at a CFG edge, cancellation must not fire.
        let mut st = a;
        st.s[0] = xy;
        st.clear_xors();
        assert_eq!(xor_slot(st.s[0], y, DefId::Inst(13, 0)).val, Sv::Unknown);
    }
}
