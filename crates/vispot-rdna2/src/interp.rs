//! CPU reference interpreter for the RDNA2 subset used by the corpus.
//!
//! Written directly from the ISA semantics, independently of the SPIR-V
//! emitter, so GPU(SPIR-V) vs CPU(RDNA2) differential tests catch lowering
//! bugs. Waves are modelled exactly (32 or 64 lanes, 64-bit EXEC/VCC); the
//! waves of a workgroup run round-robin and synchronise at `s_barrier`.
//! Memory follows the binding contract in [`crate::abi`].

use crate::abi::SamplerDesc;
use crate::accc::BindingClass;
use crate::isa::{Dpp, Encoding, Extra, Instruction, Operand, SpecialSrc, SrcMods, sreg};
use crate::resources::{Origin, ResourceUse, Role};
use crate::translator::Frontend;
use std::collections::{BTreeMap, HashMap, HashSet};
use std::fmt;

/// Flat device address space made of byte buffers.
#[derive(Debug, Clone, Default)]
pub struct Memory {
    pub regions: Vec<(u64, Vec<u8>)>,
}

impl Memory {
    fn find(&self, a: u64, len: u64) -> Option<(usize, usize)> {
        self.regions.iter().enumerate().find_map(|(k, (b, d))| {
            (a >= *b && a + len <= *b + d.len() as u64).then_some((k, (a - b) as usize))
        })
    }

    pub fn read32(&self, a: u64) -> Result<u32, InterpError> {
        let (k, o) = self.find(a, 4).ok_or(InterpError::BadAddress(a))?;
        Ok(u32::from_le_bytes(
            self.regions[k].1[o..o + 4].try_into().unwrap(),
        ))
    }

    pub fn write32(&mut self, a: u64, v: u32) -> Result<(), InterpError> {
        let (k, o) = self.find(a, 4).ok_or(InterpError::BadAddress(a))?;
        self.regions[k].1[o..o + 4].copy_from_slice(&v.to_le_bytes());
        Ok(())
    }
}

/// A 2D image: float RGBA texels or R32_UINT texels.
#[derive(Debug, Clone, PartialEq)]
pub struct Image {
    pub width: u32,
    pub height: u32,
    pub float: Vec<[f32; 4]>,
    pub uint: Vec<u32>,
}

#[derive(Debug, Clone, Default)]
pub struct Images {
    /// Bindless slot index -> image.
    pub by_slot: HashMap<u32, Image>,
}

#[derive(Debug, Clone)]
pub struct Dispatch {
    pub user_sgprs: [u32; 16],
    /// Backing byte size of 2-dword root descriptors (`abi::PC_ROOT_SIZES`),
    /// indexed by `user_sgpr / 2` (`0` or `u32::MAX` = unknown/unbounded).
    pub root_sizes: [u32; crate::abi::ROOT_SIZE_SLOTS],
    pub table_window: u64,
    /// `abi::PC_TABLE_BYTES`: the table window's byte size (0 = unbounded).
    /// Descriptor fetches that end past it read 0, as on the GPU.
    pub table_bytes: u32,
    /// `abi::PC_SAMPLER_WINDOW` / `abi::PC_SAMPLER_BYTES`: the sampler-heap
    /// mirror and its size (compute ABI 4). Every fetch must fit the window.
    pub sampler_window: u64,
    pub sampler_bytes: u32,
    /// The host's samplers, indexed by an S# dword 0 fetched from the sampler
    /// window (set 2 `sampler[]` on the GPU).
    pub sampler_heap: Vec<SamplerDesc>,
    pub groups: [u32; 3],
    /// Per-workgroup instruction budget (all waves).
    pub budget: u64,
    /// Flush fp32 denormals (must match the emitted `DenormFlushToZero`).
    pub ftz32: bool,
}

/// Execution statistics.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Stats {
    /// Executed wave-instructions.
    pub executed: u64,
    /// Distinct static instructions executed at least once.
    pub covered: usize,
    pub total: usize,
}

thread_local! {
    static FTZ32: std::cell::Cell<bool> = const { std::cell::Cell::new(true) };
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum InterpError {
    BadAddress(u64),
    Unsupported { offset: u32, what: String },
    Budget,
    Deadlock,
    MissingImage(u32),
}

impl fmt::Display for InterpError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{self:?}")
    }
}

impl std::error::Error for InterpError {}

type R<T> = Result<T, InterpError>;

fn unsup<T>(i: &Instruction, w: &str) -> R<T> {
    Err(InterpError::Unsupported {
        offset: i.offset,
        what: format!("{w}: {}", i.to_llvm()),
    })
}

#[inline]
fn ftz(x: f32) -> f32 {
    if x.is_subnormal() && FTZ32.with(|f| f.get()) {
        0.0f32.copysign(x)
    } else {
        x
    }
}

fn fmod(x: f32, m: SrcMods) -> f32 {
    let mut x = x;
    if m.abs {
        x = x.abs();
    }
    if m.neg {
        x = -x;
    }
    x
}

fn bfe(a: u32, off: u32, w: u32, signed: bool) -> u32 {
    let x = (((a as u64) >> off) & ((1u64 << w.min(63)) - 1)) as u32;
    if !signed {
        return x;
    }
    if w == 0 {
        return 0;
    }
    let w = w.min(32);
    (((x << (32 - w)) as i32) >> (32 - w)) as u32
}

fn sext_sel(x: u32, sel: u8, sext: bool) -> u32 {
    let (off, bits) = match sel {
        0..=3 => (8 * sel as u32, 8),
        4 | 5 => (16 * (sel as u32 - 4), 16),
        _ => return x,
    };
    bfe(x, off, bits, sext)
}

struct Wave {
    s: [u32; 128],
    scc: bool,
    v: Vec<[u32; 64]>,
    pc: usize,
    done: bool,
    at_barrier: bool,
}

struct Ctx<'a> {
    fe: &'a Frontend<'a>,
    ws: usize,
    mem: &'a mut Memory,
    imgs: &'a mut Images,
    lds: Vec<u32>,
    by_offset: HashMap<u32, usize>,
    uses: HashMap<usize, Vec<ResourceUse>>,
    window_fetch: HashSet<usize>,
    /// `s_load` sites the emitter reads from the sampler window.
    sampler_fetch: HashSet<usize>,
    d: &'a Dispatch,
    hit: Vec<bool>,
    gfx: Option<GfxCtx>,
    /// User SGPRs as the host loaded them (root-descriptor sizes, ABI 8).
    user: Vec<u32>,
}

/// Graphics-stage inputs/outputs of one CPU wave.
struct GfxCtx {
    attrs: HashMap<u8, Vec<[u32; 4]>>,
    vertex_inputs: Vec<Vec<[u32; 4]>>,
    exports: BTreeMap<u8, Vec<[Option<u32>; 4]>>,
    discarded: Vec<bool>,
    lanes: usize,
}

/// One graphics wave for [`run_graphics_wave`] (the CPU reference of the
/// Vulkan graphics test).
#[derive(Debug, Clone, Default)]
pub struct GfxWave {
    /// Stage user SGPRs (`s0..`).
    pub user_sgprs: Vec<u32>,
    /// Lanes present (EXEC at entry).
    pub lanes: usize,
    /// Initial VGPR values: (register, per-lane values).
    pub vgprs: Vec<(u32, Vec<u32>)>,
    /// PS: attribute slot -> per-lane interpolated value (u32 bits, xyzw).
    pub attrs: HashMap<u8, Vec<[u32; 4]>>,
    /// VS: per FSSM fetch record (in order) -> per-lane attribute value.
    pub vertex_inputs: Vec<Vec<[u32; 4]>>,
    pub table_window: u64,
    pub budget: u64,
    pub ftz32: bool,
}

/// Exports of a graphics wave: target -> per-lane components (None = not written).
#[derive(Debug, Clone, Default)]
pub struct GfxOut {
    pub exports: BTreeMap<u8, Vec<[Option<u32>; 4]>>,
    /// PS lanes discarded at the final export.
    pub discarded: Vec<bool>,
    pub executed: u64,
}

/// Runs one VS or PS wave of a graphics front end on the CPU.
pub fn run_graphics_wave(
    fe: &Frontend,
    mem: &mut Memory,
    imgs: &mut Images,
    g: &GfxWave,
) -> R<GfxOut> {
    with_code(fe, mem, |mem| run_graphics_wave_inner(fe, mem, imgs, g))
}

/// Maps the program's code image at [`crate::abi::CODE_VA_BASE`] (what
/// `s_getpc_b64` reports) for the duration of `f`, so code-relative loads
/// read the program's own bytes.
fn with_code<T>(fe: &Frontend, mem: &mut Memory, f: impl FnOnce(&mut Memory) -> T) -> T {
    let mapped = fe.insts.iter().any(|i| i.name == "s_getpc_b64");
    if mapped {
        mem.regions
            .push((crate::abi::CODE_VA_BASE, fe.accc.code_section.to_vec()));
    }
    let r = f(mem);
    if mapped {
        mem.regions.pop();
    }
    r
}

/// `s_load` sites the emitter reads from the sampler window (compute ABI 4):
/// a descriptor fetch whose base user SGPR is a sampler table or the bindless
/// sampler heap (`spirv.rs` `sampler_fetch`). Graphics stages use the tagged
/// hybrid base instead, which is not modelled here yet.
fn sampler_fetch_sites(fe: &Frontend) -> R<HashSet<usize>> {
    if fe.graphics.is_some() {
        return Ok(HashSet::new());
    }
    let tables = fe
        .resources
        .sampler_tables()
        .map_err(|sgpr| InterpError::Unsupported {
            offset: 0,
            what: format!("user SGPR s{sgpr} used as both sampler and resource table"),
        })?;
    Ok(fe
        .resources
        .fetches
        .iter()
        .filter(|f| tables.contains(&f.user_sgpr))
        .map(|f| f.inst)
        .collect())
}

fn run_graphics_wave_inner(
    fe: &Frontend,
    mem: &mut Memory,
    imgs: &mut Images,
    g: &GfxWave,
) -> R<GfxOut> {
    FTZ32.with(|f| f.set(g.ftz32));
    let ws = fe.accc.hw.wave_size() as usize;
    let mut uses: HashMap<usize, Vec<ResourceUse>> = HashMap::new();
    for u in &fe.resources.uses {
        uses.entry(u.inst).or_default().push(u.clone());
    }
    // Graphics stages use the tagged hybrid base, which is not modelled yet:
    // no sampler-window fetches, and the table window stays unbounded.
    let d = Dispatch {
        user_sgprs: [0; 16],
        root_sizes: [0; crate::abi::ROOT_SIZE_SLOTS],
        table_window: g.table_window,
        table_bytes: 0,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: vec![],
        groups: [1, 1, 1],
        budget: g.budget,
        ftz32: g.ftz32,
    };
    let mut ctx = Ctx {
        fe,
        ws,
        mem,
        imgs,
        lds: vec![],
        by_offset: fe
            .insts
            .iter()
            .enumerate()
            .map(|(k, i)| (i.offset, k))
            .collect(),
        uses,
        window_fetch: fe.resources.fetches.iter().map(|f| f.inst).collect(),
        sampler_fetch: HashSet::new(),
        d: &d,
        hit: vec![false; fe.insts.len()],
        user: g.user_sgprs.clone(),
        gfx: Some(GfxCtx {
            attrs: g.attrs.clone(),
            vertex_inputs: g.vertex_inputs.clone(),
            exports: BTreeMap::new(),
            discarded: vec![false; g.lanes],
            lanes: g.lanes,
        }),
    };
    let nv = fe
        .insts
        .iter()
        .flat_map(|i| i.dst.iter().chain(i.src.iter()))
        .filter_map(|o| {
            if let Operand::Vreg { idx, count } = *o {
                Some(idx as usize + count as usize)
            } else {
                None
            }
        })
        .chain(g.vgprs.iter().map(|v| v.0 as usize + 1))
        .chain(fe.graphics.iter().flat_map(|gi| {
            gi.vs
                .iter()
                .flat_map(|v| v.fetch.iter().map(|f| (f.vgpr + f.ncomp) as usize))
        }))
        .max()
        .unwrap_or(1)
        .max(4);
    let mut s = [0u32; 128];
    for (k, v) in g.user_sgprs.iter().enumerate() {
        s[k] = *v;
    }
    let lanes = g.lanes.min(ws);
    let m = if lanes >= 64 {
        u64::MAX
    } else {
        (1u64 << lanes) - 1
    };
    s[sreg::EXEC_LO as usize] = m as u32;
    if ws == 64 {
        s[sreg::EXEC_HI as usize] = (m >> 32) as u32;
    }
    let mut v = vec![[0u32; 64]; nv];
    for (r, vals) in &g.vgprs {
        for (l, x) in vals.iter().enumerate().take(64) {
            v[*r as usize][l] = *x;
        }
    }
    let mut w = Wave {
        s,
        scc: false,
        v,
        pc: 0,
        done: false,
        at_barrier: false,
    };
    let mut executed = 0u64;
    while !w.done {
        ctx.step(&mut w)?;
        executed += 1;
        if executed > g.budget {
            return Err(InterpError::Budget);
        }
    }
    let gx = ctx.gfx.take().unwrap();
    Ok(GfxOut {
        exports: gx.exports,
        discarded: gx.discarded,
        executed,
    })
}

/// Runs a dispatch on the CPU. Returns the number of executed wave-instructions.
pub fn run(fe: &Frontend, mem: &mut Memory, imgs: &mut Images, d: &Dispatch) -> R<Stats> {
    with_code(fe, mem, |mem| run_inner(fe, mem, imgs, d))
}

fn run_inner(fe: &Frontend, mem: &mut Memory, imgs: &mut Images, d: &Dispatch) -> R<Stats> {
    FTZ32.with(|f| f.set(d.ftz32));
    let hw = &fe.accc.hw;
    let ws = hw.wave_size() as usize;
    let dims = [
        hw.threads[0].max(1) as usize,
        hw.threads[1].max(1) as usize,
        hw.threads[2].max(1) as usize,
    ];
    let group_threads = dims[0] * dims[1] * dims[2];
    if group_threads == 0 || group_threads > 1024 {
        return Err(InterpError::Unsupported {
            offset: 0,
            what: "thread layout".into(),
        });
    }
    let mut uses: HashMap<usize, Vec<ResourceUse>> = HashMap::new();
    for u in &fe.resources.uses {
        uses.entry(u.inst).or_default().push(u.clone());
    }
    let mut ctx = Ctx {
        fe,
        ws,
        mem,
        imgs,
        lds: vec![0; (hw.rsrc2.lds_bytes() / 4) as usize],
        by_offset: fe
            .insts
            .iter()
            .enumerate()
            .map(|(k, i)| (i.offset, k))
            .collect(),
        uses,
        window_fetch: fe.resources.fetches.iter().map(|f| f.inst).collect(),
        sampler_fetch: sampler_fetch_sites(fe)?,
        d,
        hit: vec![false; fe.insts.len()],
        gfx: None,
        user: d.user_sgprs.to_vec(),
    };
    let nv = fe
        .insts
        .iter()
        .flat_map(|i| i.dst.iter().chain(i.src.iter()))
        .filter_map(|o| {
            if let Operand::Vreg { idx, count } = *o {
                Some(idx as usize + count as usize)
            } else {
                None
            }
        })
        .max()
        .unwrap_or(1)
        .max(hw.rsrc2.tidig_comp_cnt as usize + 1);
    let mut executed = 0u64;
    let nwaves = group_threads.div_ceil(ws);
    for gz in 0..d.groups[2] {
        for gy in 0..d.groups[1] {
            for gx in 0..d.groups[0] {
                ctx.lds.iter_mut().for_each(|x| *x = 0);
                let mut waves: Vec<Wave> = (0..nwaves)
                    .map(|w| {
                        let mut s = [0u32; 128];
                        for (k, v) in s.iter_mut().enumerate().take(hw.rsrc2.user_sgpr as usize) {
                            *v = d.user_sgprs[k];
                        }
                        for (axis, sg) in hw.rsrc2.system_sgprs().tgid.iter().enumerate() {
                            if let Some(sg) = sg {
                                s[*sg as usize] = [gx, gy, gz][axis];
                            }
                        }
                        let active_lanes = (group_threads - w * ws).min(ws);
                        let mask = if active_lanes >= 64 {
                            u64::MAX
                        } else {
                            (1u64 << active_lanes) - 1
                        };
                        s[sreg::EXEC_LO as usize] = mask as u32;
                        if ws == 64 {
                            s[sreg::EXEC_HI as usize] = (mask >> 32) as u32;
                        }
                        let mut v = vec![[0u32; 64]; nv];
                        for l in 0..ws {
                            let tid = (w * ws + l) as u32;
                            if hw.rsrc2.tidig_comp_cnt == 0 && dims[1] * dims[2] == 1 {
                                v[0][l] = tid;
                            } else {
                                let (cx, cy) = (dims[0] as u32, dims[1] as u32);
                                v[0][l] = tid % cx;
                                let row = tid / cx;
                                if hw.rsrc2.tidig_comp_cnt >= 1 {
                                    v[1][l] = row % cy;
                                }
                                if hw.rsrc2.tidig_comp_cnt >= 2 {
                                    v[2][l] = row / cy;
                                }
                            }
                        }
                        Wave {
                            s,
                            scc: false,
                            v,
                            pc: 0,
                            done: false,
                            at_barrier: false,
                        }
                    })
                    .collect();
                let mut group_exec = 0u64;
                loop {
                    let mut progressed = false;
                    for w in waves.iter_mut() {
                        while !w.done && !w.at_barrier {
                            ctx.step(w)?;
                            group_exec += 1;
                            progressed = true;
                            if group_exec > d.budget {
                                return Err(InterpError::Budget);
                            }
                        }
                    }
                    if waves.iter().all(|w| w.done) {
                        break;
                    }
                    if waves.iter().filter(|w| !w.done).all(|w| w.at_barrier) {
                        waves.iter_mut().for_each(|w| w.at_barrier = false);
                        continue;
                    }
                    if !progressed {
                        return Err(InterpError::Deadlock);
                    }
                }
                executed += group_exec;
            }
        }
    }
    Ok(Stats {
        executed,
        covered: ctx.hit.iter().filter(|h| **h).count(),
        total: fe.insts.len(),
    })
}

impl Ctx<'_> {
    fn exec(&self, w: &Wave) -> u64 {
        w.s[126] as u64
            | if self.ws == 64 {
                (w.s[127] as u64) << 32
            } else {
                0
            }
    }

    fn set_exec(&self, w: &mut Wave, m: u64) {
        w.s[126] = m as u32;
        if self.ws == 64 {
            w.s[127] = (m >> 32) as u32;
        }
    }

    fn mask_of(&self, w: &Wave, o: &Operand) -> u64 {
        match *o {
            Operand::Sreg { idx, .. } => {
                w.s[idx as usize] as u64
                    | if self.ws == 64 {
                        (w.s[idx as usize + 1] as u64) << 32
                    } else {
                        0
                    }
            }
            _ => self.cval(w, o, 0, 0, false) as u64,
        }
    }

    fn set_mask(&self, w: &mut Wave, o: &Operand, m: u64) {
        if let Operand::Sreg { idx, .. } = *o {
            w.s[idx as usize] = m as u32;
            if self.ws == 64 {
                w.s[idx as usize + 1] = (m >> 32) as u32;
            }
        }
    }

    fn rd_s(&self, w: &Wave, idx: u8) -> u32 {
        if idx == sreg::NULL {
            0
        } else {
            w.s[idx as usize]
        }
    }

    fn wr_s(&self, w: &mut Wave, idx: u8, v: u32) {
        if idx != sreg::NULL {
            w.s[idx as usize] = v;
        }
    }

    /// Dword `k` of operand `o` for lane `l` (no modifiers).
    fn cval(&self, w: &Wave, o: &Operand, k: u8, l: usize, f16: bool) -> u32 {
        match *o {
            Operand::Sreg { idx, .. } => self.rd_s(w, idx.wrapping_add(k)),
            Operand::Vreg { idx, .. } => w.v[idx as usize + k as usize][l],
            Operand::Int(v) => {
                let x = v as i64 as u64;
                if k == 0 { x as u32 } else { (x >> 32) as u32 }
            }
            Operand::Float(f) => {
                if k != 0 {
                    0
                } else if f16 {
                    f32_to_f16(f.value() as f32) as u32
                } else {
                    f.f32_bits()
                }
            }
            Operand::Literal(v) => {
                if k == 0 {
                    v
                } else {
                    0
                }
            }
            Operand::Special(SpecialSrc::Scc) => w.scc as u32,
            Operand::Special(SpecialSrc::Execz) => (self.exec(w) == 0) as u32,
            Operand::Special(SpecialSrc::Vccz) => {
                (self.mask_of(w, &Operand::Sreg { idx: 106, count: 2 }) == 0) as u32
            }
            _ => 0,
        }
    }

    fn step(&mut self, w: &mut Wave) -> R<()> {
        let fe = self.fe;
        let i = &fe.insts[w.pc];
        let k = w.pc;
        self.hit[k] = true;
        let mut next = w.pc + 1;
        match i.enc {
            Encoding::Sopp => {
                let simm = if let Extra::Simm16(v) = i.extra { v } else { 0 };
                let target =
                    || self.by_offset[&((i.offset as i64 + 4 + 4 * simm as i16 as i64) as u32)];
                match i.name {
                    "s_endpgm" | "s_endpgm_saved" | "s_endpgm_ordered_ps_done" => w.done = true,
                    "s_barrier" => w.at_barrier = true,
                    "s_branch" => next = target(),
                    "s_cbranch_scc0" if !w.scc => next = target(),
                    "s_cbranch_scc1" if w.scc => next = target(),
                    "s_cbranch_execz" if self.exec(w) == 0 => next = target(),
                    "s_cbranch_execnz" if self.exec(w) != 0 => next = target(),
                    "s_cbranch_vccz"
                        if self.mask_of(w, &Operand::Sreg { idx: 106, count: 2 }) == 0 =>
                    {
                        next = target()
                    }
                    "s_cbranch_vccnz"
                        if self.mask_of(w, &Operand::Sreg { idx: 106, count: 2 }) != 0 =>
                    {
                        next = target()
                    }
                    n if n.starts_with("s_cbranch") => {}
                    "s_waitcnt" | "s_waitcnt_depctr" | "s_nop" | "s_clause" | "s_inst_prefetch"
                    | "s_code_end" | "s_sleep" | "s_setprio" | "s_icache_inv" => {}
                    _ => return unsup(i, "SOPP"),
                }
            }
            Encoding::Sop1 if i.name == "s_setpc_b64" => {
                // Jump to a code address (s_getpc_b64-derived).
                let Operand::Sreg { idx, .. } = i.src[0] else {
                    return unsup(i, "s_setpc_b64");
                };
                let a = w.s[idx as usize] as u64 | (w.s[idx as usize + 1] as u64) << 32;
                let off = a
                    .checked_sub(crate::abi::CODE_VA_BASE + fe.accc.program_start as u64)
                    .and_then(|o| u32::try_from(o).ok());
                match off.and_then(|o| self.by_offset.get(&o)) {
                    Some(&t) => next = t,
                    None => return unsup(i, "s_setpc_b64 target"),
                }
            }
            Encoding::Sop1 | Encoding::Sop2 | Encoding::Sopc | Encoding::Sopk => self.salu(w, i)?,
            Encoding::Smem => self.smem(w, i, k)?,
            Encoding::Ds => self.ds(w, i)?,
            Encoding::Mubuf | Encoding::Mtbuf => self.mubuf(w, i, k)?,
            Encoding::Mimg => self.mimg(w, i, k)?,
            Encoding::Vop3 if i.name.starts_with("v_interp") => self.vintrp(w, i)?,
            Encoding::Vop1 | Encoding::Vop2 | Encoding::Vopc | Encoding::Vop3 | Encoding::Vop3p => {
                self.valu(w, i)?
            }
            Encoding::Vintrp => self.vintrp(w, i)?,
            Encoding::Exp => self.export(w, i)?,
            Encoding::Flat => self.flat(w, i, k)?,
        }
        w.pc = next;
        if w.pc >= fe.insts.len() {
            w.done = true;
        }
        Ok(())
    }

    fn vintrp(&mut self, w: &mut Wave, i: &Instruction) -> R<()> {
        let Extra::Vintrp { attr, chan, high } = i.extra else {
            return unsup(i, "interp");
        };
        let Some(Operand::Vreg { idx, .. }) = i.dst.first().copied() else {
            return unsup(i, "interp dst");
        };
        let Some(vals) = self.gfx.as_ref().and_then(|g| g.attrs.get(&attr)).cloned() else {
            return unsup(i, "interp attribute without input");
        };
        for l in 0..self.ws {
            if !self.active(w, l) {
                continue;
            }
            let x = vals.get(l).map_or(0, |a| a[chan as usize]);
            let r = match i.name {
                "v_interp_p2_f16" => {
                    let h = f32_to_f16(f32::from_bits(x)) as u32;
                    let old = w.v[idx as usize][l];
                    if high {
                        (old & 0xffff) | h << 16
                    } else {
                        (old & 0xffff_0000) | h
                    }
                }
                _ => x,
            };
            w.v[idx as usize][l] = r;
        }
        Ok(())
    }

    fn export(&mut self, w: &mut Wave, i: &Instruction) -> R<()> {
        let Extra::Exp {
            target,
            en,
            compr,
            done,
            vm,
        } = i.extra
        else {
            return unsup(i, "exp");
        };
        let ws = self.ws;
        let act: Vec<bool> = (0..ws).map(|l| self.active(w, l)).collect();
        let mut vals = vec![[None; 4]; ws];
        for (l, out) in vals.iter_mut().enumerate() {
            if !act[l] {
                continue;
            }
            for (c, o) in out.iter_mut().enumerate() {
                if en >> c & 1 == 0 {
                    continue;
                }
                *o = if compr {
                    let Operand::Vreg { idx, .. } = i.src[2 * (c / 2)] else {
                        continue;
                    };
                    let r = w.v[idx as usize][l];
                    Some(f16_to_f32((r >> (16 * (c % 2))) as u16).to_bits())
                } else {
                    let Operand::Vreg { idx, .. } = i.src[c] else {
                        continue;
                    };
                    Some(w.v[idx as usize][l])
                };
            }
        }
        let g = self.gfx.as_mut().ok_or_else(|| InterpError::Unsupported {
            offset: i.offset,
            what: "export outside a graphics wave".into(),
        })?;
        let e = g
            .exports
            .entry(target)
            .or_insert_with(|| vec![[None; 4]; ws]);
        for (l, v) in vals.into_iter().enumerate() {
            for c in 0..4 {
                if v[c].is_some() {
                    e[l][c] = v[c];
                }
            }
        }
        if done && vm && target <= 9 {
            for l in 0..g.lanes {
                g.discarded[l] = !act[l];
            }
        }
        Ok(())
    }

    // ------------------------------------------------------------------ SALU
    fn salu(&mut self, w: &mut Wave, i: &Instruction) -> R<()> {
        let n = i.name;
        if n == crate::translator::VERTEX_FETCH {
            let recs = self
                .fe
                .graphics
                .as_ref()
                .and_then(|g| g.vs.clone())
                .unwrap_or_default()
                .fetch;
            let inputs = self
                .gfx
                .as_ref()
                .map(|g| g.vertex_inputs.clone())
                .unwrap_or_default();
            for (r, vals) in recs.iter().zip(inputs.iter()) {
                for c in 0..r.ncomp as usize {
                    let ws = self.ws;
                    for (l, x) in w.v[r.vgpr as usize + c].iter_mut().enumerate().take(ws) {
                        *x = vals.get(l).map_or(0, |a| a[c]);
                    }
                }
            }
            return Ok(());
        }
        if n == "s_setreg_imm32_b32" || n == "s_setreg_b32" {
            return Ok(());
        }
        if n == "s_wqm_b32" || n == "s_wqm_b64" {
            let wqm = |x: u32| {
                let t = (x | x >> 1 | x >> 2 | x >> 3) & 0x1111_1111;
                t * 0xf
            };
            let k = if n == "s_wqm_b64" { 2 } else { 1 };
            let vals: Vec<u32> = (0..k)
                .map(|d| wqm(self.cval(w, &i.src[0], d, 0, false)))
                .collect();
            let Operand::Sreg { idx, .. } = i.dst[0] else {
                return unsup(i, "s_wqm dst");
            };
            for (d, v) in vals.iter().enumerate() {
                self.wr_s(w, idx + d as u8, *v);
            }
            w.scc = vals.iter().any(|v| *v != 0);
            return Ok(());
        }
        let sv = |c: &Self, w: &Wave, k: usize, d: u8| c.cval(w, &i.src[k], d, 0, false);
        let sdst = |i: &Instruction| {
            if let Some(Operand::Sreg { idx, .. }) = i.dst.first() {
                Some(*idx)
            } else {
                None
            }
        };
        let wr64 = |c: &Self, w: &mut Wave, r: u64| {
            let d = sdst(i).unwrap();
            c.wr_s(w, d, r as u32);
            c.wr_s(w, d + 1, (r >> 32) as u32);
        };
        match n {
            "s_getpc_b64" => {
                let pc = crate::abi::CODE_VA_BASE
                    + self.fe.accc.program_start as u64
                    + i.offset as u64
                    + 4;
                wr64(self, w, pc);
                return Ok(());
            }
            "s_bfm_b64" => {
                let (a, b) = (sv(self, w, 0, 0) & 63, sv(self, w, 1, 0) & 63);
                wr64(self, w, (1u64 << a).wrapping_sub(1) << b);
                return Ok(());
            }
            "s_bitreplicate_b64_b32" => {
                let a = sv(self, w, 0, 0);
                let r = (0..32).fold(0u64, |r, k| r | ((a as u64 >> k & 1) * 3) << (2 * k));
                wr64(self, w, r);
                return Ok(());
            }
            "s_flbit_i32_b64" | "s_flbit_i32_i64" => {
                let x = sv(self, w, 0, 0) as u64 | (sv(self, w, 0, 1) as u64) << 32;
                let x = if n == "s_flbit_i32_i64" && (x as i64) < 0 {
                    !x
                } else {
                    x
                };
                let r = if x == 0 { u32::MAX } else { x.leading_zeros() };
                let d = sdst(i).unwrap();
                self.wr_s(w, d, r);
                return Ok(());
            }
            _ => {}
        }
        if n.ends_with("_b64")
            && matches!(
                n,
                "s_mov_b64"
                    | "s_and_b64"
                    | "s_or_b64"
                    | "s_xor_b64"
                    | "s_andn2_b64"
                    | "s_orn2_b64"
                    | "s_nor_b64"
                    | "s_nand_b64"
                    | "s_xnor_b64"
                    | "s_not_b64"
                    | "s_cselect_b64"
            )
        {
            let a = sv(self, w, 0, 0) as u64 | (sv(self, w, 0, 1) as u64) << 32;
            let b = if i.src.len() > 1 {
                sv(self, w, 1, 0) as u64 | (sv(self, w, 1, 1) as u64) << 32
            } else {
                0
            };
            let r = match n {
                "s_mov_b64" => a,
                "s_cselect_b64" => {
                    if w.scc {
                        a
                    } else {
                        b
                    }
                }
                "s_not_b64" => !a,
                "s_and_b64" => a & b,
                "s_or_b64" => a | b,
                "s_xor_b64" => a ^ b,
                "s_andn2_b64" => a & !b,
                "s_orn2_b64" => a | !b,
                "s_nor_b64" => !(a | b),
                "s_nand_b64" => !(a & b),
                _ => !(a ^ b),
            };
            if n != "s_mov_b64" && n != "s_cselect_b64" {
                w.scc = r != 0;
            }
            let d = sdst(i).unwrap();
            self.wr_s(w, d, r as u32);
            self.wr_s(w, d + 1, (r >> 32) as u32);
            return Ok(());
        }
        if n.contains("saveexec") || n.contains("wrexec") {
            let wide = n.ends_with("b64");
            let s0 = sv(self, w, 0, 0) as u64
                | if wide {
                    (sv(self, w, 0, 1) as u64) << 32
                } else {
                    0
                };
            let e = self.exec(w);
            let e = if wide { e } else { e & 0xffff_ffff };
            let new = if n.starts_with("s_and_saveexec") {
                s0 & e
            } else if n.starts_with("s_or_saveexec") {
                s0 | e
            } else if n.starts_with("s_andn2") {
                s0 & !e
            } else if n.starts_with("s_xor_saveexec") {
                s0 ^ e
            } else {
                return unsup(i, "saveexec");
            };
            let new = if wide { new } else { new & 0xffff_ffff };
            w.scc = new != 0;
            if wide {
                self.set_exec(w, new);
            } else {
                w.s[126] = new as u32;
            }
            let out = if n.contains("wrexec") { new } else { e };
            let d = sdst(i).unwrap();
            self.wr_s(w, d, out as u32);
            if wide {
                self.wr_s(w, d + 1, (out >> 32) as u32);
            }
            return Ok(());
        }
        let cmp = |cc: &str, a: u32, b: u32| -> Option<bool> {
            let (c, ty) = cc.split_once('_').unwrap_or((cc, "u32"));
            let (sa, sb) = (a as i32, b as i32);
            let s = ty.starts_with('i');
            Some(match c {
                "eq" => a == b,
                "lg" | "ne" => a != b,
                "gt" => {
                    if s {
                        sa > sb
                    } else {
                        a > b
                    }
                }
                "ge" => {
                    if s {
                        sa >= sb
                    } else {
                        a >= b
                    }
                }
                "lt" => {
                    if s {
                        sa < sb
                    } else {
                        a < b
                    }
                }
                "le" => {
                    if s {
                        sa <= sb
                    } else {
                        a <= b
                    }
                }
                _ => return None,
            })
        };
        if i.enc == Encoding::Sopc && n.starts_with("s_bitcmp") {
            // SCC = S0[S1[4:0]] (b32) / S0[S1[5:0]] (b64) == 0 / 1.
            let b = sv(self, w, 1, 0);
            let bit = if n.ends_with("_b64") {
                let x = sv(self, w, 0, 0) as u64 | (sv(self, w, 0, 1) as u64) << 32;
                (x >> (b & 63)) & 1
            } else {
                (sv(self, w, 0, 0) as u64 >> (b & 31)) & 1
            };
            w.scc = bit == n.starts_with("s_bitcmp1") as u64;
            return Ok(());
        }
        if matches!(n, "s_lshl_b64" | "s_lshr_b64" | "s_ashr_i64") {
            // 64-bit shifts by S1[5:0]; SCC = result != 0.
            let x = sv(self, w, 0, 0) as u64 | (sv(self, w, 0, 1) as u64) << 32;
            let sh = sv(self, w, 1, 0) & 63;
            let r = match n {
                "s_lshl_b64" => x << sh,
                "s_lshr_b64" => x >> sh,
                _ => ((x as i64) >> sh) as u64,
            };
            w.scc = r != 0;
            wr64(self, w, r);
            return Ok(());
        }
        if i.enc == Encoding::Sopc && n.ends_with("_u64") {
            // s_cmp_eq_u64 / s_cmp_lg_u64: both dwords.
            let a = sv(self, w, 0, 0) as u64 | (sv(self, w, 0, 1) as u64) << 32;
            let b = sv(self, w, 1, 0) as u64 | (sv(self, w, 1, 1) as u64) << 32;
            w.scc = match n {
                "s_cmp_eq_u64" => a == b,
                "s_cmp_lg_u64" => a != b,
                _ => return unsup(i, "SOPC"),
            };
            return Ok(());
        }
        if i.enc == Encoding::Sopc {
            let (a, b) = (sv(self, w, 0, 0), sv(self, w, 1, 0));
            w.scc = cmp(n.trim_start_matches("s_cmp_"), a, b)
                .ok_or(())
                .or_else(|_| unsup(i, "SOPC"))?;
            return Ok(());
        }
        if i.enc == Encoding::Sopk && (n.starts_with("s_waitcnt_") || n == "s_version") {
            // Counter waits and the version marker: no effect on results.
            return Ok(());
        }
        if i.enc == Encoding::Sopk {
            let simm = if let Extra::Simm16(v) = i.extra { v } else { 0 };
            let Some(Operand::Sreg { idx, .. }) = i.dst.first().or(i.src.first()).copied() else {
                return unsup(i, "SOPK");
            };
            let imm = simm as i16 as i32 as u32;
            let a = self.rd_s(w, idx);
            match n {
                "s_movk_i32" => self.wr_s(w, idx, imm),
                "s_cmovk_i32" => {
                    if w.scc {
                        self.wr_s(w, idx, imm)
                    }
                }
                "s_addk_i32" => {
                    let (r, o) = (a as i32).overflowing_add(imm as i32);
                    w.scc = o;
                    self.wr_s(w, idx, r as u32);
                }
                "s_mulk_i32" => self.wr_s(w, idx, a.wrapping_mul(imm)),
                _ if n.starts_with("s_cmpk_") => {
                    let cc = n.trim_start_matches("s_cmpk_");
                    let b = if cc.ends_with("u32") {
                        simm as u32
                    } else {
                        imm
                    };
                    w.scc = cmp(cc, a, b).ok_or(()).or_else(|_| unsup(i, "cmpk"))?;
                }
                _ => return unsup(i, "SOPK"),
            }
            return Ok(());
        }
        if n == "s_brev_b64" {
            let (lo, hi) = (sv(self, w, 0, 0), sv(self, w, 0, 1));
            let Some(d) = sdst(i) else {
                return unsup(i, "s_brev_b64 dst");
            };
            self.wr_s(w, d, hi.reverse_bits());
            self.wr_s(w, d + 1, lo.reverse_bits());
            return Ok(());
        }
        let a = if i.src.is_empty() {
            0
        } else {
            sv(self, w, 0, 0)
        };
        let b = if i.src.len() > 1 {
            sv(self, w, 1, 0)
        } else {
            0
        };
        let r = match n {
            "s_mov_b32" => a,
            "s_add_u32" => {
                let (r, c) = a.overflowing_add(b);
                w.scc = c;
                r
            }
            "s_sub_u32" => {
                let (r, c) = a.overflowing_sub(b);
                w.scc = c;
                r
            }
            "s_add_i32" => {
                let (r, o) = (a as i32).overflowing_add(b as i32);
                w.scc = o;
                r as u32
            }
            "s_sub_i32" => {
                let (r, o) = (a as i32).overflowing_sub(b as i32);
                w.scc = o;
                r as u32
            }
            "s_addc_u32" => {
                let s = a as u64 + b as u64 + w.scc as u64;
                w.scc = s > 0xffff_ffff;
                s as u32
            }
            "s_subb_u32" => {
                let c = w.scc as u64;
                w.scc = (a as u64) < b as u64 + c;
                a.wrapping_sub(b).wrapping_sub(c as u32)
            }
            "s_mul_i32" => a.wrapping_mul(b),
            // D = {S1 half, S0 half}: ll = {S1.lo, S0.lo}, lh = {S1.hi, S0.lo},
            // hh = {S1.hi, S0.hi}.
            "s_pack_ll_b32_b16" => a & 0xffff | b << 16,
            "s_pack_lh_b32_b16" => a & 0xffff | b & 0xffff_0000,
            "s_pack_hh_b32_b16" => a >> 16 | b & 0xffff_0000,
            "s_mul_hi_u32" => ((a as u64 * b as u64) >> 32) as u32,
            "s_lshl_b32" | "s_lshr_b32" | "s_ashr_i32" => {
                let r = match n {
                    "s_lshl_b32" => a << (b & 31),
                    "s_lshr_b32" => a >> (b & 31),
                    _ => ((a as i32) >> (b & 31)) as u32,
                };
                w.scc = r != 0;
                r
            }
            "s_lshl1_add_u32" | "s_lshl2_add_u32" | "s_lshl3_add_u32" | "s_lshl4_add_u32" => {
                let sh = (n.as_bytes()[6] - b'0') as u32;
                let s = ((a as u64) << sh) + b as u64;
                w.scc = s > 0xffff_ffff;
                s as u32
            }
            "s_and_b32" | "s_or_b32" | "s_xor_b32" | "s_andn2_b32" | "s_orn2_b32" | "s_nor_b32"
            | "s_nand_b32" | "s_xnor_b32" | "s_not_b32" => {
                let r = match n {
                    "s_and_b32" => a & b,
                    "s_or_b32" => a | b,
                    "s_xor_b32" => a ^ b,
                    "s_andn2_b32" => a & !b,
                    "s_orn2_b32" => a | !b,
                    "s_nor_b32" => !(a | b),
                    "s_nand_b32" => !(a & b),
                    "s_xnor_b32" => !(a ^ b),
                    _ => !a,
                };
                w.scc = r != 0;
                r
            }
            "s_brev_b32" => a.reverse_bits(),
            "s_sext_i32_i8" => a as u8 as i8 as i32 as u32,
            "s_sext_i32_i16" => a as u16 as i16 as i32 as u32,
            "s_absdiff_i32" => {
                let r = (a as i32).wrapping_sub(b as i32).wrapping_abs() as u32;
                w.scc = r != 0;
                r
            }
            "s_flbit_i32" => {
                let x = if (a as i32) < 0 { !a } else { a };
                if x == 0 { u32::MAX } else { x.leading_zeros() }
            }
            "s_ff1_i32_b32" => {
                if a == 0 {
                    u32::MAX
                } else {
                    a.trailing_zeros()
                }
            }
            "s_ff1_i32_b64" => {
                let x = a as u64 | (self.cval(w, &i.src[0], 1, 0, false) as u64) << 32;
                if x == 0 { u32::MAX } else { x.trailing_zeros() }
            }
            "s_flbit_i32_b32" => {
                if a == 0 {
                    u32::MAX
                } else {
                    a.leading_zeros()
                }
            }
            "s_bcnt1_i32_b64" => {
                let r = a.count_ones() + self.cval(w, &i.src[0], 1, 0, false).count_ones();
                w.scc = r != 0;
                r
            }
            "s_bcnt1_i32_b32" => {
                let r = a.count_ones();
                w.scc = r != 0;
                r
            }
            "s_abs_i32" => {
                let r = (a as i32).wrapping_abs() as u32;
                w.scc = r != 0;
                r
            }
            "s_bitset1_b32" | "s_bitset0_b32" => {
                let d = sdst(i).unwrap();
                let old = self.rd_s(w, d);
                if n == "s_bitset1_b32" {
                    old | 1 << (a & 31)
                } else {
                    old & !(1 << (a & 31))
                }
            }
            "s_bfe_u32" | "s_bfe_i32" => {
                let r = bfe(a, b & 31, (b >> 16) & 0x7f, n == "s_bfe_i32");
                w.scc = r != 0;
                r
            }
            "s_bfm_b32" => (((1u64 << (a & 31)) - 1) as u32) << (b & 31),
            "s_min_u32" => {
                w.scc = a < b;
                a.min(b)
            }
            "s_max_u32" => {
                w.scc = a > b;
                a.max(b)
            }
            "s_min_i32" => {
                w.scc = (a as i32) < b as i32;
                (a as i32).min(b as i32) as u32
            }
            "s_max_i32" => {
                w.scc = (a as i32) > b as i32;
                (a as i32).max(b as i32) as u32
            }
            "s_cselect_b32" => {
                if w.scc {
                    a
                } else {
                    b
                }
            }
            _ => return unsup(i, "SALU"),
        };
        let d = sdst(i).ok_or(()).or_else(|_| unsup(i, "sdst"))?;
        self.wr_s(w, d, r);
        Ok(())
    }

    // ------------------------------------------------------------------ SMEM
    fn vsharp(&self, w: &Wave, base: u8) -> (u64, u32, u32, u32) {
        let (w0, w1, w2, w3) = (
            w.s[base as usize],
            w.s[base as usize + 1],
            w.s[base as usize + 2],
            w.s[base as usize + 3],
        );
        (
            w0 as u64 | ((w1 & 0xffff) as u64) << 32,
            (w1 >> 16) & 0x3fff,
            w2,
            (w3 >> 28) & 3,
        )
    }

    /// The `bytes` at `rel` bytes from the V# base of buffer access `k` lie
    /// inside its root-descriptor bound (`resources::RootBound`, abi.rs ABI
    /// 8 / ABI 9).
    fn root_ok(&self, k: usize, rel: u64, bytes: u64) -> bool {
        let Some(rb) = self.fe.resources.root_bound(k) else {
            return true;
        };
        match rb.source {
            crate::resources::RootSizeSource::UserWord => {
                match self.user.get(rb.user_sgpr as usize + 2) {
                    Some(&size) if size != u32::MAX => {
                        rel + bytes + rb.byte_offset as u64 <= size as u64
                    }
                    _ => true,
                }
            }
            crate::resources::RootSizeSource::RootSizeSlot => {
                match self.d.root_sizes.get(rb.user_sgpr as usize / 2) {
                    Some(&size) if size != 0 && size != u32::MAX => {
                        rel + bytes + rb.byte_offset as u64 <= size as u64
                    }
                    _ => true,
                }
            }
        }
    }

    fn in_range(off: u32, index: u32, stride: u32, num: u32, oob: u32) -> bool {
        match oob {
            0 => index < num && (stride == 0 || off < stride),
            1 => index < num,
            2 => true,
            _ => off < num,
        }
    }

    fn smem(&mut self, w: &mut Wave, i: &Instruction, k: usize) -> R<()> {
        let Extra::Smem { offset, .. } = i.extra else {
            return unsup(i, "SMEM");
        };
        // Cache controls and timers (s_dcache_inv, s_gl1_inv, s_memtime,
        // s_atc_probe) have no data destination or no base: unsupported.
        let Some(&Operand::Sreg { idx: dst, count }) = i.dst.first() else {
            return unsup(i, "SMEM op");
        };
        let Some(&Operand::Sreg { idx: base, .. }) = i.src.first() else {
            return unsup(i, "SMEM op");
        };
        let soff = if i.src.len() > 1 {
            self.cval(w, &i.src[1], 0, 0, false)
        } else {
            0
        };
        let off = (offset as u32).wrapping_add(soff);
        let mut vals = vec![];
        if i.name.starts_with("s_load") {
            let lo = w.s[base as usize];
            if self.sampler_fetch.contains(&k) {
                // Sampler window (compute ABI 4): the 32-bit table pointer is
                // a byte offset into the sampler-heap mirror, bounded in 64-bit
                // arithmetic to match `spirv.rs` so 32-bit wrap reads 0.
                let rel = lo as u64 + off as u64;
                let limit = self.d.sampler_bytes as u64;
                for d in 0..count as u64 {
                    let at = rel + 4 * d;
                    vals.push(if at + 4 <= limit {
                        self.mem.read32(self.d.sampler_window + at)?
                    } else {
                        0
                    });
                }
            } else if self.window_fetch.contains(&k) {
                // Table window (compute ABI 6): bounded by `PC_TABLE_BYTES`
                // (0 = unbounded), 0 past the end.
                let rel = lo as u64 + off as u64;
                let limit = self.d.table_bytes as u64;
                for d in 0..count as u64 {
                    let at = rel + 4 * d;
                    vals.push(if limit == 0 || at + 4 <= limit {
                        self.mem.read32(self.d.table_window + at)?
                    } else {
                        0
                    });
                }
            } else {
                let addr =
                    (lo as u64 | (w.s[base as usize + 1] as u64) << 32).wrapping_add(off as u64);
                for d in 0..count as u64 {
                    vals.push(self.mem.read32(addr + 4 * d)?);
                }
            }
        } else {
            let (a, stride, num, _) = self.vsharp(w, base);
            // num_records bytes, or num_records * stride with a stride (spirv.rs).
            let num = if stride != 0 {
                num.wrapping_mul(stride)
            } else {
                num
            };
            for d in 0..count as u32 {
                let o = off.wrapping_add(4 * d);
                let o64 = off as u64 + 4 * d as u64;
                vals.push(if o < num && self.root_ok(k, o64, 4) {
                    self.mem.read32(a.wrapping_add(o as u64))?
                } else {
                    0
                });
            }
        }
        for (d, v) in vals.into_iter().enumerate() {
            self.wr_s(w, dst + d as u8, v);
        }
        Ok(())
    }

    fn active(&self, w: &Wave, l: usize) -> bool {
        self.exec(w) >> l & 1 != 0
    }

    // -------------------------------------------------------------------- DS
    fn ds(&mut self, w: &mut Wave, i: &Instruction) -> R<()> {
        let Extra::Ds {
            offset0, offset1, ..
        } = i.extra
        else {
            return unsup(i, "DS");
        };
        let n = i.name;
        if n.contains("addtid") {
            // M0-based lane-addressed LDS ops: no address VGPR.
            return unsup(i, "DS addtid");
        }
        if n == "ds_swizzle_b32" {
            let off = (offset1 as u32) << 8 | offset0 as u32;
            let (Some(Operand::Vreg { idx: d, .. }), Some(Operand::Vreg { idx: a, .. })) =
                (i.dst.first().copied(), i.src.first().copied())
            else {
                return unsup(i, "ds_swizzle operands");
            };
            let src = w.v[a as usize];
            for l in 0..self.ws {
                if !self.active(w, l) {
                    continue;
                }
                let g = l & !31;
                let ll = l & 31;
                let sl = if off & 0x8000 != 0 {
                    (ll & !3) | (off as usize >> (2 * (ll & 3)) & 3)
                } else {
                    ((ll & (off as usize & 0x1f)) | (off as usize >> 5 & 0x1f))
                        ^ (off as usize >> 10 & 0x1f)
                };
                w.v[d as usize][l] = src[g + sl];
            }
            return Ok(());
        }
        if n == "ds_bpermute_b32" {
            let off = (offset1 as u32) << 8 | offset0 as u32;
            let (Some(Operand::Vreg { idx: d, .. }), Some(&addr_op), Some(&data_op)) =
                (i.dst.first().copied(), i.src.first(), i.src.get(1))
            else {
                return unsup(i, "ds_bpermute operands");
            };
            let mut src_data = [0u32; 64];
            let mut src_addr = [0u32; 64];
            for l in 0..self.ws {
                src_addr[l] = self.cval(w, &addr_op, 0, l, false);
                src_data[l] = self.cval(w, &data_op, 0, l, false);
            }
            for l in 0..self.ws {
                if !self.active(w, l) {
                    continue;
                }
                let sl = ((src_addr[l].wrapping_add(off) >> 2) as usize) & (self.ws - 1);
                w.v[d as usize][l] = if self.active(w, sl) { src_data[sl] } else { 0 };
            }
            return Ok(());
        }
        let two = n.contains("2_") || n.contains("2st64");
        let unit: u32 =
            if n.contains("b64") { 8 } else { 4 } * if n.contains("st64") { 64 } else { 1 };
        let offs: Vec<u32> = if two {
            vec![offset0 as u32 * unit, offset1 as u32 * unit]
        } else {
            vec![(offset1 as u32) << 8 | offset0 as u32]
        };
        let elem: u32 = if n.contains("b128") {
            4
        } else if n.contains("b96") {
            3
        } else if n.contains("b64") {
            2
        } else {
            1
        };
        let bytes = (self.lds.len() * 4) as u32;
        let in_lds = |ad: u32| ad.wrapping_add(4) <= bytes && ad <= bytes;
        if n == "ds_append" || n == "ds_consume" {
            // One atomic per wave at M0[15:0] + offset by the active-lane
            // count; every active lane gets the old value.
            if matches!(i.extra, Extra::Ds { gds: true, .. }) {
                return unsup(i, "GDS append/consume");
            }
            let Some(Operand::Vreg { idx: d, .. }) = i.dst.first().copied() else {
                return unsup(i, "append dst");
            };
            let cnt = self.exec(w).count_ones();
            let ad = (w.s[sreg::M0 as usize] & 0xffff) + ((offset1 as u32) << 8 | offset0 as u32);
            let old = if in_lds(ad) {
                let x = &mut self.lds[(ad >> 2) as usize];
                let o = *x;
                *x = if n == "ds_append" {
                    o.wrapping_add(cnt)
                } else {
                    o.wrapping_sub(cnt)
                };
                o
            } else {
                0
            };
            for l in 0..self.ws {
                if self.active(w, l) {
                    w.v[d as usize][l] = old;
                }
            }
            return Ok(());
        }
        if i.src.is_empty() {
            return unsup(i, "DS op");
        }
        let atom = n.strip_prefix("ds_").unwrap_or("").replace("_rtn", "");
        if !two
            && matches!(
                atom.as_str(),
                "add_u32"
                    | "sub_u32"
                    | "min_u32"
                    | "max_u32"
                    | "min_i32"
                    | "max_i32"
                    | "and_b32"
                    | "or_b32"
                    | "xor_b32"
                    | "wrxchg_b32"
                    | "cmpst_b32"
            )
        {
            let rtn = n.contains("_rtn");
            for l in 0..self.ws {
                if !self.active(w, l) {
                    continue;
                }
                let ad = self.cval(w, &i.src[0], 0, l, false).wrapping_add(offs[0]);
                let v = self.cval(w, &i.src[1], 0, l, false);
                let old = if in_lds(ad) {
                    let o = self.lds[(ad >> 2) as usize];
                    let new = match atom.as_str() {
                        "add_u32" => o.wrapping_add(v),
                        "sub_u32" => o.wrapping_sub(v),
                        "min_u32" => o.min(v),
                        "max_u32" => o.max(v),
                        "min_i32" => (o as i32).min(v as i32) as u32,
                        "max_i32" => (o as i32).max(v as i32) as u32,
                        "and_b32" => o & v,
                        "or_b32" => o | v,
                        "xor_b32" => o ^ v,
                        "wrxchg_b32" => v,
                        // DATA0 = compare value, DATA1 = value stored on match.
                        _ => {
                            let src = self.cval(w, &i.src[2], 0, l, false);
                            if o == v { src } else { o }
                        }
                    };
                    self.lds[(ad >> 2) as usize] = new;
                    o
                } else {
                    0
                };
                if rtn && let Some(Operand::Vreg { idx: d, .. }) = i.dst.first().copied() {
                    w.v[d as usize][l] = old;
                }
            }
            return Ok(());
        }
        let read = n.starts_with("ds_read");
        if !read && !n.starts_with("ds_write") {
            return unsup(i, "DS op");
        }
        for l in 0..self.ws {
            if !self.active(w, l) {
                continue;
            }
            let addr = self.cval(w, &i.src[0], 0, l, false);
            let mut out = vec![];
            for (j, &o) in offs.iter().enumerate() {
                let a = addr.wrapping_add(o);
                for d in 0..elem {
                    let ad = a.wrapping_add(4 * d);
                    let ok = ad.wrapping_add(4) <= bytes && ad <= bytes;
                    if read {
                        out.push(if ok { self.lds[(ad >> 2) as usize] } else { 0 });
                    } else if ok {
                        let v = self.cval(w, &i.src[1 + j], d as u8, l, false);
                        self.lds[(ad >> 2) as usize] = v;
                    }
                }
            }
            if read {
                let Operand::Vreg { idx, .. } = i.dst[0] else {
                    return unsup(i, "DS dst");
                };
                for (k, v) in out.into_iter().enumerate() {
                    w.v[idx as usize + k][l] = v;
                }
            }
        }
        Ok(())
    }

    // ------------------------------------------------------------ FLAT/GLOBAL
    fn flat(&mut self, w: &mut Wave, i: &Instruction, k: usize) -> R<()> {
        let Extra::Flat {
            offset, seg, glc, ..
        } = i.extra
        else {
            return unsup(i, "FLAT");
        };
        if seg == crate::isa::FlatSeg::Scratch {
            return unsup(i, "scratch memory");
        }
        let n = i.name;
        let op = n.split_once('_').map_or(n, |x| x.1);
        if op.contains("addtid")
            || op.contains("d16")
            || op.ends_with("x2") && op.starts_with("atomic")
        {
            return unsup(i, "FLAT op");
        }
        let Some(&Operand::Vreg {
            idx: va,
            count: vac,
        }) = i.src.first()
        else {
            return unsup(i, "FLAT vaddr");
        };
        let saddr = match i.src.last() {
            Some(&Operand::Sreg { idx, .. }) if i.src.len() > 1 => Some(idx),
            _ => None,
        };
        if saddr.is_none() && vac < 2 {
            return unsup(i, "FLAT 32-bit vaddr");
        }
        let table_fetch =
            self.window_fetch.contains(&k) && !op.starts_with("store") && !op.starts_with("atomic");
        for l in 0..self.ws {
            if !self.active(w, l) {
                continue;
            }
            let lo = w.v[va as usize][l];
            let base = if table_fetch {
                self.d.table_window.wrapping_add(lo as u64)
            } else {
                match saddr {
                    Some(sa) => (w.s[sa as usize] as u64 | (w.s[sa as usize + 1] as u64) << 32)
                        .wrapping_add(lo as u64),
                    None => lo as u64 | (w.v[va as usize + 1][l] as u64) << 32,
                }
            };
            let a = base.wrapping_add(offset as i64 as u64);
            if let Some(atom) = op.strip_prefix("atomic_") {
                let Some(&Operand::Vreg { idx: vd, .. }) = i.src.get(1) else {
                    return unsup(i, "FLAT atomic data");
                };
                let v = w.v[vd as usize][l];
                let old = self.mem.read32(a)?;
                let new = match atom {
                    "add" => old.wrapping_add(v),
                    "sub" => old.wrapping_sub(v),
                    "umax" => old.max(v),
                    "umin" => old.min(v),
                    "smax" => (old as i32).max(v as i32) as u32,
                    "smin" => (old as i32).min(v as i32) as u32,
                    "or" => old | v,
                    "and" => old & v,
                    "xor" => old ^ v,
                    "swap" => v,
                    "cmpswap" => {
                        if old == w.v[vd as usize + 1][l] {
                            v
                        } else {
                            old
                        }
                    }
                    _ => return unsup(i, "FLAT atomic"),
                };
                self.mem.write32(a, new)?;
                if glc && let Some(&Operand::Vreg { idx: d, .. }) = i.dst.first() {
                    w.v[d as usize][l] = old;
                }
                continue;
            }
            let (al, sh) = (a & !3, (a & 3) as u32 * 8);
            if op.starts_with("store") {
                let Some(&Operand::Vreg { idx: vd, .. }) = i.src.get(1) else {
                    return unsup(i, "FLAT store data");
                };
                let bits = match op {
                    "store_byte" => 8,
                    "store_short" => 16,
                    _ => 32,
                };
                if bits < 32 {
                    let m = ((1u64 << bits) - 1) as u32;
                    let old = self.mem.read32(al)?;
                    let v = (w.v[vd as usize][l] & m) << sh;
                    self.mem.write32(al, old & !(m << sh) | v)?;
                } else {
                    for d in 0..crate::isa::mem_dwords(n) as usize {
                        self.mem
                            .write32(a.wrapping_add(4 * d as u64), w.v[vd as usize + d][l])?;
                    }
                }
                continue;
            }
            let Some(&Operand::Vreg { idx: vd, count }) = i.dst.first() else {
                return unsup(i, "FLAT load dst");
            };
            let small = match op {
                "load_ubyte" => Some((8, false)),
                "load_sbyte" => Some((8, true)),
                "load_ushort" => Some((16, false)),
                "load_sshort" => Some((16, true)),
                _ => None,
            };
            if let Some((bits, signed)) = small {
                let sz = (bits / 8) as u64;
                let rel = (lo as u64).wrapping_add(offset as i64 as u64);
                let in_win = !table_fetch
                    || self.d.table_bytes == 0
                    || rel
                        .checked_add(sz)
                        .is_some_and(|e| e <= self.d.table_bytes as u64);
                let x = if in_win {
                    let x = self.mem.read32(al)? >> sh;
                    if bits == 8 { x & 0xff } else { x & 0xffff }
                } else {
                    0
                };
                w.v[vd as usize][l] = match (bits, signed) {
                    (8, true) => x as u8 as i8 as i32 as u32,
                    (16, true) => x as u16 as i16 as i32 as u32,
                    _ => x,
                };
                continue;
            }
            for d in 0..(crate::isa::mem_dwords(n) as usize).min(count as usize) {
                let rel = (lo as u64)
                    .wrapping_add(offset as i64 as u64)
                    .wrapping_add(4 * d as u64);
                let in_win = !table_fetch
                    || self.d.table_bytes == 0
                    || rel
                        .checked_add(4)
                        .is_some_and(|e| e <= self.d.table_bytes as u64);
                w.v[vd as usize + d][l] = if in_win {
                    self.mem.read32(a.wrapping_add(4 * d as u64))?
                } else {
                    0
                };
            }
        }
        Ok(())
    }

    // ----------------------------------------------------------------- MUBUF
    fn mubuf(&mut self, w: &mut Wave, i: &Instruction, k: usize) -> R<()> {
        let Extra::Mubuf {
            offset,
            offen,
            idxen,
            glc,
            ..
        } = i.extra
        else {
            return unsup(i, "MUBUF");
        };
        let n = i.name;
        let store = n.contains("store");
        let atomic = n.contains("atomic");
        // buffer_gl0_inv / buffer_gl1_inv carry no operands.
        if i.src.len() < 3 || (!store && !atomic && i.dst.is_empty()) {
            return unsup(i, "MUBUF op");
        }
        let (vdata, rest) = if store || atomic {
            (i.src[0], &i.src[1..])
        } else {
            (i.dst[0], &i.src[..])
        };
        if rest.len() < 3 {
            return unsup(i, "MUBUF op");
        }
        let Operand::Sreg { idx: rs, .. } = rest[1] else {
            return unsup(i, "srsrc");
        };
        let Operand::Vreg { idx: vd, count } = vdata else {
            return unsup(i, "vdata");
        };
        let (base, stride, num, oob) = self.vsharp(w, rs);
        let w3 = w.s[rs as usize + 3];
        let soff = self.cval(w, &rest[2], 0, 0, false);
        let dwords = crate::isa::mem_dwords(n) as u32;
        let aop = |old: u32, v: u32| -> Option<u32> {
            Some(match n {
                "buffer_atomic_add" => old.wrapping_add(v),
                "buffer_atomic_sub" => old.wrapping_sub(v),
                "buffer_atomic_umax" => old.max(v),
                "buffer_atomic_umin" => old.min(v),
                "buffer_atomic_smax" => (old as i32).max(v as i32) as u32,
                "buffer_atomic_smin" => (old as i32).min(v as i32) as u32,
                "buffer_atomic_or" => old | v,
                "buffer_atomic_and" => old & v,
                "buffer_atomic_xor" => old ^ v,
                "buffer_atomic_swap" => v,
                "buffer_atomic_cmpswap" => old, // resolved at the call site
                _ => return None,
            })
        };
        if atomic && aop(0, 0).is_none() {
            return unsup(i, "buffer atomic");
        }
        for l in 0..self.ws {
            if !self.active(w, l) {
                continue;
            }
            let index = if idxen {
                self.cval(w, &rest[0], 0, l, false)
            } else {
                0
            };
            let mut off = (offset as u32).wrapping_add(soff);
            if offen {
                off = off.wrapping_add(self.cval(w, &rest[0], idxen as u8, l, false));
            }
            let istr = index.wrapping_mul(stride) as u64;
            let b = base.wrapping_add(istr);
            if let Some(shape) = crate::abi::MubufShape::of(n) {
                // Typed (format) and sub-dword accesses: the element's bytes
                // at any byte address, converted per the format (abi.rs).
                let ifmt = match i.extra {
                    Extra::Mubuf { format, .. } => format,
                    _ => None,
                };
                let (bits, numk) = shape
                    .element(w3, ifmt)
                    .unwrap_or(([0; 4], crate::abi::BufNum::Uint));
                let total: u32 = bits.iter().sum();
                let bytes = total.div_ceil(8).max(1);
                let ok = total > 0
                    && Self::in_range(off, index, stride, num, oob)
                    && Self::in_range(off.wrapping_add(bytes - 1), index, stride, num, oob)
                    && self.root_ok(k, istr + off as u64, bytes as u64);
                let a = b.wrapping_add(off as u64);
                let (a0, sh) = (a & !3, (a & 3) as u32 * 8);
                let words = (sh + total).div_ceil(32) as u64;
                let vg = |k: usize| w.v[vd as usize + k][l];
                if store {
                    let (mut data, mut mask, mut at) = (0u128, 0u128, 0u32);
                    for (c, &wc) in bits.iter().enumerate() {
                        if wc > 0 && c < shape.comps {
                            let v = shape.store_value(vg, c, numk);
                            data |= (crate::abi::buf_store_convert(v, wc, numk) as u128) << at;
                            mask |= ((u32::MAX >> (32 - wc)) as u128) << at;
                        }
                        at += wc;
                    }
                    if ok {
                        let (data, mask) = (data << sh, mask << sh);
                        for d in 0..words {
                            let m = (mask >> (32 * d)) as u32;
                            if m != 0 {
                                let ad = a0.wrapping_add(4 * d);
                                let old = self.mem.read32(ad)?;
                                self.mem
                                    .write32(ad, old & !m | (data >> (32 * d)) as u32 & m)?;
                            }
                        }
                    }
                    continue;
                }
                let mut data = 0u128;
                if ok {
                    for d in 0..words {
                        data |= (self.mem.read32(a0.wrapping_add(4 * d))? as u128) << (32 * d);
                    }
                    data >>= sh;
                }
                let mut comp = [0u32; 4];
                let mut at = 0u32;
                for (c, &wc) in bits.iter().enumerate() {
                    comp[c] = if !ok {
                        0
                    } else if wc == 0 {
                        crate::abi::buf_default(c, numk)
                    } else {
                        crate::abi::buf_load_convert(
                            (data >> at) as u32 & u32::MAX >> (32 - wc),
                            wc,
                            numk,
                        )
                    };
                    at += wc;
                }
                if !matches!(shape.format, crate::abi::MubufFormat::Fixed(_)) {
                    comp = crate::abi::apply_dst_sel(comp, w3, numk);
                }
                for (k, v) in shape.load_result(comp, numk, vg) {
                    if k < count as usize {
                        w.v[vd as usize + k][l] = v;
                    }
                }
                continue;
            }
            if atomic {
                if Self::in_range(off, index, stride, num, oob)
                    && self.root_ok(k, istr + off as u64, 4)
                {
                    let a = b.wrapping_add(off as u64);
                    let old = self.mem.read32(a)?;
                    let v = w.v[vd as usize][l];
                    let new = if n == "buffer_atomic_cmpswap" {
                        // DATA[0] = new value, DATA[1] = compare value.
                        if old == w.v[vd as usize + 1][l] {
                            v
                        } else {
                            old
                        }
                    } else {
                        aop(old, v).unwrap_or(old)
                    };
                    self.mem.write32(a, new)?;
                    if glc {
                        w.v[vd as usize][l] = old;
                    }
                } else if glc {
                    w.v[vd as usize][l] = 0;
                }
                continue;
            }
            for d in 0..dwords.min(count as u32) {
                let o = off.wrapping_add(4 * d);
                let ok = Self::in_range(o, index, stride, num, oob)
                    && self.root_ok(k, istr + o as u64, 4);
                let a = b.wrapping_add(o as u64);
                if store {
                    if ok {
                        self.mem.write32(a, w.v[vd as usize + d as usize][l])?;
                    }
                } else {
                    w.v[vd as usize + d as usize][l] = if ok { self.mem.read32(a)? } else { 0 };
                }
            }
        }
        Ok(())
    }

    // ------------------------------------------------------------------ MIMG
    /// `image_bvh(64)_intersect_ray` (see [`crate::bvh`]): per active lane,
    /// the node is read from memory and tested against the ray.
    fn bvh(&mut self, w: &mut Wave, i: &Instruction) -> R<()> {
        let a16 = matches!(i.extra, Extra::Mimg { a16: true, .. });
        if a16 {
            return unsup(i, "BVH a16");
        }
        let wide = i.name == "image_bvh64_intersect_ray";
        let (Some(&Operand::Vreg { idx: vd, .. }), Some(&Operand::Sreg { idx: rs, .. })) =
            (i.dst.first(), i.src.last())
        else {
            return unsup(i, "BVH operands");
        };
        // Address VGPRs in order (NSA lists them one by one).
        let mut regs = vec![];
        for o in &i.src[..i.src.len() - 1] {
            match *o {
                Operand::Vreg { idx, count } => {
                    regs.extend((0..count as u32).map(|c| idx as u32 + c))
                }
                _ => return unsup(i, "BVH address"),
            }
        }
        let need = if wide { 12 } else { 11 };
        if regs.len() != need {
            return unsup(i, "BVH address count");
        }
        let desc = crate::bvh::Desc::decode([
            self.rd_s(w, rs),
            self.rd_s(w, rs + 1),
            self.rd_s(w, rs + 2),
            self.rd_s(w, rs + 3),
        ]);
        let p = if wide { 2 } else { 1 };
        for l in 0..self.ws {
            if !self.active(w, l) {
                continue;
            }
            let v = |r: usize| w.v[regs[r] as usize][l];
            let ptr = if wide {
                v(0) as u64 | (v(1) as u64) << 32
            } else {
                v(0) as u64
            };
            let f = |r: usize| f32::from_bits(v(r));
            let ray = crate::bvh::Ray {
                extent: f(p),
                origin: [f(p + 1), f(p + 2), f(p + 3)],
                dir: [f(p + 4), f(p + 5), f(p + 6)],
                inv_dir: [f(p + 7), f(p + 8), f(p + 9)],
            };
            let mem = &self.mem;
            let out = crate::bvh::intersect(&desc, ptr, &ray, |a| mem.read32(a).ok());
            for (c, x) in out.iter().enumerate() {
                w.v[vd as usize + c][l] = *x;
            }
        }
        Ok(())
    }

    fn mimg(&mut self, w: &mut Wave, i: &Instruction, k: usize) -> R<()> {
        if i.name.starts_with("image_bvh") {
            return self.bvh(w, i);
        }
        let Extra::Mimg {
            dmask,
            dim,
            a16,
            d16,
            nsa,
            glc,
            ..
        } = i.extra
        else {
            return unsup(i, "MIMG");
        };
        if dim != 1 {
            return unsup(i, "image dim");
        }
        let n = i.name;
        let uses = self.uses.get(&k).cloned().unwrap_or_default();
        let Some(res) = uses.iter().find(|u| u.role == Role::Resource) else {
            return unsup(i, "image descriptor");
        };
        let slot = if self.fe.graphics.is_some() {
            // Graphics ABI: descriptor dword 0 is the bindless index.
            let all: Vec<Operand> = [i.dst.clone(), i.src.clone()].concat();
            let pos = all.len()
                - if n.contains("sample") || n.contains("gather") {
                    2
                } else {
                    1
                };
            let Operand::Sreg { idx, .. } = all[pos] else {
                return unsup(i, "image resource operand");
            };
            self.rd_s(w, idx)
        } else {
            let Origin::Table {
                user_sgpr,
                byte_offset,
            } = res.origin
            else {
                return unsup(i, "image origin");
            };
            self.d.user_sgprs[user_sgpr as usize].wrapping_add(byte_offset as u32) >> 5
        };
        let _class = res.binding.map(|b| b.class() == BindingClass::SrvInTable);
        let store = n.starts_with("image_store");
        let atomic = n.starts_with("image_atomic");
        let regs: Vec<Operand> = if store || atomic {
            i.src.clone()
        } else {
            [i.dst.clone(), i.src.clone()].concat()
        };
        let tail = if n.contains("sample") { 2 } else { 1 };
        let addr: Vec<Operand> = if nsa {
            regs[1..regs.len() - tail].to_vec()
        } else {
            vec![regs[1]]
        };
        let Operand::Vreg { idx: vd, .. } = regs[0] else {
            return unsup(i, "vdata");
        };
        let comps: Vec<usize> = (0..4).filter(|c| dmask >> c & 1 != 0).collect();
        let sampler = if n == "image_sample_lz" {
            // Same policy as `spirv.rs` `compute_sampler`: an immediate S# is a
            // static sampler; only a compute S# whose origin is a (dynamic)
            // descriptor table, while the sampler window is in use, may index
            // the host's sampler heap. Anything else is unsupported, so it is
            // never silently sampled with the default sampler.
            let Some(su) = uses.iter().find(|u| u.role == Role::Sampler) else {
                return unsup(i, "sampler");
            };
            match &su.origin {
                Origin::Immediate(words) => match words.get(..4) {
                    Some(w) => Some(SamplerDesc::decode([w[0], w[1], w[2], w[3]])),
                    None => return unsup(i, "sampler origin"),
                },
                Origin::Table { .. } | Origin::DynamicTable { .. }
                    if self.fe.graphics.is_none() && !self.sampler_fetch.is_empty() =>
                {
                    let Some(Operand::Sreg { idx, .. }) = i.src.last().copied() else {
                        return unsup(i, "sampler operand");
                    };
                    let Some(&w0) = w.s.get(idx as usize) else {
                        return unsup(i, "sampler operand");
                    };
                    let slot = w0.min(crate::abi::SAMPLER_HEAP_SLOTS - 1);
                    Some(
                        self.d
                            .sampler_heap
                            .get(slot as usize)
                            .copied()
                            .unwrap_or_else(host_default_sampler),
                    )
                }
                origin => return unsup(i, &format!("non-immediate sampler {origin:?}")),
            }
        } else {
            None
        };
        if let Some(s) = sampler
            && (s.address[0] > 3 || s.address[1] > 3)
        {
            return unsup(
                i,
                &format!("sampler address mode ({}, {})", s.address[0], s.address[1]),
            );
        }
        let img = self
            .imgs
            .by_slot
            .get_mut(&slot)
            .ok_or(InterpError::MissingImage(slot))?;
        for l in 0..self.ws {
            if !(w.s[126] as u64
                | if self.ws == 64 {
                    (w.s[127] as u64) << 32
                } else {
                    0
                })
                >> l
                & 1
                != 0
            {
                continue;
            }
            let coord = |c: usize| -> u32 {
                let get = |o: &Operand, k: u8| match *o {
                    Operand::Vreg { idx, .. } => w.v[idx as usize + k as usize][l],
                    _ => 0,
                };
                if a16 {
                    let x = if nsa {
                        get(&addr[c / 2], 0)
                    } else {
                        get(&addr[0], (c / 2) as u8)
                    };
                    (x >> (16 * (c % 2))) & 0xffff
                } else if nsa {
                    get(&addr[c], 0)
                } else {
                    get(&addr[0], c as u8)
                }
            };
            let (x, y) = (coord(0), coord(1));
            let texel: [f32; 4] = if let Some(s) = sampler {
                sample_bilinear(img, f32::from_bits(x), f32::from_bits(y), &s)
            } else {
                let inb = x < img.width && y < img.height;
                let t = y as usize * img.width as usize + x as usize;
                if atomic {
                    let old = if inb { img.uint[t] } else { 0 };
                    let v0 = w.v[vd as usize][l];
                    let new = match n {
                        "image_atomic_add" => old.wrapping_add(v0),
                        "image_atomic_sub" => old.wrapping_sub(v0),
                        "image_atomic_or" => old | v0,
                        "image_atomic_and" => old & v0,
                        "image_atomic_xor" => old ^ v0,
                        "image_atomic_umin" => old.min(v0),
                        "image_atomic_umax" => old.max(v0),
                        "image_atomic_smin" => (old as i32).min(v0 as i32) as u32,
                        "image_atomic_smax" => (old as i32).max(v0 as i32) as u32,
                        "image_atomic_swap" => v0,
                        "image_atomic_cmpswap" => {
                            if old == w.v[vd as usize + 1][l] {
                                v0
                            } else {
                                old
                            }
                        }
                        _ => return unsup(i, "image atomic"),
                    };
                    if inb {
                        img.uint[t] = new;
                    }
                    if glc {
                        w.v[vd as usize][l] = old;
                    }
                    continue;
                }
                if store {
                    if dmask == 0 {
                        return unsup(i, "zero image store dmask");
                    }
                    let mut c = [0.0f32; 4];
                    let mut src_idx = 0usize;
                    for (d, cv) in c.iter_mut().enumerate() {
                        if (dmask >> d) & 1 != 0 {
                            *cv = if d16 {
                                let v = w.v[vd as usize + src_idx / 2][l];
                                f16_to_f32((v >> (16 * (src_idx % 2))) as u16)
                            } else {
                                f32::from_bits(w.v[vd as usize + src_idx][l])
                            };
                            src_idx += 1;
                        }
                    }
                    if inb {
                        img.float[t] = c;
                    }
                    continue;
                }
                if inb { img.float[t] } else { [0.0; 4] }
            };
            let vals: Vec<f32> = comps.iter().map(|&c| texel[c]).collect();
            if d16 {
                for (k, ch) in vals.chunks(2).enumerate() {
                    let lo = f32_to_f16(ch[0]) as u32;
                    let hi = if ch.len() == 2 {
                        f32_to_f16(ch[1]) as u32
                    } else {
                        0
                    };
                    w.v[vd as usize + k][l] = lo | hi << 16;
                }
            } else {
                for (k, v) in vals.into_iter().enumerate() {
                    w.v[vd as usize + k][l] = v.to_bits();
                }
            }
        }
        Ok(())
    }

    // ------------------------------------------------------------------ VALU
    fn src(&self, w: &Wave, i: &Instruction, k: usize, d: u8, l: usize) -> u32 {
        if let Extra::Valu { dpp: Some(dp), .. } = i.extra
            && k == 0
        {
            let Operand::Vreg { idx, .. } = i.src[0] else {
                return 0;
            };
            let (sl, valid) = self.dpp_lane(w, dp, l);
            return if valid { w.v[idx as usize][sl] } else { 0 };
        }
        let f16 = i.name.ends_with("_f16") && !i.name.starts_with("v_pk_");
        let x = self.cval(w, &i.src[k], d, l, f16);
        if let Extra::Valu { sdwa: Some(s), .. } = i.extra
            && k < 2
        {
            return sext_sel(
                x,
                if k == 0 { s.src0_sel } else { s.src1_sel },
                i.mods[k].sext,
            );
        }
        x
    }

    fn dpp_lane(&self, w: &Wave, d: Dpp, l: usize) -> (usize, bool) {
        let exec = self.exec(w);
        let act = |s: usize| exec >> s & 1 != 0;
        match d {
            Dpp::Dpp8 { sel, fi } => {
                let s = (l & !7) + sel[l & 7] as usize;
                (s, fi || act(s))
            }
            Dpp::Dpp16 { ctrl, fi, .. } => {
                let r = l & 15;
                let base = l & !15;
                let (sr, ok) = match ctrl {
                    0x000..=0x0ff => ((r & !3) + ((ctrl as usize >> (2 * (r & 3))) & 3), true),
                    0x101..=0x10f => {
                        let s = r + (ctrl as usize & 15);
                        (s & 15, s < 16)
                    }
                    0x111..=0x11f => {
                        let n = ctrl as usize & 15;
                        (r.wrapping_sub(n) & 15, r >= n)
                    }
                    0x121..=0x12f => ((r + 16 - (ctrl as usize & 15)) & 15, true),
                    0x140 => (15 - r, true),
                    0x141 => (r ^ 7, true),
                    0x150..=0x15f => (ctrl as usize & 15, true),
                    0x160..=0x16f => (r ^ (ctrl as usize & 15), true),
                    _ => (r, false),
                };
                let s = base + sr;
                (s, ok && (fi || act(s)))
            }
        }
    }

    fn write_en(&self, w: &Wave, i: &Instruction, l: usize) -> bool {
        if !self.active(w, l) {
            return false;
        }
        match i.extra {
            Extra::Valu {
                dpp:
                    Some(
                        d @ Dpp::Dpp16 {
                            row_mask,
                            bank_mask,
                            bound_ctrl,
                            ..
                        },
                    ),
                ..
            } => {
                let (_, valid) = self.dpp_lane(w, d, l);
                (bound_ctrl || valid)
                    && row_mask >> (l / 16) & 1 != 0
                    // Bank k = lanes 4k..4k+3 of each row.
                    && bank_mask >> (l >> 2 & 3) & 1 != 0
            }
            Extra::Valu {
                dpp: Some(d @ Dpp::Dpp8 { .. }),
                ..
            } => self.dpp_lane(w, d, l).1,
            _ => true,
        }
    }

    fn fsrc(&self, w: &Wave, i: &Instruction, k: usize, l: usize) -> f32 {
        ftz(fmod(
            ftz(f32::from_bits(self.src(w, i, k, 0, l))),
            i.mods.get(k).copied().unwrap_or_default(),
        ))
    }

    fn fout(i: &Instruction, f: f32) -> u32 {
        let (clamp, omod) = match i.extra {
            Extra::Valu { clamp, omod, .. } => (clamp, omod),
            _ => (false, 0),
        };
        let mut f = ftz(f);
        if omod != 0 {
            f = ftz(f * [1.0, 2.0, 4.0, 0.5][omod as usize]);
        }
        if clamp {
            f = clamp01(f);
        }
        f.to_bits()
    }

    fn wr_dst(&self, w: &mut Wave, i: &Instruction, k: usize, l: usize, val: u32) {
        let Operand::Vreg { idx, .. } = i.dst[0] else {
            return;
        };
        let r = idx as usize + k;
        let mut val = val;
        if let Extra::Valu { sdwa: Some(s), .. } = i.extra {
            let (off, bits) = match s.dst_sel {
                0..=3 => (8 * s.dst_sel as u32, 8),
                4 | 5 => (16 * (s.dst_sel as u32 - 4), 16),
                _ => (0, 32),
            };
            if bits < 32 {
                let m = ((1u32 << bits) - 1) << off;
                val = match s.dst_unused {
                    2 => (w.v[r][l] & !m) | ((val << off) & m),
                    1 => bfe(val, 0, bits, true) << off,
                    _ => (val & ((1 << bits) - 1)) << off,
                };
            }
        }
        w.v[r][l] = val;
    }

    fn p_src(&self, w: &Wave, i: &Instruction, k: usize, l: usize) -> u32 {
        let Extra::Vop3p {
            op_sel, op_sel_hi, ..
        } = i.extra
        else {
            return self.src(w, i, k, 0, l);
        };
        let f16 = i.name.ends_with("f16");
        let x = match i.src[k] {
            Operand::Int(v) => v as i32 as u32 & 0xffff,
            Operand::Float(_) => self.cval(w, &i.src[k], 0, l, true),
            o => self.cval(w, &o, 0, l, f16),
        };
        let lo = if op_sel >> k & 1 != 0 {
            x >> 16
        } else {
            x & 0xffff
        };
        let hi = if op_sel_hi >> k & 1 != 0 {
            x >> 16
        } else {
            x & 0xffff
        };
        lo | hi << 16
    }

    fn mask_bit(&self, w: &Wave, o: &Operand, l: usize) -> bool {
        self.mask_of(w, o) >> l & 1 != 0
    }

    fn valu(&mut self, w: &mut Wave, i: &Instruction) -> R<()> {
        let n = i.name;
        let ws = self.ws;
        let iclamp = matches!(i.extra, Extra::Valu { clamp: true, .. });
        match n {
            "v_readlane_b32" => {
                let Operand::Vreg { idx, .. } = i.src[0] else {
                    return unsup(i, "readlane");
                };
                let l = self.cval(w, &i.src[1], 0, 0, false) as usize & (ws - 1);
                let v = w.v[idx as usize][l];
                if let Operand::Sreg { idx: d, .. } = i.dst[0] {
                    self.wr_s(w, d, v);
                }
                return Ok(());
            }
            "v_readfirstlane_b32" => {
                let Operand::Vreg { idx, .. } = i.src[0] else {
                    return unsup(i, "readfirstlane");
                };
                let e = self.exec(w);
                let l = if e == 0 {
                    0
                } else {
                    e.trailing_zeros() as usize
                };
                let v = w.v[idx as usize][l];
                if let Operand::Sreg { idx: d, .. } = i.dst[0] {
                    self.wr_s(w, d, v);
                }
                return Ok(());
            }
            _ => {}
        }
        if n.starts_with("v_cmp") {
            let mut m = 0u64;
            for l in 0..ws {
                if self.active(w, l) && self.vcmp(w, i, l)? {
                    m |= 1 << l;
                }
            }
            if n.starts_with("v_cmpx") {
                self.set_exec(w, m);
            } else {
                let d = i.dst[0];
                self.set_mask(w, &d, m);
            }
            return Ok(());
        }
        // Lanes read the pre-instruction state (cross-lane ops, swaps).
        if matches!(n, "v_movrels_b32" | "v_movreld_b32" | "v_movrelsd_b32") {
            // v[dst (+M0 for movreld/movrelsd)] = v[src (+M0 for movrels/movrelsd)];
            // indices past the register file read 0 / drop the write.
            let m0 = w.s[sreg::M0 as usize] as usize;
            let (Operand::Vreg { idx: d, .. }, Some(&src0)) = (i.dst[0], i.src.first()) else {
                return unsup(i, "movrel operands");
            };
            let nv = w.v.len();
            let dd = d as usize + if n == "v_movrels_b32" { 0 } else { m0 };
            for l in 0..ws {
                if !self.write_en(w, i, l) {
                    continue;
                }
                let v = match src0 {
                    Operand::Vreg { idx, .. } if n != "v_movreld_b32" => {
                        let r = idx as usize + m0;
                        if r < nv { w.v[r][l] } else { 0 }
                    }
                    _ if n == "v_movreld_b32" => self.src(w, i, 0, 0, l),
                    _ => return unsup(i, "movrels source"),
                };
                if dd < nv {
                    w.v[dd][l] = v;
                }
            }
            return Ok(());
        }
        let snapshot = if matches!(n, "v_permlanex16_b32" | "v_permlane16_b32")
            || matches!(i.extra, Extra::Valu { dpp: Some(_), .. })
        {
            Some(w.v.clone())
        } else {
            None
        };
        let mut carry = 0u64;
        let carry_op = matches!(
            n,
            "v_add_co_ci_u32"
                | "v_add_co_u32"
                | "v_sub_co_ci_u32"
                | "v_subrev_co_ci_u32"
                | "v_sub_co_u32"
                | "v_subrev_co_u32"
        );
        let mut results: Vec<(usize, Vec<u32>)> = vec![];
        for l in 0..ws {
            let en = if n == "v_writelane_b32" {
                true
            } else {
                self.write_en(w, i, l)
            };
            if !en {
                continue;
            }
            let s = |k: usize| self.src(w, i, k, 0, l);
            let f = |k: usize| self.fsrc(w, i, k, l);
            let out: Vec<u32> = match n {
                "v_mov_b32" => vec![s(0)],
                "v_add_f32" => vec![Self::fout(i, f(0) + f(1))],
                "v_sub_f32" => vec![Self::fout(i, f(0) - f(1))],
                "v_subrev_f32" => vec![Self::fout(i, f(1) - f(0))],
                "v_mul_f32" => vec![Self::fout(i, f(0) * f(1))],
                "v_min_f32" => vec![Self::fout(i, f(0).min(f(1)))],
                "v_max_f32" => vec![Self::fout(i, f(0).max(f(1)))],
                "v_fma_f32" | "v_fmamk_f32" | "v_fmaak_f32" => {
                    vec![Self::fout(i, f(0).mul_add(f(1), f(2)))]
                }
                "v_fmac_f32" => {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "fmac");
                    };
                    let d = ftz(f32::from_bits(w.v[idx as usize][l]));
                    vec![Self::fout(i, f(0).mul_add(f(1), d))]
                }
                // Unfused: the product is rounded to f32 before the add.
                "v_mad_f32" | "v_madmk_f32" | "v_madak_f32" => {
                    vec![Self::fout(i, ftz(f(0) * f(1)) + f(2))]
                }
                "v_mac_f32" => {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "mac");
                    };
                    let d = ftz(f32::from_bits(w.v[idx as usize][l]));
                    vec![Self::fout(i, ftz(f(0) * f(1)) + d)]
                }
                "v_med3_f32" => {
                    let (a, b, c) = (f(0), f(1), f(2));
                    vec![Self::fout(i, a.min(b).max(a.max(b).min(c)))]
                }
                "v_max3_f32" => vec![Self::fout(i, f(0).max(f(1)).max(f(2)))],
                "v_rcp_f32" => vec![Self::fout(i, 1.0 / f(0))],
                "v_exp_f32" => vec![Self::fout(i, f(0).exp2())],
                "v_log_f32" => vec![Self::fout(i, f(0).log2())],
                "v_sqrt_f32" => vec![Self::fout(i, f(0).sqrt())],
                "v_floor_f32" => vec![Self::fout(i, f(0).floor())],
                "v_rndne_f32" => vec![Self::fout(i, f(0).round_ties_even())],
                "v_nop" => vec![],
                "v_mul_legacy_f32" => {
                    let (a, b) = (f(0), f(1));
                    vec![Self::fout(
                        i,
                        if a == 0.0 || b == 0.0 { 0.0 } else { a * b },
                    )]
                }
                "v_fma_legacy_f32" | "v_fmac_legacy_f32" => {
                    let (a, b) = (f(0), f(1));
                    let c = if n == "v_fmac_legacy_f32" {
                        let Operand::Vreg { idx, .. } = i.dst[0] else {
                            return unsup(i, "fmac");
                        };
                        ftz(f32::from_bits(w.v[idx as usize][l]))
                    } else {
                        f(2)
                    };
                    vec![Self::fout(
                        i,
                        if a == 0.0 || b == 0.0 {
                            c
                        } else {
                            a.mul_add(b, c)
                        },
                    )]
                }
                "v_min3_f32" => vec![Self::fout(i, f(0).min(f(1)).min(f(2)))],
                "v_min3_i32" => vec![(s(0) as i32).min(s(1) as i32).min(s(2) as i32) as u32],
                "v_max3_i32" => vec![(s(0) as i32).max(s(1) as i32).max(s(2) as i32) as u32],
                "v_min3_u32" => vec![s(0).min(s(1)).min(s(2))],
                "v_max3_u32" => vec![s(0).max(s(1)).max(s(2))],
                "v_med3_u32" => {
                    let (a, b, c) = (s(0), s(1), s(2));
                    vec![a.min(b).max(a.max(b).min(c))]
                }
                "v_trunc_f32" => vec![Self::fout(i, f(0).trunc())],
                "v_ceil_f32" => vec![Self::fout(i, f(0).ceil())],
                "v_fract_f32" => vec![Self::fout(i, f(0) - f(0).floor())],
                "v_rsq_f32" => vec![Self::fout(i, 1.0 / f(0).sqrt())],
                "v_rcp_iflag_f32" => vec![Self::fout(i, 1.0 / f(0))],
                "v_sin_f32" => vec![Self::fout(i, (f(0) * std::f32::consts::TAU).sin())],
                "v_cos_f32" => vec![Self::fout(i, (f(0) * std::f32::consts::TAU).cos())],
                "v_cvt_f32_ubyte0" | "v_cvt_f32_ubyte1" | "v_cvt_f32_ubyte2"
                | "v_cvt_f32_ubyte3" => {
                    let k = (n.as_bytes()[n.len() - 1] - b'0') as u32;
                    vec![Self::fout(i, (s(0) >> (8 * k) & 0xff) as f32)]
                }
                "v_cvt_f32_f16" => {
                    let hi = matches!(i.extra, Extra::Valu { op_sel, .. } if op_sel & 1 != 0);
                    let mut x = f16_to_f32((s(0) >> if hi { 16 } else { 0 }) as u16);
                    if i.mods[0].abs {
                        x = x.abs();
                    }
                    if i.mods[0].neg {
                        x = -x;
                    }
                    vec![Self::fout(i, x)]
                }
                "v_cvt_rpi_i32_f32" | "v_cvt_flr_i32_f32" => {
                    let x = if n == "v_cvt_rpi_i32_f32" {
                        f(0) + 0.5
                    } else {
                        f(0)
                    };
                    let x = x.floor();
                    vec![if x.is_nan() {
                        0
                    } else {
                        x.clamp(-2147483648.0, 2147483647.0) as i32 as u32
                    }]
                }
                "v_cvt_pkrtz_f16_f32" => {
                    vec![f32_to_f16_rtz(f(0)) as u32 | (f32_to_f16_rtz(f(1)) as u32) << 16]
                }
                "v_cvt_pknorm_u16_f32" | "v_cvt_pknorm_i16_f32" => {
                    let cv = |x: f32| -> u32 {
                        if n == "v_cvt_pknorm_u16_f32" {
                            ((if x.is_nan() { 0.0 } else { x.clamp(0.0, 1.0) }) * 65535.0)
                                .round_ties_even() as u32
                                & 0xffff
                        } else {
                            ((if x.is_nan() { 0.0 } else { x.clamp(-1.0, 1.0) }) * 32767.0)
                                .round_ties_even() as i32 as u32
                                & 0xffff
                        }
                    };
                    vec![cv(f(0)) | cv(f(1)) << 16]
                }
                "v_cvt_pk_u16_u32" => vec![s(0).min(0xffff) | s(1).min(0xffff) << 16],
                "v_cvt_pk_i16_i32" => {
                    let c = |x: u32| ((x as i32).clamp(-32768, 32767) as u32) & 0xffff;
                    vec![c(s(0)) | c(s(1)) << 16]
                }
                // S0 * 2^S1 (S1 signed): computed in f64 so huge exponents
                // give Inf / 0 instead of Inf * 0 = NaN.
                "v_ldexp_f32" => {
                    let e = (s(1) as i32).clamp(-400, 400);
                    vec![Self::fout(i, (f(0) as f64 * 2f64.powi(e)) as f32)]
                }
                "v_bfi_b32" => vec![(s(0) & s(1)) | (!s(0) & s(2))],
                "v_bfm_b32" => vec![((1u64 << (s(0) & 31)) as u32).wrapping_sub(1) << (s(1) & 31)],
                "v_bfrev_b32" => vec![s(0).reverse_bits()],
                "v_ffbl_b32" => vec![if s(0) == 0 {
                    u32::MAX
                } else {
                    s(0).trailing_zeros()
                }],
                "v_ffbh_u32" => vec![if s(0) == 0 {
                    u32::MAX
                } else {
                    s(0).leading_zeros()
                }],
                "v_ffbh_i32" => {
                    let x = s(0) as i32;
                    let y = if x < 0 { !x } else { x } as u32;
                    vec![if x == 0 || x == -1 {
                        u32::MAX
                    } else {
                        y.leading_zeros()
                    }]
                }
                "v_bcnt_u32_b32" => vec![s(0).count_ones().wrapping_add(s(1))],
                "v_alignbit_b32" => {
                    let x = (s(0) as u64) << 32 | s(1) as u64;
                    vec![(x >> (s(2) & 31)) as u32]
                }
                "v_alignbyte_b32" => {
                    let x = (s(0) as u64) << 32 | s(1) as u64;
                    vec![(x >> (8 * (s(2) & 3))) as u32]
                }
                "v_mul_i32_i24" | "v_mad_i32_i24" | "v_mul_hi_i32_i24" | "v_mul_hi_u32_u24"
                | "v_mul_hi_i32" => {
                    let sx = |x: u32| ((x << 8) as i32 >> 8) as i64;
                    let (a, b) = match n {
                        "v_mul_hi_i32" => (s(0) as i32 as i64, s(1) as i32 as i64),
                        "v_mul_hi_u32_u24" => {
                            ((s(0) & 0xff_ffff) as i64, (s(1) & 0xff_ffff) as i64)
                        }
                        _ => (sx(s(0)), sx(s(1))),
                    };
                    let p = a * b;
                    vec![match n {
                        "v_mad_i32_i24" => (p as u32).wrapping_add(s(2)),
                        n if n.contains("_hi_") => (p >> 32) as u32,
                        _ => p as u32,
                    }]
                }
                "v_xad_u32" => vec![(s(0) ^ s(1)).wrapping_add(s(2))],
                "v_xor3_b32" => vec![s(0) ^ s(1) ^ s(2)],
                "v_sad_u32" => vec![s(0).abs_diff(s(1)).wrapping_add(s(2))],
                "v_perm_b32" => {
                    let x = (s(0) as u64) << 32 | s(1) as u64;
                    let mut r = 0u32;
                    for k in 0..4 {
                        let sel = s(2) >> (8 * k) & 0xff;
                        let b = match sel {
                            0..=7 => (x >> (8 * sel)) as u32 & 0xff,
                            8..=11 => {
                                if x >> (16 * (sel - 8) + 15) & 1 != 0 {
                                    0xff
                                } else {
                                    0
                                }
                            }
                            12 => 0,
                            _ => 0xff,
                        };
                        r |= b << (8 * k);
                    }
                    vec![r]
                }
                "v_cubeid_f32" | "v_cubesc_f32" | "v_cubetc_f32" | "v_cubema_f32" => {
                    let (x, y, z) = (f(0), f(1), f(2));
                    let (ax, ay, az) = (x.abs(), y.abs(), z.abs());
                    let r = if az >= ax && az >= ay {
                        match n {
                            "v_cubeid_f32" => {
                                if z < 0.0 {
                                    5.0
                                } else {
                                    4.0
                                }
                            }
                            "v_cubesc_f32" => {
                                if z < 0.0 {
                                    -x
                                } else {
                                    x
                                }
                            }
                            "v_cubetc_f32" => -y,
                            _ => 2.0 * az,
                        }
                    } else if ay >= ax {
                        match n {
                            "v_cubeid_f32" => {
                                if y < 0.0 {
                                    3.0
                                } else {
                                    2.0
                                }
                            }
                            "v_cubesc_f32" => x,
                            "v_cubetc_f32" => {
                                if y < 0.0 {
                                    -z
                                } else {
                                    z
                                }
                            }
                            _ => 2.0 * ay,
                        }
                    } else {
                        match n {
                            "v_cubeid_f32" => {
                                if x < 0.0 {
                                    1.0
                                } else {
                                    0.0
                                }
                            }
                            "v_cubesc_f32" => {
                                if x < 0.0 {
                                    z
                                } else {
                                    -z
                                }
                            }
                            "v_cubetc_f32" => -y,
                            _ => 2.0 * ax,
                        }
                    };
                    vec![Self::fout(i, r)]
                }
                "v_lshlrev_b64" | "v_ashrrev_i64" => {
                    let x = self.src(w, i, 1, 0, l) as u64 | (self.src(w, i, 1, 1, l) as u64) << 32;
                    let r = if n == "v_lshlrev_b64" {
                        x << (s(0) & 63)
                    } else {
                        ((x as i64) >> (s(0) & 63)) as u64
                    };
                    vec![r as u32, (r >> 32) as u32]
                }
                "v_mul_f16" | "v_sub_f16" | "v_subrev_f16" | "v_add_f16" | "v_min_f16"
                | "v_max_f16" => {
                    let opsel = if let Extra::Valu { op_sel, .. } = i.extra {
                        op_sel
                    } else {
                        0
                    };
                    let h = |k: usize, hi: bool| {
                        let mut x = f16_to_f32((s(k) >> if hi { 16 } else { 0 }) as u16);
                        if i.mods[k].abs {
                            x = x.abs();
                        }
                        if i.mods[k].neg {
                            x = -x;
                        }
                        x
                    };
                    let (a, b) = (h(0, opsel & 1 != 0), h(1, opsel & 2 != 0));
                    let mut r = match n {
                        "v_mul_f16" => a * b,
                        "v_sub_f16" => a - b,
                        "v_subrev_f16" => b - a,
                        "v_add_f16" => a + b,
                        "v_min_f16" => a.min(b),
                        _ => a.max(b),
                    };
                    if let Extra::Valu { omod, .. } = i.extra
                        && omod != 0
                    {
                        r *= [1.0, 2.0, 4.0, 0.5][omod as usize];
                    }
                    if matches!(i.extra, Extra::Valu { clamp: true, .. }) {
                        r = clamp01(r);
                    }
                    let hv = f32_to_f16(r) as u32;
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "f16 dst");
                    };
                    let old = w.v[idx as usize][l];
                    vec![if i.enc == Encoding::Vop3 {
                        if opsel & 8 != 0 {
                            (old & 0xffff) | hv << 16
                        } else {
                            (old & 0xffff_0000) | hv
                        }
                    } else {
                        hv
                    }]
                }
                "v_exp_f16" | "v_log_f16" | "v_sin_f16" | "v_cos_f16" | "v_floor_f16"
                | "v_ceil_f16" | "v_trunc_f16" | "v_rndne_f16" | "v_fract_f16"
                | "v_cvt_u16_f16" | "v_cvt_i16_f16" | "v_cvt_f16_u16" | "v_cvt_f16_i16"
                | "v_med3_f16" | "v_min3_f16" | "v_max3_f16" => {
                    let (opsel, clamp, omod) = match i.extra {
                        Extra::Valu {
                            op_sel,
                            clamp,
                            omod,
                            ..
                        } => (op_sel, clamp, omod),
                        _ => (0, false, 0),
                    };
                    let half = |k: usize| (s(k) >> if opsel >> k & 1 != 0 { 16 } else { 0 }) as u16;
                    let hf = |k: usize| fmod(f16_to_f32(half(k)), i.mods[k]);
                    let post = |mut r: f32| {
                        r *= [1.0, 2.0, 4.0, 0.5][omod as usize];
                        if clamp {
                            r = clamp01(r);
                        }
                        f32_to_f16(r) as u32
                    };
                    let bits = match n {
                        "v_cvt_f16_u16" => post(half(0) as f32),
                        "v_cvt_f16_i16" => post(half(0) as i16 as f32),
                        "v_cvt_u16_f16" | "v_cvt_i16_f16" => {
                            let x = hf(0);
                            let r = if x.is_nan() {
                                0
                            } else if n == "v_cvt_u16_f16" {
                                x.trunc().clamp(0.0, 65535.0) as u32
                            } else {
                                x.trunc().clamp(-32768.0, 32767.0) as i32 as u32
                            };
                            r & 0xffff
                        }
                        "v_med3_f16" | "v_min3_f16" | "v_max3_f16" => {
                            let (a, b, c) = (hf(0), hf(1), hf(2));
                            post(match n {
                                "v_min3_f16" => a.min(b).min(c),
                                "v_max3_f16" => a.max(b).max(c),
                                _ => a.min(b).max(a.max(b).min(c)),
                            })
                        }
                        _ => {
                            let x = hf(0);
                            post(match n {
                                "v_exp_f16" => x.exp2(),
                                "v_log_f16" => x.log2(),
                                "v_sin_f16" => (x * std::f32::consts::TAU).sin(),
                                "v_cos_f16" => (x * std::f32::consts::TAU).cos(),
                                "v_floor_f16" => x.floor(),
                                "v_ceil_f16" => x.ceil(),
                                "v_trunc_f16" => x.trunc(),
                                "v_rndne_f16" => x.round_ties_even(),
                                _ => (x - x.floor()).min(f32::from_bits(0x3f7f_e000)),
                            })
                        }
                    };
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "f16 dst");
                    };
                    vec![if i.enc == Encoding::Vop3 && opsel & 8 != 0 {
                        (w.v[idx as usize][l] & 0xffff) | bits << 16
                    } else {
                        bits
                    }]
                }
                "v_pk_lshrrev_b16" | "v_pk_lshlrev_b16" | "v_pk_ashrrev_i16" => {
                    let (a, b) = (self.p_src(w, i, 0, l), self.p_src(w, i, 1, l));
                    let h = |hh: u32| {
                        let sh = (a >> (16 * hh)) & 15;
                        let x = (b >> (16 * hh)) & 0xffff;
                        (match n {
                            "v_pk_lshrrev_b16" => x >> sh,
                            "v_pk_lshlrev_b16" => x << sh,
                            _ => ((x as u16 as i16 as i32) >> sh) as u32,
                        }) & 0xffff
                    };
                    vec![h(0) | h(1) << 16]
                }
                "v_cvt_f32_i32" => vec![Self::fout(i, s(0) as i32 as f32)],
                "v_cvt_f32_u32" => vec![Self::fout(i, s(0) as f32)],
                "v_cvt_u32_f32" | "v_cvt_i32_f32" => {
                    let x = f(0);
                    let r = if x.is_nan() {
                        0
                    } else if n == "v_cvt_i32_f32" {
                        x.trunc().clamp(-2147483648.0, 2147483647.0) as i32 as u32
                    } else {
                        x.trunc().clamp(0.0, 4294967295.0) as u32
                    };
                    vec![r]
                }
                "v_cvt_pk_u8_f32" => {
                    let x = f(0).round_ties_even().clamp(0.0, 255.0);
                    let sh = 8 * (s(1) & 3);
                    vec![(s(2) & !(0xff << sh)) | ((x as u32) << sh)]
                }
                "v_cvt_f16_f32" => vec![f32_to_f16(f(0)) as u32],
                "v_rcp_f16" => {
                    let x = fmod(f16_to_f32(s(0) as u16), i.mods[0]);
                    vec![f32_to_f16(1.0 / x) as u32]
                }
                "v_rsq_f16" | "v_sqrt_f16" => {
                    let x = fmod(f16_to_f32(s(0) as u16), i.mods[0]);
                    let r = if n == "v_rsq_f16" {
                        1.0 / x.sqrt()
                    } else {
                        x.sqrt()
                    };
                    vec![f32_to_f16(r) as u32]
                }
                "v_lshrrev_b16" | "v_lshlrev_b16" | "v_ashrrev_i16" => {
                    let sh = s(0) & 15;
                    let x = s(1);
                    let r = match n {
                        "v_lshrrev_b16" => (x & 0xffff) >> sh,
                        "v_lshlrev_b16" => x << sh,
                        _ => ((x as u16 as i16 as i32) >> sh) as u32,
                    };
                    vec![r & 0xffff]
                }
                "v_add_nc_u16" | "v_sub_nc_u16" | "v_mul_lo_u16" => {
                    let (opsel, clamp) = match i.extra {
                        Extra::Valu { op_sel, clamp, .. } => (op_sel, clamp),
                        _ => (0, false),
                    };
                    let a = (s(0) >> if opsel & 1 != 0 { 16 } else { 0 }) & 0xffff;
                    let b = (s(1) >> if opsel & 2 != 0 { 16 } else { 0 }) & 0xffff;
                    let r = match n {
                        "v_add_nc_u16" => {
                            if clamp {
                                (a + b).min(0xffff)
                            } else {
                                (a + b) & 0xffff
                            }
                        }
                        "v_sub_nc_u16" => {
                            if clamp {
                                a.saturating_sub(b)
                            } else {
                                a.wrapping_sub(b) & 0xffff
                            }
                        }
                        _ => a.wrapping_mul(b) & 0xffff,
                    };
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "u16 dst");
                    };
                    let old = w.v[idx as usize][l];
                    let out = if opsel & 8 != 0 {
                        (old & 0xffff) | (r << 16)
                    } else {
                        (old & 0xffff_0000) | r
                    };
                    vec![out]
                }
                "v_fmac_f16" => {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "fmac_f16");
                    };
                    let h = |k: usize| fmod(f16_to_f32(s(k) as u16), i.mods[k]);
                    let d = f16_to_f32(w.v[idx as usize][l] as u16);
                    vec![f32_to_f16(h(0).mul_add(h(1), d)) as u32]
                }
                "v_fma_f16" => {
                    let Extra::Valu { op_sel, .. } = i.extra else {
                        return unsup(i, "fma_f16");
                    };
                    let h = |k: usize| {
                        fmod(
                            f16_to_f32((s(k) >> (16 * (op_sel >> k & 1) as u32)) as u16),
                            i.mods[k],
                        )
                    };
                    let r = f32_to_f16(h(0).mul_add(h(1), h(2))) as u32;
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "fma_f16");
                    };
                    vec![if op_sel & 8 != 0 {
                        (w.v[idx as usize][l] & 0xffff) | r << 16
                    } else {
                        r
                    }]
                }
                "v_pack_b32_f16" => {
                    let Extra::Valu { op_sel, .. } = i.extra else {
                        return unsup(i, "pack");
                    };
                    let a = (s(0) >> (16 * (op_sel & 1) as u32)) & 0xffff;
                    let b = (s(1) >> (16 * (op_sel >> 1 & 1) as u32)) & 0xffff;
                    vec![a | b << 16]
                }
                // VOP3 clamp on unsigned integer add/sub saturates.
                "v_add_nc_u32" if iclamp => vec![s(0).saturating_add(s(1))],
                "v_sub_nc_u32" if iclamp => vec![s(0).saturating_sub(s(1))],
                "v_subrev_nc_u32" if iclamp => vec![s(1).saturating_sub(s(0))],
                "v_add_nc_u32" => vec![s(0).wrapping_add(s(1))],
                "v_sub_nc_u32" => vec![s(0).wrapping_sub(s(1))],
                "v_subrev_nc_u32" => vec![s(1).wrapping_sub(s(0))],
                "v_and_b32" => vec![s(0) & s(1)],
                "v_or_b32" => vec![s(0) | s(1)],
                "v_xor_b32" => vec![s(0) ^ s(1)],
                "v_xnor_b32" => vec![!(s(0) ^ s(1))],
                "v_not_b32" => vec![!s(0)],
                "v_mul_lo_u32" => vec![s(0).wrapping_mul(s(1))],
                "v_mul_hi_u32" => vec![((s(0) as u64 * s(1) as u64) >> 32) as u32],
                "v_mul_u32_u24" => vec![(s(0) & 0xff_ffff).wrapping_mul(s(1) & 0xff_ffff)],
                "v_mad_u32_u16" | "v_mad_i32_i16" => {
                    // 16-bit sources (op_sel[k] selects the high half), 32-bit addend.
                    let op_sel = if let Extra::Valu { op_sel, .. } = i.extra {
                        op_sel
                    } else {
                        0
                    };
                    let h = |k: usize| {
                        let x = s(k) >> if op_sel >> k & 1 != 0 { 16 } else { 0 };
                        if n == "v_mad_i32_i16" {
                            x as u16 as i16 as i32 as u32
                        } else {
                            x & 0xffff
                        }
                    };
                    vec![h(0).wrapping_mul(h(1)).wrapping_add(s(2))]
                }
                "v_mad_u32_u24" => vec![
                    (s(0) & 0xff_ffff)
                        .wrapping_mul(s(1) & 0xff_ffff)
                        .wrapping_add(s(2)),
                ],
                "v_lshlrev_b32" => vec![s(1) << (s(0) & 31)],
                "v_lshrrev_b32" => vec![s(1) >> (s(0) & 31)],
                "v_ashrrev_i32" => vec![((s(1) as i32) >> (s(0) & 31)) as u32],
                "v_lshrrev_b64" => {
                    let x = self.src(w, i, 1, 0, l) as u64 | (self.src(w, i, 1, 1, l) as u64) << 32;
                    let r = x >> (s(0) & 63);
                    vec![r as u32, (r >> 32) as u32]
                }
                "v_lshl_add_u32" => vec![(s(0) << (s(1) & 31)).wrapping_add(s(2))],
                "v_add_lshl_u32" => vec![s(0).wrapping_add(s(1)) << (s(2) & 31)],
                "v_lshl_or_b32" => vec![(s(0) << (s(1) & 31)) | s(2)],
                "v_and_or_b32" => vec![(s(0) & s(1)) | s(2)],
                "v_or3_b32" => vec![s(0) | s(1) | s(2)],
                "v_add3_u32" => vec![s(0).wrapping_add(s(1)).wrapping_add(s(2))],
                "v_min_u32" => vec![s(0).min(s(1))],
                "v_max_u32" => vec![s(0).max(s(1))],
                "v_min_i32" => vec![(s(0) as i32).min(s(1) as i32) as u32],
                "v_max_i32" => vec![(s(0) as i32).max(s(1) as i32) as u32],
                "v_med3_i32" => {
                    let (a, b, c) = (s(0) as i32, s(1) as i32, s(2) as i32);
                    vec![a.min(b).max(a.max(b).min(c)) as u32]
                }
                "v_bfe_u32" | "v_bfe_i32" => {
                    vec![bfe(s(0), s(1) & 31, s(2) & 31, n == "v_bfe_i32")]
                }
                "v_cndmask_b32" => {
                    let m = |k: usize, x: u32| {
                        if i.mods[k].abs || i.mods[k].neg {
                            fmod(f32::from_bits(x), i.mods[k]).to_bits()
                        } else {
                            x
                        }
                    };
                    let (a, b) = (m(0, s(0)), m(1, s(1)));
                    vec![if self.mask_bit(w, &i.src[2], l) { b } else { a }]
                }
                "v_add_co_ci_u32" | "v_add_co_u32" | "v_sub_co_ci_u32" | "v_subrev_co_ci_u32"
                | "v_sub_co_u32" | "v_subrev_co_u32" => {
                    let (mut a, mut b) = (s(0) as u64, s(1) as u64);
                    if n.starts_with("v_subrev") {
                        std::mem::swap(&mut a, &mut b);
                    }
                    let ci = if matches!(n, "v_add_co_u32" | "v_sub_co_u32" | "v_subrev_co_u32") {
                        0
                    } else {
                        self.mask_bit(w, &i.src[2], l) as u64
                    };
                    let (r, co) = if n.starts_with("v_add") {
                        let s = a + b + ci;
                        (s as u32, s > 0xffff_ffff)
                    } else {
                        (a.wrapping_sub(b + ci) as u32, a < b + ci)
                    };
                    // VOP3 clamp saturates the result (the carry is unchanged).
                    let r = match (iclamp, co, n.starts_with("v_add")) {
                        (true, true, true) => u32::MAX,
                        (true, true, false) => 0,
                        _ => r,
                    };
                    if co {
                        carry |= 1 << l;
                    }
                    vec![r]
                }
                "v_mbcnt_lo_u32_b32" => {
                    let m = if l >= 32 {
                        u32::MAX
                    } else {
                        ((1u64 << l) - 1) as u32
                    };
                    vec![(s(0) & m).count_ones().wrapping_add(s(1))]
                }
                "v_mbcnt_hi_u32_b32" => {
                    let m = if l < 32 {
                        0
                    } else {
                        ((1u64 << (l - 32)) - 1) as u32
                    };
                    vec![(s(0) & m).count_ones().wrapping_add(s(1))]
                }
                "v_writelane_b32" => {
                    let lane = s(1) as usize & (ws - 1);
                    if lane != l {
                        continue;
                    }
                    vec![s(0)]
                }
                "v_permlanex16_b32" | "v_permlane16_b32" => {
                    let Extra::Valu { op_sel, .. } = i.extra else {
                        return unsup(i, "permlane");
                    };
                    let Operand::Vreg { idx, .. } = i.src[0] else {
                        return unsup(i, "permlane");
                    };
                    let r = l & 15;
                    let sel = if r < 8 { s(1) } else { s(2) };
                    let nib = (sel >> (4 * (r & 7))) & 15;
                    let row = if n == "v_permlanex16_b32" {
                        (l & 16) ^ 16
                    } else {
                        l & 16
                    };
                    let src = (l & !31) + row + nib as usize;
                    let (fi, bc) = (op_sel & 1 != 0, op_sel & 2 != 0);
                    let valid = fi || self.active(w, src);
                    let snap = snapshot.as_ref().unwrap();
                    if !valid && !bc {
                        continue;
                    }
                    vec![if valid { snap[idx as usize][src] } else { 0 }]
                }
                "v_swap_b32" => {
                    let Operand::Vreg { idx: a, .. } = i.dst[0] else {
                        return unsup(i, "swap");
                    };
                    let Operand::Vreg { idx: b, .. } = i.src[0] else {
                        return unsup(i, "swap");
                    };
                    let (va, vb) = (w.v[a as usize][l], w.v[b as usize][l]);
                    results.push((l, vec![vb, va, u32::MAX]));
                    continue;
                }
                "v_dot4c_i32_i8" | "v_dot4_i32_i8" => {
                    let (a, b, c) = if n == "v_dot4c_i32_i8" {
                        let Operand::Vreg { idx, .. } = i.dst[0] else {
                            return unsup(i, "dot4c");
                        };
                        (s(0), s(1), w.v[idx as usize][l])
                    } else {
                        (self.p_src(w, i, 0, l), self.p_src(w, i, 1, l), s(2))
                    };
                    let mut sum = c as i32 as i64;
                    for k in 0..4 {
                        sum += ((a >> (8 * k)) as i8 as i64) * ((b >> (8 * k)) as i8 as i64);
                    }
                    let clamp = matches!(i.extra, Extra::Vop3p { clamp: true, .. });
                    vec![if clamp {
                        sum.clamp(i32::MIN as i64, i32::MAX as i64) as i32 as u32
                    } else {
                        sum as u32
                    }]
                }
                "v_pk_mul_f16" | "v_pk_add_f16" | "v_pk_min_f16" | "v_pk_max_f16"
                | "v_pk_fma_f16" | "v_pk_fmac_f16" => {
                    let nsrc = if n == "v_pk_fma_f16" { 3 } else { 2 };
                    let (neg_lo, neg_hi, clamp) = if let Extra::Vop3p {
                        neg_lo,
                        neg_hi,
                        clamp,
                        ..
                    } = i.extra
                    {
                        (neg_lo, neg_hi, clamp)
                    } else {
                        (0, 0, false)
                    };
                    let mut out = 0u32;
                    for hh in 0..2 {
                        let mut v = vec![];
                        for k in 0..nsrc {
                            let x = if n == "v_pk_fmac_f16" {
                                s(k)
                            } else {
                                self.p_src(w, i, k, l)
                            };
                            let mut y = f16_to_f32((x >> (16 * hh)) as u16);
                            if (if hh == 0 { neg_lo } else { neg_hi }) >> k & 1 != 0 {
                                y = -y;
                            }
                            v.push(y);
                        }
                        if n == "v_pk_fmac_f16" {
                            let Operand::Vreg { idx, .. } = i.dst[0] else {
                                return unsup(i, "pk_fmac");
                            };
                            v.push(f16_to_f32((w.v[idx as usize][l] >> (16 * hh)) as u16));
                        }
                        let mut r = match n {
                            "v_pk_mul_f16" => v[0] * v[1],
                            "v_pk_add_f16" => v[0] + v[1],
                            "v_pk_min_f16" => v[0].min(v[1]),
                            "v_pk_max_f16" => v[0].max(v[1]),
                            _ => v[0].mul_add(v[1], v[2]),
                        };
                        if clamp {
                            r = r.clamp(0.0, 1.0);
                        }
                        out |= (f32_to_f16(r) as u32) << (16 * hh);
                    }
                    vec![out]
                }
                "v_pk_add_u16" | "v_pk_sub_u16" => {
                    let (a, b) = (self.p_src(w, i, 0, l), self.p_src(w, i, 1, l));
                    let clamp = matches!(i.extra, Extra::Vop3p { clamp: true, .. });
                    let mut out = 0u32;
                    for hh in 0..2 {
                        let (x, y) = ((a >> (16 * hh)) & 0xffff, (b >> (16 * hh)) & 0xffff);
                        let r = if n == "v_pk_add_u16" {
                            if clamp { (x + y).min(0xffff) } else { x + y }
                        } else if clamp {
                            x.saturating_sub(y)
                        } else {
                            x.wrapping_sub(y)
                        };
                        out |= (r & 0xffff) << (16 * hh);
                    }
                    vec![out]
                }
                "v_fma_mix_f32" | "v_fma_mixlo_f16" | "v_fma_mixhi_f16" => {
                    let Extra::Vop3p {
                        op_sel,
                        op_sel_hi,
                        clamp,
                        ..
                    } = i.extra
                    else {
                        return unsup(i, "fma_mix");
                    };
                    let v = |k: usize| {
                        let is16 = op_sel_hi >> k & 1 != 0;
                        let x = self.cval(w, &i.src[k], 0, l, is16);
                        let y = if is16 {
                            f16_to_f32((x >> (16 * (op_sel >> k & 1) as u32)) as u16)
                        } else {
                            ftz(f32::from_bits(x))
                        };
                        ftz(fmod(y, i.mods[k]))
                    };
                    let mut r = ftz(v(0).mul_add(v(1), v(2)));
                    if clamp {
                        r = r.clamp(0.0, 1.0);
                    }
                    if n == "v_fma_mix_f32" {
                        vec![r.to_bits()]
                    } else {
                        let Operand::Vreg { idx, .. } = i.dst[0] else {
                            return unsup(i, "fma_mix dst");
                        };
                        let old = w.v[idx as usize][l];
                        let h = f32_to_f16(r) as u32;
                        vec![if n == "v_fma_mixhi_f16" {
                            (old & 0xffff) | h << 16
                        } else {
                            (old & 0xffff_0000) | h
                        }]
                    }
                }
                _ => return unsup(i, "VALU"),
            };
            results.push((l, out));
        }
        for (l, out) in results {
            if n == "v_swap_b32" {
                let Operand::Vreg { idx: a, .. } = i.dst[0] else {
                    unreachable!()
                };
                let Operand::Vreg { idx: b, .. } = i.src[0] else {
                    unreachable!()
                };
                w.v[a as usize][l] = out[0];
                w.v[b as usize][l] = out[1];
                continue;
            }
            for (k, v) in out.into_iter().enumerate() {
                self.wr_dst(w, i, k, l, v);
            }
        }
        if carry_op {
            let d = i.dst[1];
            self.set_mask(w, &d, carry);
        }
        Ok(())
    }

    fn vcmp(&self, w: &Wave, i: &Instruction, l: usize) -> R<bool> {
        let body = i
            .name
            .trim_start_matches("v_cmpx_")
            .trim_start_matches("v_cmp_");
        let (cc, ty) = body.split_once('_').unwrap_or((body, ""));
        if cc == "class" && ty == "f64" {
            // The f32 bit test below would read the low dword only.
            return unsup(i, "f64 compare");
        }
        if cc == "class" {
            let x = self.src(w, i, 0, 0, l);
            let m = self.src(w, i, 1, 0, l);
            let (neg, e, mant, emax, qb) = if ty == "f16" {
                let x = x & 0xffff;
                (x >> 15 != 0, x >> 10 & 0x1f, x & 0x3ff, 0x1f, 1 << 9)
            } else {
                (x >> 31 != 0, x >> 23 & 0xff, x & 0x7f_ffff, 0xff, 1 << 22)
            };
            let class = if e == emax && mant != 0 {
                if mant & qb != 0 { 1 } else { 0 }
            } else if e == emax {
                if neg { 2 } else { 9 }
            } else if e == 0 && mant == 0 {
                if neg { 5 } else { 6 }
            } else if e == 0 {
                if neg { 4 } else { 7 }
            } else if neg {
                3
            } else {
                8
            };
            return Ok(m >> class & 1 != 0);
        }
        if ty == "u64" || ty == "i64" {
            let a = self.src(w, i, 0, 0, l) as u64 | (self.src(w, i, 0, 1, l) as u64) << 32;
            let b = self.src(w, i, 1, 0, l) as u64 | (self.src(w, i, 1, 1, l) as u64) << 32;
            let (sa, sb) = (a as i64, b as i64);
            let sg = ty == "i64";
            return Ok(match cc {
                "eq" => a == b,
                "ne" | "lg" => a != b,
                "lt" => {
                    if sg {
                        sa < sb
                    } else {
                        a < b
                    }
                }
                "le" => {
                    if sg {
                        sa <= sb
                    } else {
                        a <= b
                    }
                }
                "gt" => {
                    if sg {
                        sa > sb
                    } else {
                        a > b
                    }
                }
                "ge" => {
                    if sg {
                        sa >= sb
                    } else {
                        a >= b
                    }
                }
                _ => return unsup(i, "64-bit compare"),
            });
        }
        if ty == "f32" || ty == "f16" {
            let (a, b) = if ty == "f16" {
                let h = |k: usize| {
                    let mut x = f16_to_f32(self.src(w, i, k, 0, l) as u16);
                    if i.mods[k].abs {
                        x = x.abs();
                    }
                    if i.mods[k].neg {
                        x = -x;
                    }
                    x
                };
                (h(0), h(1))
            } else {
                (self.fsrc(w, i, 0, l), self.fsrc(w, i, 1, l))
            };
            let un = a.is_nan() || b.is_nan();
            return Ok(match cc {
                "nge" => un || a < b,
                "ngt" => un || a <= b,
                "nle" => un || a > b,
                "nlt" => un || a >= b,
                "nlg" => un || a == b,
                "tru" => true,
                "f" => false,
                "lt" => a < b,
                "le" => a <= b,
                "gt" => a > b,
                "ge" => a >= b,
                "eq" => a == b,
                // Ordered not-equal: false when either operand is NaN.
                "lg" => a
                    .partial_cmp(&b)
                    .is_some_and(|o| o != std::cmp::Ordering::Equal),
                "neq" => !(a == b),
                "u" => a.is_nan() || b.is_nan(),
                "o" => !(a.is_nan() || b.is_nan()),
                _ => return unsup(i, "fcmp"),
            });
        }
        let (mut a, mut b) = (self.src(w, i, 0, 0, l), self.src(w, i, 1, 0, l));
        if ty == "i16" || ty == "u16" {
            let opsel = match i.extra {
                Extra::Valu { op_sel, .. } => op_sel,
                _ => 0,
            };
            let half = |x: u32, k: u32| (x >> if opsel >> k & 1 != 0 { 16 } else { 0 }) as u16;
            let (ha, hb) = (half(a, 0), half(b, 1));
            (a, b) = if ty == "i16" {
                (ha as i16 as i32 as u32, hb as i16 as i32 as u32)
            } else {
                (ha as u32, hb as u32)
            };
        } else if !matches!(ty, "i32" | "u32") {
            return unsup(i, "compare type");
        }
        let (sa, sb) = (a as i32, b as i32);
        let s = ty == "i32" || ty == "i16";
        Ok(match cc {
            "eq" => a == b,
            "ne" | "lg" => a != b,
            "lt" => {
                if s {
                    sa < sb
                } else {
                    a < b
                }
            }
            "le" => {
                if s {
                    sa <= sb
                } else {
                    a <= b
                }
            }
            "gt" => {
                if s {
                    sa > sb
                } else {
                    a > b
                }
            }
            "ge" => {
                if s {
                    sa >= sb
                } else {
                    a >= b
                }
            }
            "f" => false,
            "t" => true,
            _ => return unsup(i, "icmp"),
        })
    }
}

/// Sampler the host binds into unused sampler-heap slots (`vkexec.c`
/// `g.default_sampler`: point filters, clamp to edge).
fn host_default_sampler() -> SamplerDesc {
    SamplerDesc {
        words: [0; 4],
        address: [2, 2, 2],
        mag_linear: false,
        min_linear: false,
        mip: 0,
        force_unnormalized: false,
    }
}

/// Wraps one texel coordinate per `SQ_TEX_CLAMP_*` (0 WRAP, 1 MIRROR,
/// 2 CLAMP_LAST_TEXEL, 3 MIRROR_ONCE_LAST_TEXEL). Border modes 4..=7 are
/// rejected before calling `sample_bilinear`.
fn wrap_texel(i: i64, size: u32, mode: u8) -> u32 {
    let n = size as i64;
    let w = match mode {
        // SQ_TEX_WRAP
        0 => i.rem_euclid(n),
        // SQ_TEX_MIRROR
        1 => {
            let r = i.rem_euclid(2 * n);
            if r < n { r } else { 2 * n - 1 - r }
        }
        // SQ_TEX_CLAMP_LAST_TEXEL
        2 => i.clamp(0, n - 1),
        // SQ_TEX_MIRROR_ONCE_LAST_TEXEL
        3 => {
            let m = if i >= 0 { i } else { -(1 + i) };
            m.clamp(0, n - 1)
        }
        _ => i.clamp(0, n - 1),
    };
    w as u32
}

/// Bilinear or point sample at LOD 0, honouring `SamplerDesc::address` per
/// active 2D axis (modes 0..=3) and `SamplerDesc::force_unnormalized`.
fn sample_bilinear(img: &Image, u: f32, v: f32, s: &SamplerDesc) -> [f32; 4] {
    let (w, h) = (img.width as f32, img.height as f32);
    let (su, sv) = if s.force_unnormalized {
        (u, v)
    } else {
        (u * w, v * h)
    };
    let fetch = |x: i64, y: i64| {
        let x = wrap_texel(x, img.width, s.address[0]);
        let y = wrap_texel(y, img.height, s.address[1]);
        img.float[(y * img.width + x) as usize]
    };
    if !s.mag_linear {
        return fetch(su.floor() as i64, sv.floor() as i64);
    }
    let (x, y) = (su - 0.5, sv - 0.5);
    let (x0, y0) = (x.floor(), y.floor());
    let (fx, fy) = (x - x0, y - y0);
    let (x0, y0) = (x0 as i64, y0 as i64);
    let (a, b, c, d) = (
        fetch(x0, y0),
        fetch(x0 + 1, y0),
        fetch(x0, y0 + 1),
        fetch(x0 + 1, y0 + 1),
    );
    let mut o = [0.0; 4];
    for k in 0..4 {
        let top = a[k] + (b[k] - a[k]) * fx;
        let bot = c[k] + (d[k] - c[k]) * fx;
        o[k] = top + (bot - top) * fy;
    }
    o
}

/// f32 -> f16 bits, round to nearest even (handles subnormals, inf, NaN).
/// Output clamp to [0, 1]; NaN gives 0 (RSRC1 DX10_CLAMP, set by title
/// programs) and -0 gives +0 (D3D saturate), as the emitter's `NClamp`.
fn clamp01(x: f32) -> f32 {
    if x.is_nan() {
        0.0
    } else {
        x.clamp(0.0, 1.0) + 0.0
    }
}

/// f32 -> f16 rounding toward zero (`v_cvt_pkrtz_f16_f32`): a finite value
/// past the f16 range gives the largest finite f16, not Inf.
pub fn f32_to_f16_rtz(x: f32) -> u16 {
    let h = f32_to_f16(x);
    if !x.is_nan() && f16_to_f32(h).abs() > x.abs() {
        h - 1
    } else {
        h
    }
}

pub fn f32_to_f16(x: f32) -> u16 {
    let b = x.to_bits();
    let sign = ((b >> 16) & 0x8000) as u16;
    let exp = ((b >> 23) & 0xff) as i32;
    let man = b & 0x7f_ffff;
    if exp == 0xff {
        return sign
            | 0x7c00
            | if man != 0 {
                0x200 | (man >> 13) as u16
            } else {
                0
            };
    }
    let e = exp - 127 + 15;
    if e >= 0x1f {
        return sign | 0x7c00;
    }
    if e <= 0 {
        if e < -10 {
            return sign;
        }
        let m = man | 0x80_0000;
        let shift = (14 - e) as u32;
        let half = 1u32 << (shift - 1);
        let rem = m & ((1 << shift) - 1);
        let mut r = m >> shift;
        if rem > half || (rem == half && r & 1 == 1) {
            r += 1;
        }
        return sign | r as u16;
    }
    let mut r = ((e as u32) << 10) | (man >> 13);
    let rem = man & 0x1fff;
    if rem > 0x1000 || (rem == 0x1000 && r & 1 == 1) {
        r += 1;
    }
    sign | r as u16
}

/// f16 bits -> f32 (exact).
pub fn f16_to_f32(h: u16) -> f32 {
    let sign = ((h & 0x8000) as u32) << 16;
    let exp = ((h >> 10) & 0x1f) as u32;
    let man = (h & 0x3ff) as u32;
    let bits = if exp == 0 {
        if man == 0 {
            sign
        } else {
            let mut e = 127 - 15 + 1;
            let mut m = man;
            while m & 0x400 == 0 {
                m <<= 1;
                e -= 1;
            }
            sign | (e << 23) | ((m & 0x3ff) << 13)
        }
    } else if exp == 0x1f {
        sign | 0x7f80_0000 | (man << 13)
    } else {
        sign | ((exp + 127 - 15) << 23) | (man << 13)
    };
    f32::from_bits(bits)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn half_conversions_round_trip_and_round_to_nearest_even() {
        for h in 0u16..=0xffff {
            let f = f16_to_f32(h);
            if f.is_nan() {
                continue;
            }
            assert_eq!(f32_to_f16(f), h, "{h:#x}");
        }
        assert_eq!(f32_to_f16(1.0 + 1.0 / 2048.0), 0x3c00); // tie -> even
        assert_eq!(f32_to_f16(1.0 + 3.0 / 2048.0), 0x3c02);
        assert_eq!(f32_to_f16(65520.0), 0x7c00);
        assert_eq!(f32_to_f16(1e-10), 0);
    }

    #[test]
    fn f16_round_toward_zero() {
        // 1 + 2^-11 + 2^-12 rounds up to nearest, down toward zero.
        let x = f32::from_bits(0x3f80_3000);
        assert_eq!(f32_to_f16(x), 0x3c02);
        assert_eq!(f32_to_f16_rtz(x), 0x3c01);
        assert_eq!(f32_to_f16_rtz(-x), 0xbc01);
        // Finite overflow saturates; Inf and NaN stay.
        assert_eq!(f32_to_f16_rtz(1.0e6), 0x7bff);
        assert_eq!(f32_to_f16_rtz(-65520.0), 0xfbff);
        assert_eq!(f32_to_f16_rtz(f32::INFINITY), 0x7c00);
        assert!(f32_to_f16_rtz(f32::NAN) & 0x7fff > 0x7c00);
        assert_eq!(clamp01(f32::NAN), 0.0);
    }

    #[test]
    fn bitfield_helpers() {
        assert_eq!(bfe(0xf0, 4, 4, false), 0xf);
        assert_eq!(bfe(0xf0, 4, 4, true), u32::MAX);
        assert_eq!(bfe(0x1234_5678, 0, 32, false), 0x1234_5678);
        assert_eq!(sext_sel(0x8000_0000, 5, true), 0xffff_8000);
        assert_eq!(ftz(f32::from_bits(1)), 0.0);
    }
}
