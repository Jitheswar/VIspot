//! Device-memory access sweep and provenance classifier.
//!
//! Mirrors every device-memory emission path in [`crate::spirv`] (`s_load`,
//! `s_buffer_load`, `buffer_*`, `tbuffer_*`, `flat_*`, `global_*`) and
//! classifies each reachable memory instruction as either bounded by today's
//! emitter or unbounded, grouped by the CFG-aware provenance of its address
//! or buffer descriptor (V#).
//!
//! Used by `examples/access_classes.rs` to inventory every unbounded device
//! access across `shaders.rpf`, `.cache/pso-dump`, and FidelityFX.

use crate::accc::{Accc, BindingClass};
use crate::isa::{Encoding, Extra, FlatSeg, Instruction, Operand, SpecialSrc, SrcMods};
use crate::resources::{Origin, Role};
use crate::translator::Frontend;
use std::collections::{BTreeMap, HashSet};
use std::fmt;

const NSREG: usize = 108;

/// Kind of device-memory instruction (all paths that reach `psb_load`,
/// `psb_store`, or inline `ConvertUToPtr` atomics in `spirv.rs`).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum AccessKind {
    SmemLoad,
    SmemBufferLoad,
    BufferLoad,
    BufferStore,
    BufferAtomic,
    FlatLoad,
    FlatStore,
    FlatAtomic,
}

impl AccessKind {
    pub fn is_write(self) -> bool {
        matches!(
            self,
            Self::BufferStore | Self::BufferAtomic | Self::FlatStore | Self::FlatAtomic
        )
    }

    pub fn is_buffer(self) -> bool {
        matches!(
            self,
            Self::SmemBufferLoad | Self::BufferLoad | Self::BufferStore | Self::BufferAtomic
        )
    }

    pub fn is_flat(self) -> bool {
        matches!(self, Self::FlatLoad | Self::FlatStore | Self::FlatAtomic)
    }
}

/// Where a value loaded from memory originated.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum LoadSource {
    RootCb,
    TableBuf,
    RawSmem,
    RawFlat,
    OtherBuf,
    Lds,
    Image,
}

impl fmt::Display for LoadSource {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(match self {
            Self::RootCb => "root_cb",
            Self::TableBuf => "table_buf",
            Self::RawSmem => "raw_smem",
            Self::RawFlat => "raw_flat",
            Self::OtherBuf => "other_buf",
            Self::Lds => "lds",
            Self::Image => "image",
        })
    }
}

/// Why an access is already bounded in the current emitter (hybrid / compute).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum BoundReason {
    /// `s_load` or `flat_load` recognized in `fe.resources.fetches` (bounded
    /// by `PC_TABLE_BYTES` / `PC_SAMPLER_BYTES` / hybrid `mirror_bytes`).
    TableWindowFetch,
    /// `s_getpc_b64`-derived read intercepted by `code_table` in `psb_load`.
    CodeImage,
    /// Buffer access in `fe.resources.root_bounds` (bounded by `user[u+2]`).
    RootDescriptor,
    /// Buffer access through a table / dynamic-table V# whose base, stride,
    /// `num_records`, and `OOB_SELECT` (bits 28..29) are unmodified.
    TableVsharp,
    /// Immediate V# with `num_records == 0` and `OOB_SELECT != 2` (always OOB).
    NullVsharp,
}

/// Classification of an unbounded device-memory access by provenance.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum AccessClass {
    // -- SMEM raw s_load --
    /// Raw `s_load` from a 2-dword root CBV (`0x102`) user SGPR pair.
    SmemRootCbv2,
    /// Raw `s_load` from a 2-dword root SRV/UAV (`0x100`/`0x103`, `dwords == 2`).
    SmemRootSrvUav2,
    /// Raw `s_load` from a 4-dword root descriptor (`0x2`/`0x100`) pair.
    SmemRootVsharp,
    /// Raw `s_load` from an unbound user SGPR pair.
    SmemUnboundUserPair,
    /// Raw `s_load` from a 32-bit table pointer + offset missed by `resources.rs`.
    SmemTablePtrMissed,
    /// Raw `s_load` from an inline raytracing BVH node pointer (`image_bvh_intersect_ray` program).
    SmemBvhTraversal,
    /// Raw `s_load` from a 64-bit pointer loaded from memory.
    SmemLoadedPtr(LoadSource),
    /// Raw `s_load` from an other/unknown SGPR pair.
    SmemOther,

    // -- FLAT / GLOBAL (load, store, atomic) --
    /// FLAT/GLOBAL using `saddr` holding a 32-bit table pointer `{User(u), 0|Carry}`.
    FlatSaddrTablePtr,
    /// FLAT/GLOBAL using `vaddr64` holding `{User(u) + v, 0|Carry}` missed by `resources.rs`
    /// (e.g. carry via `v_add_co_ci_u32`, `v_lshl_add`, or store/atomic).
    FlatVaddrTablePtrMissed,
    /// FLAT/GLOBAL using `saddr` or `vaddr64` built from a 64-bit root VA (`User(u), User(u+1)`).
    FlatRootVa,
    /// FLAT/GLOBAL through a 4-SGPR root V# or root constants.
    FlatRootVsharp,
    /// FLAT/GLOBAL inside an inline raytracing BVH traversal shader (`image_bvh_intersect_ray`).
    FlatBvhTraversal,
    /// FLAT/GLOBAL using a 64-bit pointer loaded from memory.
    FlatLoadedPtr(LoadSource),
    /// FLAT/GLOBAL using another/unknown address.
    FlatOther,

    // -- Buffer V# (s_buffer_load / MUBUF / MTBUF) --
    /// Inline V# built from a 2-dword root CBV (`0x102`), not in `root_bounds`.
    VsharpRootCbv2,
    /// Inline V# built from a 2-dword root SRV/UAV (`0x100`/`0x103`, `dwords == 2`), not in `root_bounds`.
    VsharpRootSrvUav2,
    /// Inline V# built from a `RootVa` without any root binding (unbound user SGPR or negative offset).
    VsharpRootUnbound,
    /// Table/DynamicTable V# forced raw (`w1 &= 0xc000ffff`, `w2 *= max(stride, 1)`, `w3 = (w3 & 0xcfffffff) | 0x30000000`).
    /// Safe when host V# has accurate `stride`/`num_records` (total bytes preserved).
    VsharpTableForcedRaw,
    /// Table/DynamicTable V# whose `w3` `OOB_SELECT` bits (28..29) were patched to non-raw or unknown.
    VsharpTablePatchedOob,
    /// Table/DynamicTable V# whose `w2` (`num_records`) was patched or overwritten.
    VsharpTablePatchedNumRecords,
    /// Table/DynamicTable V# whose `w1` (stride / high address) was patched or overwritten.
    VsharpTablePatchedStride,
    /// Table/DynamicTable V# whose `w0` (base low) was patched or overwritten.
    VsharpTablePatchedBase,
    /// Table/DynamicTable V# where `w3` was replaced with a raw-OOB constant (`OOB_SELECT == 3`)
    /// while `w0..w2` remained unmodified table words.
    VsharpTableConstWord3Raw,
    /// `Origin::Unknown` V# whose base actually came from a root VA missed by `resources.rs`.
    VsharpUnknownFromRootVa,
    /// `Origin::Unknown` V# whose base came from a table descriptor missed by `resources.rs`.
    VsharpUnknownFromTable,
    /// `Origin::Unknown` V# whose base was loaded from memory.
    VsharpUnknownFromLoaded(LoadSource),
    /// `Origin::Unknown` V# with other provenance.
    VsharpUnknownOther,
    /// Immediate V# with non-zero `num_records` or `OOB_SELECT == 2`.
    VsharpImmediateNonZero,
}

impl fmt::Display for AccessClass {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::SmemRootCbv2 => write!(f, "smem.root_cbv2"),
            Self::SmemRootSrvUav2 => write!(f, "smem.root_srv_uav2"),
            Self::SmemRootVsharp => write!(f, "smem.root_vsharp"),
            Self::SmemUnboundUserPair => write!(f, "smem.unbound_user_pair"),
            Self::SmemTablePtrMissed => write!(f, "smem.table_ptr_missed"),
            Self::SmemBvhTraversal => write!(f, "smem.bvh_traversal"),
            Self::SmemLoadedPtr(s) => write!(f, "smem.loaded_ptr({s})"),
            Self::SmemOther => write!(f, "smem.other"),
            Self::FlatSaddrTablePtr => write!(f, "flat.saddr_table_ptr"),
            Self::FlatVaddrTablePtrMissed => write!(f, "flat.vaddr_table_ptr_missed"),
            Self::FlatRootVa => write!(f, "flat.root_va"),
            Self::FlatRootVsharp => write!(f, "flat.root_vsharp"),
            Self::FlatBvhTraversal => write!(f, "flat.bvh_traversal"),
            Self::FlatLoadedPtr(s) => write!(f, "flat.loaded_ptr({s})"),
            Self::FlatOther => write!(f, "flat.other"),
            Self::VsharpRootCbv2 => write!(f, "vsharp.root_cbv2"),
            Self::VsharpRootSrvUav2 => write!(f, "vsharp.root_srv_uav2"),
            Self::VsharpRootUnbound => write!(f, "vsharp.root_unbound"),
            Self::VsharpTableForcedRaw => write!(f, "vsharp.table_forced_raw"),
            Self::VsharpTablePatchedOob => write!(f, "vsharp.table_patched_oob"),
            Self::VsharpTablePatchedNumRecords => write!(f, "vsharp.table_patched_num_records"),
            Self::VsharpTablePatchedStride => write!(f, "vsharp.table_patched_stride"),
            Self::VsharpTablePatchedBase => write!(f, "vsharp.table_patched_base"),
            Self::VsharpTableConstWord3Raw => write!(f, "vsharp.table_const_w3_raw"),
            Self::VsharpUnknownFromRootVa => write!(f, "vsharp.unknown_from_root_va"),
            Self::VsharpUnknownFromTable => write!(f, "vsharp.unknown_from_table"),
            Self::VsharpUnknownFromLoaded(s) => write!(f, "vsharp.unknown_from_loaded({s})"),
            Self::VsharpUnknownOther => write!(f, "vsharp.unknown_other"),
            Self::VsharpImmediateNonZero => write!(f, "vsharp.immediate_nonzero"),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BoundStatus {
    Bounded(BoundReason),
    Unbounded(AccessClass),
}

/// One classified device-memory instruction.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DeviceAccess {
    pub inst: usize,
    pub offset: u32,
    pub op: &'static str,
    pub kind: AccessKind,
    pub status: BoundStatus,
    /// Both base words of a V# came from the host's translated mirror.
    pub mirrored_buffer_base: bool,
    /// Short provenance description (address / V# words) for reporting.
    pub detail: String,
}

/// Complete sweep report for one program.
#[derive(Debug, Clone, Default)]
pub struct AccessReport {
    pub accesses: Vec<DeviceAccess>,
}

impl AccessReport {
    pub fn unbounded(&self) -> impl Iterator<Item = &DeviceAccess> {
        self.accesses
            .iter()
            .filter(|a| matches!(a.status, BoundStatus::Unbounded(_)))
    }

    pub fn bounded_count(&self) -> usize {
        self.accesses
            .iter()
            .filter(|a| matches!(a.status, BoundStatus::Bounded(_)))
            .count()
    }
}

// ----------------------------------------------------------------- lattice

/// Bitmask of which bit fields of a table-fetched descriptor word were
/// modified by scalar ALU after fetching.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash)]
struct PatchMask(u8);

impl PatchMask {
    const NONE: Self = Self(0);
    const LOW_0_15: Self = Self(1 << 0);
    const HI_16_31: Self = Self(1 << 1);
    const OOB_28_29: Self = Self(1 << 2);
    const FMT_0_27: Self = Self(1 << 3);
    const OTHER: Self = Self(1 << 4);

    fn union(self, o: Self) -> Self {
        Self(self.0 | o.0)
    }

    fn is_empty(self) -> bool {
        self.0 == 0
    }

    fn has(self, f: Self) -> bool {
        self.0 & f.0 != 0
    }

    fn from_changed_bits(bits: u32) -> Self {
        let mut m = Self::NONE;
        if bits & 0x0000_ffff != 0 {
            m = m.union(Self::LOW_0_15);
        }
        if bits & 0xffff_0000 != 0 {
            m = m.union(Self::HI_16_31);
        }
        if bits & 0x3000_0000 != 0 {
            m = m.union(Self::OOB_28_29);
        }
        if bits & 0x0fff_ffff != 0 {
            m = m.union(Self::FMT_0_27);
        }
        m
    }
}

/// CFG-aware provenance of one 32-bit register (SGPR or VGPR).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum Prov {
    Undef,
    Unknown,
    Const(u32),
    User(u8),
    /// `User(u)` with only bits 16..31 modified (V# stride / swizzle bits).
    UserHi(u8),
    /// `User(u) + carry` (64-bit VA high half after `addc` / `add_co_ci`).
    UserHiCarry(u8),
    /// `User(u) + offset` (`None` = dynamic offset).
    UserPtr {
        user: u8,
        offset: Option<i32>,
    },
    /// `0 + carry` (32-bit table pointer high half).
    Carry,
    /// Address derived from `s_getpc_b64` (code image).
    CodePc,
    /// Dword fetched from a descriptor table via `window_fetch`.
    Desc {
        user: u8,
        byte: Option<i32>,
        word: Option<u8>,
        patch: PatchMask,
        /// Known value of `OOB_SELECT` (bits 29:28) when forced by constant bit ops.
        oob: Option<u8>,
    },
    /// Value loaded from memory (or LDS / image).
    Loaded(LoadSource),
    /// `Loaded(src) + offset` (low half of a loaded pointer).
    LoadedPtr(LoadSource),
    /// `Loaded(src) + carry` (high half of a loaded pointer).
    LoadedCarry(LoadSource),
}

impl fmt::Display for Prov {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match *self {
            Self::Undef => write!(f, "undef"),
            Self::Unknown => write!(f, "unk"),
            Self::Const(c) => write!(f, "{c:#x}"),
            Self::User(u) => write!(f, "u{u}"),
            Self::UserHi(u) => write!(f, "u{u}|hi"),
            Self::UserHiCarry(u) => write!(f, "u{u}+c"),
            Self::UserPtr {
                user,
                offset: Some(o),
            } => write!(f, "u{user}+{o:#x}"),
            Self::UserPtr { user, offset: None } => write!(f, "u{user}+dyn"),
            Self::Carry => write!(f, "0+c"),
            Self::CodePc => write!(f, "code_pc"),
            Self::Desc {
                user,
                byte,
                word,
                patch,
                oob,
            } => {
                write!(f, "desc(u{user}")?;
                if let Some(b) = byte {
                    write!(f, "+{b:#x}")?;
                } else {
                    write!(f, "+dyn")?;
                }
                if let Some(w) = word {
                    write!(f, ".w{w}")?;
                }
                if !patch.is_empty() {
                    write!(f, "!")?;
                    if patch.has(PatchMask::OOB_28_29) {
                        if let Some(o) = oob {
                            write!(f, "oob={o}")?;
                        } else {
                            write!(f, "oob")?;
                        }
                    }
                    if patch.has(PatchMask::LOW_0_15) {
                        write!(f, "lo")?;
                    }
                    if patch.has(PatchMask::HI_16_31) {
                        write!(f, "hi")?;
                    }
                    if patch.has(PatchMask::OTHER) {
                        write!(f, "*")?;
                    }
                }
                write!(f, ")")
            }
            Self::Loaded(s) => write!(f, "ld({s})"),
            Self::LoadedPtr(s) => write!(f, "ld({s})+off"),
            Self::LoadedCarry(s) => write!(f, "ld({s})+c"),
        }
    }
}

fn join_prov(a: Prov, b: Prov) -> Prov {
    use Prov::*;
    if a == b {
        return a;
    }
    match (a, b) {
        (Undef, x) | (x, Undef) => x,
        (User(u) | UserHi(u), User(v) | UserHi(v)) if u == v => UserHi(u),
        (User(u) | UserHi(u) | UserHiCarry(u), UserHiCarry(v))
        | (UserHiCarry(v), User(u) | UserHi(u))
            if u == v =>
        {
            UserHiCarry(u)
        }
        (User(u) | UserPtr { user: u, .. }, User(v) | UserPtr { user: v, .. }) if u == v => {
            UserPtr {
                user: u,
                offset: None,
            }
        }
        (Const(0) | Carry, Const(0) | Carry) => Carry,
        (CodePc, CodePc) => CodePc,
        (
            Desc {
                user: u1,
                byte: b1,
                word: w1,
                patch: p1,
                oob: o1,
            },
            Desc {
                user: u2,
                byte: b2,
                word: w2,
                patch: p2,
                oob: o2,
            },
        ) if u1 == u2 => Desc {
            user: u1,
            byte: if b1 == b2 { b1 } else { None },
            word: if w1 == w2 { w1 } else { None },
            patch: p1.union(p2),
            oob: if o1 == o2 { o1 } else { None },
        },
        (Loaded(s1) | LoadedPtr(s1), Loaded(s2) | LoadedPtr(s2)) if s1 == s2 => LoadedPtr(s1),
        (Loaded(s1) | LoadedCarry(s1), LoadedCarry(s2)) | (LoadedCarry(s2), Loaded(s1))
            if s1 == s2 =>
        {
            LoadedCarry(s1)
        }
        _ => Unknown,
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct State {
    s: [Prov; NSREG],
    v: BTreeMap<u8, Prov>,
    lanes: BTreeMap<(u8, u8), Prov>,
}

impl State {
    fn join(&self, o: &Self) -> Self {
        let s = core::array::from_fn(|r| join_prov(self.s[r], o.s[r]));
        let mut v = BTreeMap::new();
        for (&reg, &p1) in &self.v {
            if let Some(&p2) = o.v.get(&reg) {
                let j = join_prov(p1, p2);
                if j != Prov::Unknown {
                    v.insert(reg, j);
                }
            }
        }
        let mut lanes = BTreeMap::new();
        for (&k, &p1) in &self.lanes {
            if let Some(&p2) = o.lanes.get(&k) {
                let j = join_prov(p1, p2);
                if j != Prov::Unknown {
                    lanes.insert(k, j);
                }
            }
        }
        Self { s, v, lanes }
    }

    fn rd_s(&self, idx: u8) -> Prov {
        self.s.get(idx as usize).copied().unwrap_or(Prov::Unknown)
    }

    fn rd_v(&self, idx: u8) -> Prov {
        self.v.get(&idx).copied().unwrap_or(Prov::Unknown)
    }

    fn rd_op(&self, o: &Operand) -> Prov {
        match *o {
            Operand::Sreg { idx, .. } => self.rd_s(idx),
            Operand::Vreg { idx, .. } => self.rd_v(idx),
            _ => o.const_u32().map_or(Prov::Unknown, Prov::Const),
        }
    }

    fn wr_s(&mut self, o: &Operand, vals: &[Prov]) {
        if let Operand::Sreg { idx, count } = *o {
            for k in 0..count as usize {
                let r = idx as usize + k;
                if r < NSREG {
                    self.s[r] = vals.get(k).copied().unwrap_or(Prov::Unknown);
                }
            }
        }
    }

    fn wr_v(&mut self, idx: u8, count: u8, vals: &[Prov]) {
        for k in 0..count {
            let r = idx.saturating_add(k);
            self.lanes.retain(|&(vr, _), _| vr != r);
            let p = vals.get(k as usize).copied().unwrap_or(Prov::Unknown);
            if p == Prov::Unknown {
                self.v.remove(&r);
            } else {
                self.v.insert(r, p);
            }
        }
    }

    fn clobber(&mut self, o: &Operand) {
        match *o {
            Operand::Sreg { idx, count } => {
                for k in 0..count as usize {
                    let r = idx as usize + k;
                    if r < NSREG {
                        self.s[r] = Prov::Unknown;
                    }
                }
            }
            Operand::Vreg { idx, count } => {
                self.lanes
                    .retain(|&(v, _), _| v < idx || v >= idx.saturating_add(count));
                self.v
                    .retain(|&v, _| v < idx || v >= idx.saturating_add(count));
            }
            _ => {}
        }
    }
}

fn plain_valu(i: &Instruction) -> bool {
    i.mods.iter().all(|m| *m == SrcMods::default())
        && match i.extra {
            Extra::None => true,
            Extra::Valu {
                clamp,
                omod,
                op_sel,
                dpp,
                sdwa,
            } => !clamp && omod == 0 && op_sel == 0 && dpp.is_none() && sdwa.is_none(),
            _ => false,
        }
}

fn is_scalar_offset(p: Prov) -> bool {
    matches!(
        p,
        Prov::Unknown
            | Prov::Const(_)
            | Prov::Loaded(_)
            | Prov::LoadedPtr(_)
            | Prov::LoadedCarry(_)
    )
}

fn fold_const(name: &str, a: u32, b: u32) -> Option<u32> {
    Some(match name {
        "s_and_b32" | "v_and_b32" => a & b,
        "s_or_b32" | "v_or_b32" => a | b,
        "s_xor_b32" | "v_xor_b32" => a ^ b,
        "s_andn2_b32" => a & !b,
        "s_lshl_b32" | "v_lshlrev_b32" => a.wrapping_shl(b & 31),
        "s_lshr_b32" | "v_lshrrev_b32" => a.wrapping_shr(b & 31),
        "s_mul_i32" => a.wrapping_mul(b),
        "s_bfm_b32" => (((1u64 << (a & 31)) - 1) as u32).wrapping_shl(b & 31),
        _ => return None,
    })
}

fn add_prov(a: Prov, b: Prov, sub: bool, has_scc: bool) -> Prov {
    use Prov::*;
    if !sub && has_scc {
        match (a, b) {
            (Const(0), _) | (_, Const(0)) => return Carry,
            (User(u), _) | (_, User(u)) => return UserHiCarry(u),
            (UserHi(u), _) | (_, UserHi(u)) => return UserHiCarry(u),
            (Loaded(s), _) | (_, Loaded(s)) => return LoadedCarry(s),
            (CodePc, _) | (_, CodePc) => return CodePc,
            _ => {}
        }
    }
    match (a, b) {
        (Const(x), Const(y)) => Const(if sub {
            x.wrapping_sub(y)
        } else {
            x.wrapping_add(y)
        }),
        (CodePc, _) => CodePc,
        (_, CodePc) if !sub => CodePc,
        (User(u), Const(c)) => UserPtr {
            user: u,
            offset: Some(if sub { -(c as i32) } else { c as i32 }),
        },
        (Const(c), User(u)) if !sub => UserPtr {
            user: u,
            offset: Some(c as i32),
        },
        (
            UserPtr {
                user,
                offset: Some(o),
            },
            Const(c),
        ) => UserPtr {
            user,
            offset: Some(if sub {
                o.wrapping_sub(c as i32)
            } else {
                o.wrapping_add(c as i32)
            }),
        },
        (
            Const(c),
            UserPtr {
                user,
                offset: Some(o),
            },
        ) if !sub => UserPtr {
            user,
            offset: Some(o.wrapping_add(c as i32)),
        },
        (User(u) | UserPtr { user: u, .. }, o) if is_scalar_offset(o) => UserPtr {
            user: u,
            offset: None,
        },
        (o, User(u) | UserPtr { user: u, .. }) if !sub && is_scalar_offset(o) => UserPtr {
            user: u,
            offset: None,
        },
        (Loaded(s) | LoadedPtr(s), _) => LoadedPtr(s),
        (_, Loaded(s) | LoadedPtr(s)) if !sub => LoadedPtr(s),
        (
            Desc {
                user,
                byte,
                word,
                patch,
                ..
            },
            _,
        ) => Desc {
            user,
            byte,
            word,
            patch: patch.union(PatchMask::OTHER),
            oob: None,
        },
        (
            _,
            Desc {
                user,
                byte,
                word,
                patch,
                ..
            },
        ) if !sub => Desc {
            user,
            byte,
            word,
            patch: patch.union(PatchMask::OTHER),
            oob: None,
        },
        _ => Unknown,
    }
}

fn addc_prov(a: Prov, b: Prov) -> Prov {
    use Prov::*;
    match (a, b) {
        (Const(0), Const(0)) => Carry,
        (CodePc, _) | (_, CodePc) => CodePc,
        (User(u) | UserHi(u) | UserHiCarry(u), Const(0))
        | (Const(0), User(u) | UserHi(u) | UserHiCarry(u)) => UserHiCarry(u),
        (Loaded(s) | LoadedCarry(s), Const(0)) | (Const(0), Loaded(s) | LoadedCarry(s)) => {
            LoadedCarry(s)
        }
        // `addc hi, hi, v_hi` where hi is User(u) or Loaded(s)
        (User(u) | UserHi(u) | UserHiCarry(u), _) | (_, User(u) | UserHi(u) | UserHiCarry(u)) => {
            UserHiCarry(u)
        }
        (Loaded(s) | LoadedCarry(s), _) | (_, Loaded(s) | LoadedCarry(s)) => LoadedCarry(s),
        _ => Unknown,
    }
}

fn vsharp_load_source(
    fe: &Frontend,
    k: usize,
    w0: Prov,
    w1: Prov,
    uses_map: &BTreeMap<usize, Origin>,
) -> LoadSource {
    if fe.resources.root_bound(k).is_some()
        || matches!(uses_map.get(&k), Some(Origin::RootVa { .. }))
        || is_root_va_pair(w0, w1).is_some()
    {
        return LoadSource::RootCb;
    }
    if matches!(
        uses_map.get(&k),
        Some(Origin::Table { .. } | Origin::DynamicTable { .. })
    ) {
        return LoadSource::TableBuf;
    }
    LoadSource::OtherBuf
}

fn transfer(
    st: &mut State,
    fe: &Frontend,
    i: &Instruction,
    k: usize,
    fetch_map: &BTreeMap<usize, (u8, Option<i32>)>,
    uses_map: &BTreeMap<usize, Origin>,
) {
    let src = |n: usize| i.src.get(n).map_or(Prov::Unknown, |o| st.rd_op(o));
    match (i.enc, i.name) {
        (Encoding::Sop1, "s_getpc_b64") => {
            st.wr_s(&i.dst[0], &[Prov::CodePc, Prov::CodePc]);
        }
        (Encoding::Sop1, "s_mov_b32") => {
            let v = src(0);
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Sop1, "s_mov_b64") => {
            let v = match i.src[0] {
                Operand::Sreg { idx, .. } => [st.rd_s(idx), st.rd_s(idx + 1)],
                _ => match src(0) {
                    Prov::Const(c) if c >> 31 == 0 => [Prov::Const(c), Prov::Const(0)],
                    p => [p, Prov::Unknown],
                },
            };
            st.wr_s(&i.dst[0], &v);
        }
        (Encoding::Sopk, "s_movk_i32") => {
            if let Extra::Simm16(imm) = i.extra {
                st.wr_s(&i.dst[0], &[Prov::Const(imm as i16 as i32 as u32)]);
            }
        }
        (Encoding::Sop1, "s_brev_b32" | "s_not_b32") if matches!(src(0), Prov::Const(_)) => {
            let Prov::Const(c) = src(0) else {
                unreachable!()
            };
            let v = if i.name == "s_brev_b32" {
                c.reverse_bits()
            } else {
                !c
            };
            st.wr_s(&i.dst[0], &[Prov::Const(v)]);
        }
        (Encoding::Sop1, "s_bitset1_b32" | "s_bitset0_b32") => {
            if let Some(Operand::Sreg { idx, count: 1 }) = i.dst.first().copied() {
                let cur = st.rd_s(idx);
                let bit = match src(0) {
                    Prov::Const(b) => Some(b & 31),
                    _ => None,
                };
                let next = match (cur, bit) {
                    (Prov::Const(c), Some(b)) => Prov::Const(if i.name == "s_bitset1_b32" {
                        c | (1 << b)
                    } else {
                        c & !(1 << b)
                    }),
                    (Prov::User(u) | Prov::UserHi(u), Some(b)) if b >= 16 => Prov::UserHi(u),
                    (Prov::CodePc, Some(b)) if b >= 16 => Prov::CodePc,
                    (
                        Prov::Desc {
                            user,
                            byte,
                            word,
                            patch,
                            oob,
                        },
                        Some(b),
                    ) => {
                        let oob = if b == 28 || b == 29 {
                            oob.map(|o| {
                                let mask = 1u8 << (b - 28);
                                if i.name == "s_bitset1_b32" {
                                    o | mask
                                } else {
                                    o & !mask
                                }
                            })
                        } else {
                            oob
                        };
                        Prov::Desc {
                            user,
                            byte,
                            word,
                            patch: patch.union(PatchMask::from_changed_bits(1u32 << b)),
                            oob,
                        }
                    }
                    (
                        Prov::Desc {
                            user,
                            byte,
                            word,
                            patch,
                            ..
                        },
                        None,
                    ) => Prov::Desc {
                        user,
                        byte,
                        word,
                        patch: patch.union(PatchMask::OTHER),
                        oob: None,
                    },
                    _ => Prov::Unknown,
                };
                st.wr_s(&i.dst[0], &[next]);
            }
        }
        (Encoding::Sop2, "s_add_u32" | "s_add_i32" | "s_sub_u32" | "s_sub_i32") => {
            let sub = i.name.starts_with("s_sub");
            let has_scc = i
                .src
                .iter()
                .any(|o| matches!(o, Operand::Special(SpecialSrc::Scc)));
            let v = add_prov(src(0), src(1), sub, has_scc);
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Sop2, "s_addc_u32" | "s_subb_u32") => {
            let v = addc_prov(src(0), src(1));
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Sop2, "s_or_b32" | "s_and_b32") => {
            let (a, b) = (src(0), src(1));
            let is_or = i.name == "s_or_b32";
            let v = match (a, b) {
                (Prov::Const(x), Prov::Const(y)) => Prov::Const(if is_or { x | y } else { x & y }),
                (Prov::User(u) | Prov::UserHi(u), Prov::Const(c))
                | (Prov::Const(c), Prov::User(u) | Prov::UserHi(u))
                    if c & 0xffff == if is_or { 0 } else { 0xffff } =>
                {
                    Prov::UserHi(u)
                }
                (Prov::CodePc, Prov::Const(c)) | (Prov::Const(c), Prov::CodePc)
                    if c & 0xffff == if is_or { 0 } else { 0xffff } =>
                {
                    Prov::CodePc
                }
                (
                    Prov::Desc {
                        user,
                        byte,
                        word,
                        patch,
                        oob,
                    },
                    Prov::Const(c),
                )
                | (
                    Prov::Const(c),
                    Prov::Desc {
                        user,
                        byte,
                        word,
                        patch,
                        oob,
                    },
                ) => {
                    let changed = if is_or { c } else { !c };
                    let oob_bits = ((c >> 28) & 3) as u8;
                    let oob = if is_or {
                        if oob_bits == 3 {
                            Some(3)
                        } else {
                            oob.map(|o| o | oob_bits)
                        }
                    } else if oob_bits == 0 {
                        Some(0)
                    } else {
                        oob.map(|o| o & oob_bits)
                    };
                    Prov::Desc {
                        user,
                        byte,
                        word,
                        patch: patch.union(PatchMask::from_changed_bits(changed)),
                        oob,
                    }
                }
                (
                    Prov::Desc {
                        user,
                        byte,
                        word,
                        patch,
                        ..
                    },
                    _,
                )
                | (
                    _,
                    Prov::Desc {
                        user,
                        byte,
                        word,
                        patch,
                        ..
                    },
                ) => Prov::Desc {
                    user,
                    byte,
                    word,
                    patch: patch.union(PatchMask::OTHER),
                    oob: None,
                },
                (Prov::UserHiCarry(u), Prov::Const(c)) | (Prov::Const(c), Prov::UserHiCarry(u))
                    if c & 0xffff == if is_or { 0 } else { 0xffff } =>
                {
                    Prov::UserHiCarry(u)
                }
                _ => Prov::Unknown,
            };
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Sop2, n)
            if matches!((src(0), src(1)), (Prov::Const(_), Prov::Const(_)))
                && fold_const(n, 0, 0).is_some() =>
        {
            let (Prov::Const(a), Prov::Const(b)) = (src(0), src(1)) else {
                unreachable!()
            };
            st.wr_s(&i.dst[0], &[Prov::Const(fold_const(n, a, b).unwrap())]);
        }
        (Encoding::Sop2, "s_cselect_b32") => {
            let v = join_prov(src(0), src(1));
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Sop1 | Encoding::Sop2 | Encoding::Sopk, _) if !i.dst.is_empty() => {
            let first_desc = i
                .src
                .iter()
                .map(|o| st.rd_op(o))
                .find(|v| matches!(v, Prov::Desc { .. }));
            let same_reg = i.src.first().is_some_and(|s| *s == i.dst[0]);
            let preserve_mul = i.name == "s_mul_i32" && matches!(src(0), Prov::Desc { .. });
            if let Some(Prov::Desc {
                user,
                byte,
                word,
                patch,
                ..
            }) = first_desc
                && (same_reg || preserve_mul)
                && matches!(i.dst[0], Operand::Sreg { count: 1, .. })
            {
                st.wr_s(
                    &i.dst[0],
                    &[Prov::Desc {
                        user,
                        byte,
                        word,
                        patch: patch.union(PatchMask::OTHER),
                        oob: None,
                    }],
                );
            } else {
                for d in &i.dst {
                    st.clobber(d);
                }
            }
        }
        (Encoding::Vop3, "v_writelane_b32") => {
            if let (Operand::Vreg { idx, .. }, Some(lane)) = (i.dst[0], i.src[1].const_u32()) {
                let v = src(0);
                st.v.remove(&idx);
                st.lanes.insert((idx, lane as u8), v);
            } else {
                st.clobber(&i.dst[0]);
            }
        }
        (Encoding::Vop3, "v_readlane_b32") => {
            let v = match (i.src[0], i.src[1].const_u32()) {
                (Operand::Vreg { idx, .. }, Some(lane)) => st
                    .lanes
                    .get(&(idx, lane as u8))
                    .copied()
                    .unwrap_or_else(|| st.rd_v(idx)),
                _ => Prov::Unknown,
            };
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Vop1, "v_readfirstlane_b32") => {
            let v = src(0);
            st.wr_s(&i.dst[0], &[v]);
        }
        (Encoding::Vop1 | Encoding::Vop2 | Encoding::Vop3, "v_mov_b32")
            if plain_valu(i) && matches!(i.dst.first(), Some(Operand::Vreg { count: 1, .. })) =>
        {
            let Some(&Operand::Vreg { idx, .. }) = i.dst.first() else {
                unreachable!()
            };
            let v = src(0);
            st.wr_v(idx, 1, &[v]);
        }
        (Encoding::Vop2 | Encoding::Vop3, "v_add_nc_u32" | "v_add_u32" | "v_add_co_u32")
            if plain_valu(i) && matches!(i.dst.first(), Some(Operand::Vreg { count: 1, .. })) =>
        {
            let Some(&Operand::Vreg { idx, .. }) = i.dst.first() else {
                unreachable!()
            };
            let v = add_prov(src(0), src(1), false, false);
            for d in &i.dst[1..] {
                st.clobber(d);
            }
            st.wr_v(idx, 1, &[v]);
        }
        (Encoding::Vop2 | Encoding::Vop3, "v_add_co_ci_u32")
            if plain_valu(i) && matches!(i.dst.first(), Some(Operand::Vreg { count: 1, .. })) =>
        {
            let Some(&Operand::Vreg { idx, .. }) = i.dst.first() else {
                unreachable!()
            };
            let v = addc_prov(src(0), src(1));
            for d in &i.dst[1..] {
                st.clobber(d);
            }
            st.wr_v(idx, 1, &[v]);
        }
        (Encoding::Vop3, "v_lshl_add_u32")
            if plain_valu(i) && matches!(i.dst.first(), Some(Operand::Vreg { count: 1, .. })) =>
        {
            let Some(&Operand::Vreg { idx, .. }) = i.dst.first() else {
                unreachable!()
            };
            let v = add_prov(src(2), Prov::Unknown, false, false);
            st.wr_v(idx, 1, &[v]);
        }
        (Encoding::Vop3, "v_mad_u64_u32" | "v_mad_i64_i32")
            if plain_valu(i) && matches!(i.dst.first(), Some(Operand::Vreg { count: 2, .. })) =>
        {
            let Some(&Operand::Vreg { idx, .. }) = i.dst.first() else {
                unreachable!()
            };
            // src[2] is the 64-bit addend (often a 64-bit base pointer).
            let (lo, hi) = match i.src.get(2).copied() {
                Some(Operand::Sreg { idx: s, .. }) => (st.rd_s(s), st.rd_s(s + 1)),
                Some(Operand::Vreg { idx: v, .. }) => (st.rd_v(v), st.rd_v(v + 1)),
                _ => (Prov::Unknown, Prov::Unknown),
            };
            let nlo = add_prov(lo, Prov::Unknown, false, false);
            let nhi = addc_prov(hi, Prov::Const(0));
            for d in &i.dst[1..] {
                st.clobber(d);
            }
            st.wr_v(idx, 2, &[nlo, nhi]);
        }
        (Encoding::Vop2 | Encoding::Vop3, "v_cndmask_b32")
            if plain_valu(i) && matches!(i.dst.first(), Some(Operand::Vreg { count: 1, .. })) =>
        {
            let Some(&Operand::Vreg { idx, .. }) = i.dst.first() else {
                unreachable!()
            };
            let v = join_prov(src(0), src(1));
            st.wr_v(idx, 1, &[v]);
        }
        (Encoding::Smem, n) if n.starts_with("s_load_dword") => {
            let count = match i.dst.first() {
                Some(&Operand::Sreg { count, .. }) => count as usize,
                _ => 0,
            };
            if let Some(&(user, byte)) = fetch_map.get(&k) {
                let vals: Vec<Prov> = (0..count)
                    .map(|d| Prov::Desc {
                        user,
                        byte: byte.map(|b| b + 4 * d as i32),
                        word: Some(d as u8),
                        patch: PatchMask::NONE,
                        oob: None,
                    })
                    .collect();
                st.wr_s(&i.dst[0], &vals);
            } else {
                let (lo, hi) = match i.src.first().copied() {
                    Some(Operand::Sreg { idx, .. }) => (st.rd_s(idx), st.rd_s(idx + 1)),
                    _ => (Prov::Unknown, Prov::Unknown),
                };
                let src_kind = if is_root_va_pair(lo, hi).is_some() {
                    LoadSource::RootCb
                } else {
                    LoadSource::RawSmem
                };
                st.wr_s(&i.dst[0], &vec![Prov::Loaded(src_kind); count]);
            }
        }
        (Encoding::Smem, n) if n.starts_with("s_buffer_load") => {
            let count = match i.dst.first() {
                Some(&Operand::Sreg { count, .. }) => count as usize,
                _ => 0,
            };
            let (w0, w1) = match i.src.first().copied() {
                Some(Operand::Sreg { idx, .. }) => (st.rd_s(idx), st.rd_s(idx + 1)),
                _ => (Prov::Unknown, Prov::Unknown),
            };
            let lsrc = vsharp_load_source(fe, k, w0, w1, uses_map);
            st.wr_s(&i.dst[0], &vec![Prov::Loaded(lsrc); count]);
        }
        (Encoding::Mubuf | Encoding::Mtbuf, n) if !n.contains("store") && !n.contains("_gl") => {
            if let Some(&Operand::Vreg { idx, count }) = i.dst.first() {
                let (w0, w1) = match i.src.get(i.src.len().wrapping_sub(2)).copied() {
                    Some(Operand::Sreg { idx: b, .. }) => (st.rd_s(b), st.rd_s(b + 1)),
                    _ => (Prov::Unknown, Prov::Unknown),
                };
                let lsrc = vsharp_load_source(fe, k, w0, w1, uses_map);
                st.wr_v(idx, count, &vec![Prov::Loaded(lsrc); count as usize]);
            }
        }
        (Encoding::Flat, n) if n.contains("load") => {
            if let Some(&Operand::Vreg { idx, count }) = i.dst.first() {
                if let Some(&(user, byte)) = fetch_map.get(&k) {
                    let vals: Vec<Prov> = (0..count as usize)
                        .map(|d| Prov::Desc {
                            user,
                            byte: byte.map(|b| b + 4 * d as i32),
                            word: Some(d as u8),
                            patch: PatchMask::NONE,
                            oob: None,
                        })
                        .collect();
                    st.wr_v(idx, count, &vals);
                } else {
                    st.wr_v(
                        idx,
                        count,
                        &vec![Prov::Loaded(LoadSource::RawFlat); count as usize],
                    );
                }
            }
        }
        (Encoding::Ds, n) if n.contains("read") => {
            if let Some(&Operand::Vreg { idx, count }) = i.dst.first() {
                st.wr_v(
                    idx,
                    count,
                    &vec![Prov::Loaded(LoadSource::Lds); count as usize],
                );
            }
        }
        (Encoding::Mimg, n) if !n.contains("store") => {
            if let Some(&Operand::Vreg { idx, count }) = i.dst.first() {
                st.wr_v(
                    idx,
                    count,
                    &vec![Prov::Loaded(LoadSource::Image); count as usize],
                );
            }
        }
        _ => {
            for d in &i.dst {
                st.clobber(d);
            }
        }
    }
}

// ------------------------------------------------------------ classifiers

fn is_code_pair(lo: Prov, hi: Prov) -> bool {
    matches!((lo, hi), (Prov::CodePc, _) | (_, Prov::CodePc))
}

fn is_root_va_pair(lo: Prov, hi: Prov) -> Option<(u8, Option<i32>)> {
    let (u, off) = match lo {
        Prov::User(u) => (u, Some(0)),
        Prov::UserPtr { user, offset } => (user, offset),
        _ => return None,
    };
    match hi {
        Prov::User(h) | Prov::UserHi(h) | Prov::UserHiCarry(h) if h == u + 1 => Some((u, off)),
        _ => None,
    }
}

fn is_table_ptr_pair(lo: Prov, hi: Prov) -> Option<u8> {
    let u = match lo {
        Prov::User(u) | Prov::UserPtr { user: u, .. } => u,
        _ => return None,
    };
    match hi {
        Prov::Const(0) | Prov::Carry => Some(u),
        _ => None,
    }
}

fn loaded_pair_source(lo: Prov, hi: Prov) -> Option<LoadSource> {
    let s_lo = match lo {
        Prov::Loaded(s) | Prov::LoadedPtr(s) => Some(s),
        _ => None,
    };
    let s_hi = match hi {
        Prov::Loaded(s) | Prov::LoadedCarry(s) | Prov::LoadedPtr(s) => Some(s),
        _ => None,
    };
    s_lo.or(s_hi)
}

fn has_root_vsharp(accc: &Accc, user_sgpr: u8) -> bool {
    accc.bindings
        .hw()
        .any(|b| b.user_sgpr == user_sgpr && b.is_root_vsharp())
}

fn has_root_cbv(accc: &Accc, user_sgpr: u8) -> bool {
    accc.bindings
        .hw()
        .any(|b| b.user_sgpr == user_sgpr && b.class() == BindingClass::RootCbv)
}

fn has_root_srv_uav2(accc: &Accc, user_sgpr: u8) -> bool {
    accc.bindings
        .hw()
        .any(|b| b.user_sgpr == user_sgpr && matches!(b.kind, 0x100 | 0x103) && b.dwords == 2)
}

fn classify_smem_load(
    fe: &Frontend,
    k: usize,
    i: &Instruction,
    st: &State,
    fetches: &HashSet<usize>,
    has_bvh: bool,
) -> (BoundStatus, String) {
    if fetches.contains(&k) {
        return (
            BoundStatus::Bounded(BoundReason::TableWindowFetch),
            "table_fetch".into(),
        );
    }
    let (lo, hi) = match i.src.first().copied() {
        Some(Operand::Sreg { idx, .. }) => (st.rd_s(idx), st.rd_s(idx + 1)),
        _ => (Prov::Unknown, Prov::Unknown),
    };
    let detail = format!("s_pair=({lo}, {hi})");
    if is_code_pair(lo, hi) {
        return (BoundStatus::Bounded(BoundReason::CodeImage), detail);
    }
    if let Some((u, _)) = is_root_va_pair(lo, hi) {
        let cls = if has_root_vsharp(&fe.accc, u) {
            AccessClass::SmemRootVsharp
        } else if has_root_cbv(&fe.accc, u) {
            AccessClass::SmemRootCbv2
        } else if has_root_srv_uav2(&fe.accc, u) {
            AccessClass::SmemRootSrvUav2
        } else {
            AccessClass::SmemUnboundUserPair
        };
        return (BoundStatus::Unbounded(cls), detail);
    }
    if is_table_ptr_pair(lo, hi).is_some() {
        return (
            BoundStatus::Unbounded(AccessClass::SmemTablePtrMissed),
            detail,
        );
    }
    if let Some(src) = loaded_pair_source(lo, hi) {
        return (
            BoundStatus::Unbounded(AccessClass::SmemLoadedPtr(src)),
            detail,
        );
    }
    if has_bvh {
        return (
            BoundStatus::Unbounded(AccessClass::SmemBvhTraversal),
            detail,
        );
    }
    (BoundStatus::Unbounded(AccessClass::SmemOther), detail)
}

fn classify_flat(
    fe: &Frontend,
    k: usize,
    i: &Instruction,
    kind: AccessKind,
    st: &State,
    fetches: &HashSet<usize>,
    has_bvh: bool,
) -> (BoundStatus, String) {
    if kind == AccessKind::FlatLoad && fetches.contains(&k) {
        return (
            BoundStatus::Bounded(BoundReason::TableWindowFetch),
            "flat_table_fetch".into(),
        );
    }
    let saddr = match i.src.last() {
        Some(&Operand::Sreg { idx, .. }) if i.src.len() > 1 => Some(idx),
        _ => None,
    };
    let (mode, lo, hi) = match saddr {
        Some(sa) => ("saddr", st.rd_s(sa), st.rd_s(sa + 1)),
        None => match i.src.first().copied() {
            Some(Operand::Vreg { idx: va, count: 2 }) => ("vaddr64", st.rd_v(va), st.rd_v(va + 1)),
            _ => ("vaddr?", Prov::Unknown, Prov::Unknown),
        },
    };
    let detail = format!("{mode}=({lo}, {hi})");
    if kind == AccessKind::FlatLoad && is_code_pair(lo, hi) {
        return (BoundStatus::Bounded(BoundReason::CodeImage), detail);
    }
    if is_table_ptr_pair(lo, hi).is_some() {
        let cls = if saddr.is_some() {
            AccessClass::FlatSaddrTablePtr
        } else {
            AccessClass::FlatVaddrTablePtrMissed
        };
        return (BoundStatus::Unbounded(cls), detail);
    }
    if let Some((u, _)) = is_root_va_pair(lo, hi) {
        if has_root_vsharp(&fe.accc, u) {
            return (BoundStatus::Unbounded(AccessClass::FlatRootVsharp), detail);
        }
        if has_root_cbv(&fe.accc, u) || has_root_srv_uav2(&fe.accc, u) {
            return (BoundStatus::Unbounded(AccessClass::FlatRootVa), detail);
        }
    }
    if let Some(src) = loaded_pair_source(lo, hi) {
        return (
            BoundStatus::Unbounded(AccessClass::FlatLoadedPtr(src)),
            detail,
        );
    }
    if has_bvh {
        return (
            BoundStatus::Unbounded(AccessClass::FlatBvhTraversal),
            detail,
        );
    }
    (BoundStatus::Unbounded(AccessClass::FlatOther), detail)
}

fn buffer_words(i: &Instruction, st: &State) -> [Prov; 4] {
    let base_op = match i.enc {
        Encoding::Smem => i.src.first().copied(),
        _ => i.src.get(i.src.len().wrapping_sub(2)).copied(),
    };
    match base_op {
        Some(Operand::Sreg { idx, .. }) => [
            st.rd_s(idx),
            st.rd_s(idx + 1),
            st.rd_s(idx + 2),
            st.rd_s(idx + 3),
        ],
        _ => [Prov::Unknown; 4],
    }
}

fn mirrored_buffer_base(i: &Instruction, st: &State) -> bool {
    let [lo, hi, ..] = buffer_words(i, st);
    match (lo, hi) {
        (
            Prov::Desc {
                user: u0,
                byte: b0,
                word: w0,
                patch: p0,
                ..
            },
            Prov::Desc {
                user: u1,
                byte: b1,
                word: w1,
                patch: p1,
                ..
            },
        ) if u0 == u1
            && p0.is_empty()
            && !p1.has(PatchMask::LOW_0_15)
            && !p1.has(PatchMask::OTHER) =>
        {
            match (b0, b1) {
                (Some(b0), Some(b1)) => b0 % 16 == 0 && b0.checked_add(4) == Some(b1),
                (None, None) => w0 == Some(0) && w1 == Some(1),
                _ => false,
            }
        }
        _ => false,
    }
}

fn classify_buffer(
    fe: &Frontend,
    k: usize,
    i: &Instruction,
    kind: AccessKind,
    st: &State,
    uses_map: &BTreeMap<usize, Origin>,
) -> (BoundStatus, String) {
    let [w0, w1, w2, w3] = buffer_words(i, st);
    let detail = format!("v#=({w0}, {w1}, {w2}, {w3})");
    if !kind.is_write() && is_code_pair(w0, w1) {
        return (BoundStatus::Bounded(BoundReason::CodeImage), detail);
    }
    if fe.resources.root_bound(k).is_some() {
        return (BoundStatus::Bounded(BoundReason::RootDescriptor), detail);
    }
    let origin = uses_map.get(&k).cloned().unwrap_or(Origin::Unknown);
    match origin {
        Origin::Immediate(ref words) => {
            let num = words.get(2).copied().unwrap_or(0);
            let oob = (words.get(3).copied().unwrap_or(0) >> 28) & 3;
            if num == 0 && oob != 2 {
                (BoundStatus::Bounded(BoundReason::NullVsharp), detail)
            } else {
                (
                    BoundStatus::Unbounded(AccessClass::VsharpImmediateNonZero),
                    detail,
                )
            }
        }
        Origin::RootVa {
            user_sgpr,
            byte_offset,
        } => {
            let cls = if byte_offset >= 0 && has_root_cbv(&fe.accc, user_sgpr) {
                AccessClass::VsharpRootCbv2
            } else if byte_offset >= 0 && has_root_srv_uav2(&fe.accc, user_sgpr) {
                AccessClass::VsharpRootSrvUav2
            } else {
                AccessClass::VsharpRootUnbound
            };
            (BoundStatus::Unbounded(cls), detail)
        }
        Origin::Table { .. } | Origin::DynamicTable { .. } => {
            // Inspect all four words individually.
            let w0_ok = matches!(w0, Prov::Desc { patch, .. } if patch.is_empty());
            let w1_ok = matches!(w1, Prov::Desc { patch, .. } if patch.is_empty());
            let w2_ok = matches!(w2, Prov::Desc { patch, .. } if patch.is_empty());
            let w3_ok = matches!(
                w3,
                Prov::Desc { patch, .. }
                    if !patch.has(PatchMask::OOB_28_29) && !patch.has(PatchMask::OTHER)
            );
            if w0_ok && w1_ok && w2_ok && w3_ok {
                return (BoundStatus::Bounded(BoundReason::TableVsharp), detail);
            }
            // Compiler "force raw" idiom: w0 unmodified, w1 stride cleared (only
            // bits 16..31 touched), w2 scaled by max(stride, 1), w3 OOB_SELECT forced to 3.
            let w1_hi_only = matches!(
                w1,
                Prov::Desc { patch, .. }
                    if !patch.has(PatchMask::LOW_0_15) && !patch.has(PatchMask::OTHER)
            );
            let w2_from_desc = matches!(w2, Prov::Desc { .. });
            let w3_forced_raw = matches!(w3, Prov::Desc { oob: Some(3), .. });
            if w0_ok && w1_hi_only && w2_from_desc && w3_forced_raw {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpTableForcedRaw),
                    detail,
                );
            }
            // Classify by highest-risk modification first.
            let w3_oob_patched = match w3 {
                Prov::Desc { patch, oob, .. } => {
                    (patch.has(PatchMask::OOB_28_29) && oob != Some(3))
                        || patch.has(PatchMask::OTHER)
                }
                Prov::Const(c) => ((c >> 28) & 3) != 3,
                _ => true,
            };
            if w3_oob_patched {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpTablePatchedOob),
                    detail,
                );
            }
            if !w2_ok {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpTablePatchedNumRecords),
                    detail,
                );
            }
            if !w0_ok {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpTablePatchedBase),
                    detail,
                );
            }
            if !w1_ok {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpTablePatchedStride),
                    detail,
                );
            }
            // Only remaining non-ok case: w3 is Const(c) with OOB_SELECT == 3.
            (
                BoundStatus::Unbounded(AccessClass::VsharpTableConstWord3Raw),
                detail,
            )
        }
        Origin::Unknown => {
            if is_root_va_pair(w0, w1).is_some() {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpUnknownFromRootVa),
                    detail,
                );
            }
            if matches!(w0, Prov::Desc { .. }) {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpUnknownFromTable),
                    detail,
                );
            }
            if let Some(src) = loaded_pair_source(w0, w1) {
                return (
                    BoundStatus::Unbounded(AccessClass::VsharpUnknownFromLoaded(src)),
                    detail,
                );
            }
            (
                BoundStatus::Unbounded(AccessClass::VsharpUnknownOther),
                detail,
            )
        }
    }
}

fn access_kind(i: &Instruction) -> Option<AccessKind> {
    let n = i.name;
    match i.enc {
        Encoding::Smem if n.starts_with("s_load") => Some(AccessKind::SmemLoad),
        Encoding::Smem if n.starts_with("s_buffer_load") => Some(AccessKind::SmemBufferLoad),
        Encoding::Mubuf | Encoding::Mtbuf => {
            if n.contains("_gl") {
                None
            } else if n.contains("atomic") {
                Some(AccessKind::BufferAtomic)
            } else if n.contains("store") {
                Some(AccessKind::BufferStore)
            } else {
                Some(AccessKind::BufferLoad)
            }
        }
        Encoding::Flat => {
            if matches!(
                i.extra,
                Extra::Flat {
                    seg: FlatSeg::Scratch,
                    ..
                }
            ) {
                return None;
            }
            if n.contains("atomic") {
                Some(AccessKind::FlatAtomic)
            } else if n.contains("store") {
                Some(AccessKind::FlatStore)
            } else if n.contains("load") {
                Some(AccessKind::FlatLoad)
            } else {
                None
            }
        }
        _ => None,
    }
}

/// Enumerates and classifies every reachable device-memory access in `fe`.
pub fn unbounded_accesses(fe: &Frontend) -> AccessReport {
    let fetch_map: BTreeMap<usize, (u8, Option<i32>)> = fe
        .resources
        .fetches
        .iter()
        .map(|f| (f.inst, (f.user_sgpr, f.byte_offset)))
        .collect();
    let fetches: HashSet<usize> = fetch_map.keys().copied().collect();
    let uses_map: BTreeMap<usize, Origin> = fe
        .resources
        .uses
        .iter()
        .filter(|u| u.role == Role::Resource)
        .map(|u| (u.inst, u.origin.clone()))
        .collect();

    let mut entry = State {
        s: [Prov::Undef; NSREG],
        v: BTreeMap::new(),
        lanes: BTreeMap::new(),
    };
    let ucount = (fe.accc.hw.rsrc2.user_sgpr as usize).min(NSREG);
    for (u, slot) in entry.s.iter_mut().enumerate().take(ucount) {
        *slot = Prov::User(u as u8);
    }
    for slot in entry
        .s
        .iter_mut()
        .take((ucount + 6).min(NSREG))
        .skip(ucount)
    {
        *slot = Prov::Unknown;
    }
    entry.s[106] = Prov::Unknown;
    entry.s[107] = Prov::Unknown;

    let n = fe.cfg.blocks.len();
    let mut ins: Vec<Option<State>> = vec![None; n];
    if n > 0 {
        ins[0] = Some(entry);
    }
    let order = fe.cfg.rpo();
    let mut changed = true;
    while changed {
        changed = false;
        for &b in &order {
            let Some(mut st) = ins[b].clone() else {
                continue;
            };
            let blk = &fe.cfg.blocks[b];
            for k in blk.first..=blk.last {
                transfer(&mut st, fe, &fe.insts[k], k, &fetch_map, &uses_map);
            }
            for &(succ, _) in &fe.cfg.blocks[b].succs {
                let next = match &ins[succ] {
                    None => st.clone(),
                    Some(old) => old.join(&st),
                };
                if ins[succ].as_ref() != Some(&next) {
                    ins[succ] = Some(next);
                    changed = true;
                }
            }
        }
    }

    let has_bvh = fe.insts.iter().any(|i| i.name.contains("bvh"));
    let mut accesses = Vec::new();
    for &b in &order {
        let Some(mut st) = ins[b].clone() else {
            continue;
        };
        let blk = &fe.cfg.blocks[b];
        for k in blk.first..=blk.last {
            let i = &fe.insts[k];
            if let Some(kind) = access_kind(i) {
                let (status, detail) = match kind {
                    AccessKind::SmemLoad => classify_smem_load(fe, k, i, &st, &fetches, has_bvh),
                    AccessKind::FlatLoad | AccessKind::FlatStore | AccessKind::FlatAtomic => {
                        classify_flat(fe, k, i, kind, &st, &fetches, has_bvh)
                    }
                    AccessKind::SmemBufferLoad
                    | AccessKind::BufferLoad
                    | AccessKind::BufferStore
                    | AccessKind::BufferAtomic => classify_buffer(fe, k, i, kind, &st, &uses_map),
                };
                accesses.push(DeviceAccess {
                    inst: k,
                    offset: i.offset,
                    op: i.name,
                    kind,
                    status,
                    mirrored_buffer_base: kind.is_buffer() && mirrored_buffer_base(i, &st),
                    detail,
                });
            }
            transfer(&mut st, fe, i, k, &fetch_map, &uses_map);
        }
    }
    accesses.sort_by_key(|a| a.inst);
    AccessReport { accesses }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::accc::tests::build_fspx;
    use crate::translator::frontend_from_accc;

    #[test]
    fn classifies_table_fetch_root_cbv2_and_patched_oob() {
        // Same synthetic sequence as resources::tests::table_and_root_cbv_patterns_resolve:
        //   s_mov_b64 s[8:9], s[6:7] ; s_mov_b32 s10, -1 ; s_mov_b32 s11, 0x31016fac
        //   s_buffer_load_dwordx2 s[8:9], s[8:11], 0x60       -> VsharpRootCbv2 (2-dword 0x102)
        //   s_mov_b32 s8, s4 ; s_mov_b32 s9, 0
        //   s_load_dwordx4 s[8:11], s[8:9], 0x160             -> Bounded(TableWindowFetch)
        //   s_and_b32 s11, s11, 0xcfffffff                    -> patches OOB_SELECT bits 28..29!
        //   buffer_store_dwordx4 v[0:3], v7, s[8:11], 0 offen -> VsharpTablePatchedOob
        //   s_endpgm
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
        let blob = build_fspx(&[1; 16], &words, true);
        let accc = Accc::parse(&blob).unwrap();
        let fe = frontend_from_accc(accc).unwrap();
        let rep = unbounded_accesses(&fe);
        assert_eq!(rep.accesses.len(), 3);
        assert!(!rep.accesses[0].mirrored_buffer_base);
        assert!(rep.accesses[2].mirrored_buffer_base);
        assert_eq!(
            rep.accesses[0].status,
            BoundStatus::Unbounded(AccessClass::VsharpRootUnbound)
        );
        assert_eq!(
            rep.accesses[1].status,
            BoundStatus::Bounded(BoundReason::TableWindowFetch)
        );
        assert_eq!(
            rep.accesses[2].status,
            BoundStatus::Unbounded(AccessClass::VsharpTablePatchedOob)
        );
    }
}
