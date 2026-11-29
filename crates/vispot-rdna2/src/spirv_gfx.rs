//! Graphics stages (vertex / pixel) of the SPIR-V emitter.
//!
//! * VS: hardware VGPR inputs v0 = VertexIndex, v3 = InstanceIndex - BaseInstance.
//!   The fetch-shader call ([`crate::translator::VERTEX_FETCH`]) writes each
//!   FSSM fetch record's VGPRs from a vertex input at `Location = signature
//!   register`. `exp pos0` -> Position, `pos1/pos2` -> Clip/CullDistance,
//!   `exp paramN` -> output `Location = register of param N`.
//! * PS: VGPR inputs follow `SPI_PS_INPUT_ENA` packing; `v_interp_*` reads the
//!   input variable of the attribute slot (`Location = signature register`)
//!   whose decoration (smooth / noperspective / centroid / sample / flat)
//!   comes from the I/J VGPR pair the code uses. `exp mrtN` -> output
//!   `Location N`; `exp mrtz` x -> FragDepth. A final `exp .. done vm`
//!   demotes lanes outside EXEC (discard).

use super::*;
use crate::fssm::{FetchRecord, ParamKind};
use crate::sig::{CompType, Element, sv};
use crate::translator::{GraphicsStage, Stage};

/// Scalar class of an interface variable.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum IoType {
    Float,
    Uint,
    Sint,
}

/// Interpolation of a PS input.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Interp {
    Smooth,
    NoPerspective,
    Flat,
}

/// Where an interface variable sits, for pipeline construction (d3d12_xs).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum IoKind {
    /// Vertex attribute (`VkVertexInputAttributeDescription::location`).
    VertexInput,
    VertexOutput,
    PixelInput,
    /// Colour attachment `location`.
    PixelOutput,
}

/// One user-defined interface variable of a translated graphics stage.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct IoVar {
    pub kind: IoKind,
    pub location: u32,
    /// Components the shader reads/writes (bit mask, xyzw).
    pub mask: u8,
    pub ty: IoType,
    pub interp: Interp,
    pub centroid: bool,
    pub sample: bool,
}

impl IoVar {
    /// Compact text form for the cache metadata.
    pub fn encode(&self) -> String {
        let k = match self.kind {
            IoKind::VertexInput => 0,
            IoKind::VertexOutput => 1,
            IoKind::PixelInput => 2,
            IoKind::PixelOutput => 3,
        };
        let t = match self.ty {
            IoType::Float => 0,
            IoType::Uint => 1,
            IoType::Sint => 2,
        };
        let i = match self.interp {
            Interp::Smooth => 0,
            Interp::NoPerspective => 1,
            Interp::Flat => 2,
        };
        format!(
            "{k},{},{},{t},{i},{},{}",
            self.location, self.mask, self.centroid as u8, self.sample as u8
        )
    }

    pub fn decode(s: &str) -> Option<Self> {
        let n: Vec<u32> = s
            .split(',')
            .map(|x| x.parse().ok())
            .collect::<Option<_>>()?;
        if n.len() != 7 {
            return None;
        }
        Some(IoVar {
            kind: [
                IoKind::VertexInput,
                IoKind::VertexOutput,
                IoKind::PixelInput,
                IoKind::PixelOutput,
            ]
            .get(n[0] as usize)
            .copied()?,
            location: n[1],
            mask: n[2] as u8,
            ty: [IoType::Float, IoType::Uint, IoType::Sint]
                .get(n[3] as usize)
                .copied()?,
            interp: [Interp::Smooth, Interp::NoPerspective, Interp::Flat]
                .get(n[4] as usize)
                .copied()?,
            centroid: n[5] != 0,
            sample: n[6] != 0,
        })
    }
}

/// Interface variables of a graphics stage.
pub(super) struct Gfx {
    pub stage: Stage,
    pub iface: Vec<Word>,
    pub io: Vec<IoVar>,
    /// VS: fetch record -> (input variable, component type).
    pub fetch: Vec<(FetchRecord, Word, IoType)>,
    pub position: Word,
    /// (variable, array length) of ClipDistance / CullDistance.
    pub clip: Option<(Word, u32)>,
    pub cull: Option<(Word, u32)>,
    /// VS param index -> per-component (scalar output variable, type).
    pub params: HashMap<u8, [Option<(Word, IoType)>; 4]>,
    /// PS (attribute slot, channel) -> (scalar input variable, type).
    pub slots: HashMap<(u8, u8), (Word, IoType)>,
    /// PS MRT index -> (output variable, type).
    pub mrt: HashMap<u8, (Word, IoType)>,
    pub depth: Option<Word>,
    pub uses_demote: bool,
    /// Mesh: declared (max vertices, max primitives), primitive index and
    /// cull outputs. Vertex outputs (`position`, `clip`, `cull`, `params`)
    /// are then arrays indexed by the exporting lane.
    pub mesh_max: (u32, u32),
    /// Mesh: `SetMeshOutputsEXT` counts, the maxima clamped to the host
    /// group's hardware threads (no lane can export past them).
    pub mesh_count: (u32, u32),
    pub prim_idx: Word,
    pub prim_cull: Word,
}

pub(super) use crate::fssm::{ps_vgpr_count, ps_vgpr_layout};

fn io_type(c: CompType) -> IoType {
    match c {
        CompType::U32 => IoType::Uint,
        CompType::I32 => IoType::Sint,
        _ => IoType::Float,
    }
}

/// Component type of signature register `reg` (all its elements must agree).
fn reg_type(sig: &[Element], reg: u32) -> Result<IoType, String> {
    let mut t = None;
    for e in sig
        .iter()
        .filter(|e| e.register == reg && e.system_value == sv::UNDEFINED)
    {
        let x = io_type(e.comp);
        if t.is_some_and(|y| y != x) {
            return Err(format!("signature register {reg} mixes component types"));
        }
        t = Some(x);
    }
    Ok(t.unwrap_or(IoType::Float))
}

impl<'a> E<'a> {
    fn io_vec_ty(&mut self, t: IoType) -> Word {
        match t {
            IoType::Float => self.t.v4f32,
            IoType::Uint => self.t.v4u32,
            IoType::Sint => {
                let i = self.t.i32;
                self.b.type_vector(i, 4)
            }
        }
    }

    fn io_scalar_ty(&self, t: IoType) -> Word {
        match t {
            IoType::Float => self.t.f32,
            IoType::Uint => self.t.u32,
            IoType::Sint => self.t.i32,
        }
    }

    /// A module-scope `OpVariable` (rspirv would place it in the current block).
    fn global_var(&mut self, ptr_ty: Word, sc: StorageClass) -> Word {
        let id = self.b.id();
        let inst = SInst::new(
            Op::Variable,
            Some(ptr_ty),
            Some(id),
            vec![SOp::StorageClass(sc)],
        );
        self.b.module_mut().types_global_values.push(inst);
        id
    }

    fn io_var(&mut self, sc: StorageClass, t: IoType, location: u32) -> Word {
        let vt = self.io_vec_ty(t);
        let p = self.b.type_pointer(None, sc, vt);
        let v = self.global_var(p, sc);
        self.b
            .decorate(v, Decoration::Location, [SOp::LiteralBit32(location)]);
        v
    }

    /// Scalar interface variable at (`location`, `component`).
    fn io_scalar_var(
        &mut self,
        sc: StorageClass,
        t: IoType,
        location: u32,
        component: u32,
    ) -> Word {
        let st = self.io_scalar_ty(t);
        let p = self.b.type_pointer(None, sc, st);
        let v = self.global_var(p, sc);
        self.b
            .decorate(v, Decoration::Location, [SOp::LiteralBit32(location)]);
        if component != 0 {
            self.b
                .decorate(v, Decoration::Component, [SOp::LiteralBit32(component)]);
        }
        v
    }

    fn builtin_var(&mut self, sc: StorageClass, ty: Word, bi: BuiltIn) -> Word {
        let p = self.b.type_pointer(None, sc, ty);
        let v = self.global_var(p, sc);
        self.b.decorate(v, Decoration::BuiltIn, [SOp::BuiltIn(bi)]);
        v
    }

    /// Creates the stage interface and initialises the input VGPRs. Called in
    /// the entry block after register initialisation.
    pub(super) fn gfx_setup(&mut self, g: &GraphicsStage) -> R<()> {
        let mut gx = Gfx {
            stage: g.stage,
            iface: vec![],
            io: vec![],
            fetch: vec![],
            position: 0,
            clip: None,
            cull: None,
            params: HashMap::new(),
            slots: HashMap::new(),
            mrt: HashMap::new(),
            depth: None,
            uses_demote: false,
            mesh_max: (0, 0),
            mesh_count: (0, 0),
            prim_idx: 0,
            prim_cull: 0,
        };
        let bad = |what: String| EmitError::Unsupported { offset: 0, what };
        match g.stage {
            Stage::Vertex => {
                let vs = g.vs.clone().unwrap_or_default();
                // Hardware VGPRs: v0 VertexID, v3 InstanceID.
                let i32t = self.t.i32;
                let vi = self.builtin_var(StorageClass::Input, i32t, BuiltIn::VertexIndex);
                let ii = self.builtin_var(StorageClass::Input, i32t, BuiltIn::InstanceIndex);
                let bi = self.builtin_var(StorageClass::Input, i32t, BuiltIn::BaseInstance);
                gx.iface.extend([vi, ii, bi]);
                let v = self.b.load(i32t, None, vi, None, vec![]).map_err(berr)?;
                let v = self.bc_u(v)?;
                self.st(self.v[0][0], v)?;
                let i = self.b.load(i32t, None, ii, None, vec![]).map_err(berr)?;
                let b0 = self.b.load(i32t, None, bi, None, vec![]).map_err(berr)?;
                let rel = self.b.i_sub(i32t, None, i, b0).map_err(berr)?;
                let rel = self.bc_u(rel)?;
                if self.v[0].len() > 3 {
                    self.st(self.v[0][3], rel)?;
                }
                for f in &vs.fetch {
                    let t = reg_type(&g.inputs, f.reg as u32).map_err(bad)?;
                    let var = self.io_var(StorageClass::Input, t, f.reg as u32);
                    gx.iface.push(var);
                    gx.io.push(IoVar {
                        kind: IoKind::VertexInput,
                        location: f.reg as u32,
                        mask: f.mask,
                        ty: t,
                        interp: Interp::Smooth,
                        centroid: false,
                        sample: false,
                    });
                    gx.fetch.push((*f, var, t));
                }
                let v4 = self.t.v4f32;
                gx.position = self.builtin_var(StorageClass::Output, v4, BuiltIn::Position);
                gx.iface.push(gx.position);
                let ncomp = |svv: u32| -> u32 {
                    g.outputs
                        .iter()
                        .filter(|e| e.system_value == svv)
                        .map(|e| e.mask.count_ones())
                        .sum()
                };
                for (svv, bi, slot) in [
                    (sv::CLIP_DISTANCE, BuiltIn::ClipDistance, 0),
                    (sv::CULL_DISTANCE, BuiltIn::CullDistance, 1),
                ] {
                    let n = ncomp(svv);
                    if n == 0 {
                        continue;
                    }
                    let f32t = self.t.f32;
                    let cn = self.u(n);
                    let arr = self.b.type_array(f32t, cn);
                    let var = self.builtin_var(StorageClass::Output, arr, bi);
                    gx.iface.push(var);
                    if slot == 0 {
                        gx.clip = Some((var, n));
                    } else {
                        gx.cull = Some((var, n));
                    }
                }
                if g.outputs.iter().any(|e| {
                    !matches!(
                        e.system_value,
                        sv::UNDEFINED | sv::POSITION | sv::CLIP_DISTANCE | sv::CULL_DISTANCE
                    )
                }) {
                    return Err(bad(
                        "VS system-value output other than position/clip/cull".into()
                    ));
                }
                let mut out_vars: HashMap<(u8, u32), Word> = HashMap::new();
                for p in &vs.params {
                    if let ParamKind::Other(k) = p.kind {
                        return Err(bad(format!("VS param kind {k}")));
                    }
                    let mut comps = [None; 4];
                    for c in 0..4u32 {
                        let Some(e) = g
                            .outputs
                            .iter()
                            .find(|e| e.register == p.reg as u32 && e.mask >> c & 1 != 0)
                        else {
                            continue;
                        };
                        let t = io_type(e.comp);
                        // Params sharing a register share its variables.
                        let var = match out_vars.get(&(p.reg, c)) {
                            Some(&v) => v,
                            None => {
                                let v =
                                    self.io_scalar_var(StorageClass::Output, t, p.reg as u32, c);
                                out_vars.insert((p.reg, c), v);
                                gx.iface.push(v);
                                gx.io.push(IoVar {
                                    kind: IoKind::VertexOutput,
                                    location: p.reg as u32,
                                    mask: 1 << c,
                                    ty: t,
                                    interp: Interp::Smooth,
                                    centroid: false,
                                    sample: false,
                                });
                                v
                            }
                        };
                        comps[c as usize] = Some((var, t));
                    }
                    gx.params.insert(p.param, comps);
                }
            }
            Stage::Mesh => self.mesh_setup(g, &mut gx)?,
            Stage::Pixel => {
                let ps = g.ps.clone().unwrap_or_default();
                let lay = ps_vgpr_layout(ps.input_ena);
                // Interpolation per slot from the I/J VGPRs used; channels read.
                let mut mode: HashMap<u8, (Interp, bool, bool)> = HashMap::new();
                let mut used: Vec<(u8, u8)> = vec![];
                for i in &self.fe.insts {
                    let Extra::Vintrp { attr, chan, .. } = i.extra else {
                        continue;
                    };
                    if !used.contains(&(attr, chan)) {
                        used.push((attr, chan));
                    }
                    let m = if i.name == "v_interp_mov_f32" {
                        (Interp::Flat, false, false)
                    } else {
                        let Some(Operand::Vreg { idx, .. }) = i.src.first() else {
                            continue;
                        };
                        let ij = *idx as u32;
                        let field = (0..7)
                            .find(|&b| lay[b].is_some_and(|base| ij == base || ij == base + 1))
                            .ok_or_else(|| {
                                bad(format!(
                                    "v_interp with I/J v{ij} outside the barycentric inputs"
                                ))
                            })?;
                        match field {
                            0 => (Interp::Smooth, false, true),
                            1 => (Interp::Smooth, false, false),
                            2 => (Interp::Smooth, true, false),
                            4 => (Interp::NoPerspective, false, true),
                            5 => (Interp::NoPerspective, false, false),
                            6 => (Interp::NoPerspective, true, false),
                            _ => return Err(bad("pull-model interpolation".into())),
                        }
                    };
                    if let Some(old) = mode.insert(attr, m)
                        && old != m
                    {
                        return Err(bad(format!(
                            "attribute {attr} read with two interpolation modes"
                        )));
                    }
                }
                used.sort();
                for (slot, chan) in used {
                    let Some(r) = ps.interps.iter().find(|r| r.slot == slot) else {
                        return Err(bad(format!(
                            "v_interp slot {slot} without an interpolant record"
                        )));
                    };
                    let reg = r.reg as u32;
                    // The element covering the channel; channels beyond every element
                    // mask (read but undeclared) map through the register's element.
                    let e = g
                        .inputs
                        .iter()
                        .find(|e| e.register == reg && e.mask >> chan & 1 != 0)
                        .or_else(|| {
                            g.inputs
                                .iter()
                                .filter(|e| {
                                    e.register == reg && e.mask.trailing_zeros() <= chan as u32
                                })
                                .max_by_key(|e| e.mask.trailing_zeros())
                        })
                        .ok_or_else(|| {
                            bad(format!(
                                "interpolant r{reg}.{chan} not in the input signature"
                            ))
                        })?;
                    let t = io_type(e.comp);
                    // Link by semantic against the VS outputs when the pipeline gives them.
                    let (location, component) = match &g.link {
                        Some(vs_out) => {
                            let k = chan as u32 - e.mask.trailing_zeros();
                            let o = vs_out
                                .iter()
                                .find(|o| {
                                    o.name.eq_ignore_ascii_case(&e.name) && o.index == e.index
                                })
                                .ok_or_else(|| {
                                    bad(format!(
                                        "{}{} not written by the vertex shader",
                                        e.name, e.index
                                    ))
                                })?;
                            let comp = o.mask.trailing_zeros() + k;
                            if comp > 3 {
                                return Err(bad(format!(
                                    "{}{} component {k} beyond the VS output",
                                    e.name, e.index
                                )));
                            }
                            (o.register, comp)
                        }
                        None => (reg, chan as u32),
                    };
                    let (interp, centroid, sample) =
                        mode.get(&slot)
                            .copied()
                            .unwrap_or((Interp::Smooth, false, false));
                    let interp = if t != IoType::Float {
                        Interp::Flat
                    } else {
                        interp
                    };
                    let var = self.io_scalar_var(StorageClass::Input, t, location, component);
                    match interp {
                        Interp::Flat => self.b.decorate(var, Decoration::Flat, []),
                        Interp::NoPerspective => {
                            self.b.decorate(var, Decoration::NoPerspective, [])
                        }
                        Interp::Smooth => {}
                    }
                    if centroid {
                        self.b.decorate(var, Decoration::Centroid, []);
                    }
                    if sample {
                        self.b.capability(Capability::SampleRateShading);
                        self.b.decorate(var, Decoration::Sample, []);
                    }
                    gx.iface.push(var);
                    gx.io.push(IoVar {
                        kind: IoKind::PixelInput,
                        location,
                        mask: 1 << component,
                        ty: t,
                        interp,
                        centroid,
                        sample,
                    });
                    gx.slots.insert((slot, chan), (var, t));
                }
                // Position / face / coverage VGPRs.
                let v4 = self.t.v4f32;
                let need = |b: usize| lay[b];
                if (8..12).any(|b| need(b).is_some()) {
                    let fc = self.builtin_var(StorageClass::Input, v4, BuiltIn::FragCoord);
                    gx.iface.push(fc);
                    let f = self.b.load(v4, None, fc, None, vec![]).map_err(berr)?;
                    for c in 0..4u32 {
                        if let Some(r) = need(8 + c as usize) {
                            let f32t = self.t.f32;
                            let mut x =
                                self.b.composite_extract(f32t, None, f, [c]).map_err(berr)?;
                            if c == 3 {
                                // Hardware POS_W is clip-space w; FragCoord.w is 1/w.
                                let one = self.fc(1.0);
                                x = self.bin(Op::FDiv, one, x)?;
                            }
                            let u = self.bc_u(x)?;
                            self.st(self.v[0][r as usize], u)?;
                        }
                    }
                }
                if let Some(r) = need(12) {
                    let bt = self.t.bool_;
                    let ff = self.builtin_var(StorageClass::Input, bt, BuiltIn::FrontFacing);
                    gx.iface.push(ff);
                    let f = self.b.load(bt, None, ff, None, vec![]).map_err(berr)?;
                    // Hardware FRONT_FACE: 1 for front-facing, 0 for back-facing.
                    let u = self.b2u(f)?;
                    self.st(self.v[0][r as usize], u)?;
                }
                if need(13).is_some()
                    || need(15).is_some()
                    || need(3).is_some()
                    || need(7).is_some()
                {
                    return Err(bad(format!(
                        "PS input VGPRs {:#x} (ancillary/fixed-point/pull-model/stipple)",
                        ps.input_ena
                    )));
                }
                if let Some(r) = need(14) {
                    let i32t = self.t.i32;
                    let c1 = self.u(1);
                    let arr = self.b.type_array(i32t, c1);
                    let sm = self.builtin_var(StorageClass::Input, arr, BuiltIn::SampleMask);
                    self.b.decorate(sm, Decoration::Flat, []);
                    gx.iface.push(sm);
                    let pi = self.b.type_pointer(None, StorageClass::Input, i32t);
                    let c0 = self.u(0);
                    let p = self.b.access_chain(pi, None, sm, [c0]).map_err(berr)?;
                    let m = self.b.load(i32t, None, p, None, vec![]).map_err(berr)?;
                    let m = self.bc_u(m)?;
                    self.st(self.v[0][r as usize], m)?;
                }
                // Outputs from the exports present in the code.
                let mut mrts: HashMap<u8, u8> = HashMap::new();
                let mut depth = false;
                for i in &self.fe.insts {
                    if let Extra::Exp { target, en, .. } = i.extra {
                        match target {
                            0..=7 => *mrts.entry(target).or_default() |= en,
                            8 => {
                                if en & !1 != 0 {
                                    return Err(bad(format!(
                                        "mrtz export mask {en:#x} (stencil/coverage)"
                                    )));
                                }
                                depth |= en & 1 != 0;
                            }
                            9 => {}
                            t => return Err(bad(format!("PS export target {t}"))),
                        }
                    }
                }
                let mut keys: Vec<_> = mrts.into_iter().collect();
                keys.sort();
                for (m, en) in keys {
                    let t = if self.opts.rt_uint >> m & 1 != 0 {
                        IoType::Uint
                    } else if self.opts.rt_sint >> m & 1 != 0 {
                        IoType::Sint
                    } else {
                        IoType::Float
                    };
                    let var = self.io_var(StorageClass::Output, t, m as u32);
                    gx.iface.push(var);
                    gx.io.push(IoVar {
                        kind: IoKind::PixelOutput,
                        location: m as u32,
                        mask: en,
                        ty: t,
                        interp: Interp::Smooth,
                        centroid: false,
                        sample: false,
                    });
                    gx.mrt.insert(m, (var, t));
                }
                if depth {
                    let f32t = self.t.f32;
                    let d = self.builtin_var(StorageClass::Output, f32t, BuiltIn::FragDepth);
                    gx.iface.push(d);
                    gx.depth = Some(d);
                }
            }
        }
        self.gfx = Some(gx);
        Ok(())
    }

    /// Stores component `c` of output vector variable `var`.
    /// Stores component `c` of output vector `var` (`c == u32::MAX`: `var` is scalar).
    fn store_comp(&mut self, var: Word, t: IoType, c: u32, bits: Word) -> R<()> {
        let st = self.io_scalar_ty(t);
        let ptr = if c == u32::MAX {
            var
        } else {
            let p = self.b.type_pointer(None, StorageClass::Output, st);
            let cc = self.u(c);
            self.b.access_chain(p, None, var, [cc]).map_err(berr)?
        };
        let v = if t == IoType::Uint {
            bits
        } else {
            self.b.bitcast(st, None, bits).map_err(berr)?
        };
        self.b.store(ptr, v, None, vec![]).map_err(berr)
    }

    /// Export source values (u32 bits) for components 0..4 (None = disabled).
    fn exp_values(&mut self, i: &Instruction, en: u8, compr: bool) -> R<[Option<Word>; 4]> {
        let mut out = [None; 4];
        if compr {
            for c in 0..4usize {
                if en >> c & 1 == 0 {
                    continue;
                }
                let r = self.cval(&i.src[2 * (c / 2)], 0, false)?;
                let f = self.h2f(r, c % 2 == 1)?;
                out[c] = Some(self.bc_u(f)?);
            }
        } else {
            for (c, o) in out.iter_mut().enumerate() {
                if en >> c & 1 != 0 && i.src[c] != Operand::Off {
                    *o = Some(self.cval(&i.src[c], 0, false)?);
                }
            }
        }
        Ok(out)
    }

    pub(super) fn export(&mut self, i: &Instruction) -> R<()> {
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
        let stage = self.gfx.as_ref().map(|g| g.stage);
        if stage == Some(Stage::Mesh) {
            return self.halves(|e| e.mesh_export(i));
        }
        let act = self.active()?;
        let vals = self.exp_values(i, en, compr)?;
        let mut stores: Vec<(Word, IoType, u32, Word)> = vec![];
        match (stage, target) {
            (Some(Stage::Vertex), 12) => {
                let pos = self.gfx.as_ref().unwrap().position;
                for (c, v) in vals.iter().enumerate() {
                    if let Some(v) = v {
                        stores.push((pos, IoType::Float, c as u32, *v));
                    }
                }
            }
            (Some(Stage::Vertex), 13..=14) => {
                let g = self.gfx.as_ref().unwrap();
                let (clip, cull) = (g.clip, g.cull);
                let nclip = clip.map_or(0, |c| c.1);
                for (c, v) in vals.iter().enumerate() {
                    let Some(v) = v else { continue };
                    let d = 4 * (target as u32 - 13) + c as u32;
                    let (var, k) = if d < nclip {
                        (clip.unwrap().0, d)
                    } else if let Some((cv, n)) = cull
                        && d - nclip < n
                    {
                        (cv, d - nclip)
                    } else {
                        // Not clip/cull data the signature declares: either
                        // unused by the clipper or the misc vector (point
                        // size / layer / viewport index), which is dropped.
                        continue;
                    };
                    stores.push((var, IoType::Float, k, *v));
                }
            }
            (Some(Stage::Vertex), 32..=63) => {
                let Some(comps) = self
                    .gfx
                    .as_ref()
                    .unwrap()
                    .params
                    .get(&(target - 32))
                    .copied()
                else {
                    // Dummy export (a VS without parameter outputs still exports param0).
                    return Ok(());
                };
                for (c, v) in vals.iter().enumerate() {
                    if let (Some(v), Some((var, t))) = (v, comps[c]) {
                        stores.push((var, t, u32::MAX, *v));
                    }
                }
            }
            (Some(Stage::Pixel), 0..=7) => {
                let &(var, t) = self.gfx.as_ref().unwrap().mrt.get(&target).unwrap();
                for (c, v) in vals.iter().enumerate() {
                    if let Some(v) = v {
                        stores.push((var, t, c as u32, *v));
                    }
                }
            }
            (Some(Stage::Pixel), 8) => {
                if let (Some(d), Some(v)) = (self.gfx.as_ref().unwrap().depth, vals[0]) {
                    let f = self.bc_f(v)?;
                    self.if_then(act, |e| e.b.store(d, f, None, vec![]).map_err(berr))?;
                }
            }
            (Some(Stage::Pixel), 9) => {}
            _ => return unsup(i, "export target for this stage"),
        }
        if !stores.is_empty() {
            self.if_then(act, |e| {
                for (var, t, c, v) in stores {
                    e.store_comp(var, t, c, v)?;
                }
                Ok(())
            })?;
        }
        if stage == Some(Stage::Pixel) && done && vm {
            // Lanes outside EXEC at the final export are discarded.
            let dead = self.lnot(act)?;
            self.gfx.as_mut().unwrap().uses_demote = true;
            self.if_then(dead, |e| {
                let inst = SInst::new(Op::DemoteToHelperInvocation, None, None, vec![]);
                e.b.insert_into_block(InsertPoint::End, inst).map_err(berr)
            })?;
        }
        Ok(())
    }

    /// Mesh stage interface: per-vertex output arrays sized to the declared
    /// maxima, `SetMeshOutputsEXT` with the maxima clamped to the group's
    /// hardware threads (it must dominate every output write, so the
    /// GS_ALLOC_REQ counts cannot be used; lane n exports vertex/primitive
    /// n, so no slot past the thread count is ever written), every counted
    /// primitive slot culled up front (a slot no lane exports must not
    /// rasterise),
    /// `s3` = merged wave info (wave index at bit 24) and `v5` = group id x
    /// lanes.
    fn mesh_setup(&mut self, g: &GraphicsStage, gx: &mut Gfx) -> R<()> {
        let bad = |what: String| EmitError::Unsupported { offset: 0, what };
        let m = g
            .mesh
            .ok_or_else(|| bad("mesh stage without launch info".into()))?;
        let (mv, mp) = (m.max_vertices as u32, m.max_primitives as u32);
        if !(1..=256).contains(&mv) || !(1..=256).contains(&mp) {
            return Err(bad(format!(
                "mesh output maxima {mv} vertices / {mp} primitives"
            )));
        }
        gx.mesh_max = (mv, mp);
        // The host group spans whole console waves (see emit_impl).
        let threads = (m.lanes as u32).next_multiple_of(if self.wave64 { 64 } else { 32 });
        let (nv, np) = (mv.min(threads), mp.min(threads));
        gx.mesh_count = (nv, np);
        let u32t = self.t.u32;
        let c24 = self.u(24);
        let w = self.bin(Op::ShiftLeftLogical, self.mesh_sgid, c24)?;
        self.st(self.s[3], w)?;
        let gid = self
            .b
            .composite_extract(u32t, None, self.mesh_wg, [0])
            .map_err(berr)?;
        let lanes = self.u(m.lanes as u32);
        let base = self.bin(Op::IMul, gid, lanes)?;
        for h in 0..self.halves {
            self.st(self.v[h][5], base)?;
        }

        let cmv = self.u(mv);
        let cmp = self.u(mp);
        let v4 = self.t.v4f32;
        let parr = self.b.type_array(v4, cmv);
        gx.position = self.builtin_var(StorageClass::Output, parr, BuiltIn::Position);
        gx.iface.push(gx.position);
        let ncomp = |svv: u32| -> u32 {
            g.outputs
                .iter()
                .filter(|e| e.system_value == svv)
                .map(|e| e.mask.count_ones())
                .sum()
        };
        for (svv, bi, slot) in [
            (sv::CLIP_DISTANCE, BuiltIn::ClipDistance, 0),
            (sv::CULL_DISTANCE, BuiltIn::CullDistance, 1),
        ] {
            let n = ncomp(svv);
            if n == 0 {
                continue;
            }
            let f32t = self.t.f32;
            let cn = self.u(n);
            let inner = self.b.type_array(f32t, cn);
            let arr = self.b.type_array(inner, cmv);
            let var = self.builtin_var(StorageClass::Output, arr, bi);
            gx.iface.push(var);
            if slot == 0 {
                gx.clip = Some((var, n));
            } else {
                gx.cull = Some((var, n));
            }
        }
        if g.outputs.iter().any(|e| {
            !matches!(
                e.system_value,
                sv::UNDEFINED | sv::POSITION | sv::CLIP_DISTANCE | sv::CULL_DISTANCE
            )
        }) {
            return Err(bad(
                "mesh system-value output other than position/clip/cull".into(),
            ));
        }
        let vs = g.vs.clone().unwrap_or_default();
        let mut out_vars: HashMap<(u8, u32), Word> = HashMap::new();
        for p in &vs.params {
            if let ParamKind::Other(k) = p.kind {
                return Err(bad(format!("mesh output kind {k}")));
            }
            if p.param & 0x80 != 0 {
                return Err(bad("per-primitive mesh output".into()));
            }
            let mut comps = [None; 4];
            for c in 0..4u32 {
                let Some(e) = g
                    .outputs
                    .iter()
                    .find(|e| e.register == p.reg as u32 && e.mask >> c & 1 != 0)
                else {
                    continue;
                };
                let t = io_type(e.comp);
                let var = match out_vars.get(&(p.reg, c)) {
                    Some(&v) => v,
                    None => {
                        let st = self.io_scalar_ty(t);
                        let arr = self.b.type_array(st, cmv);
                        let ptr = self.b.type_pointer(None, StorageClass::Output, arr);
                        let v = self.global_var(ptr, StorageClass::Output);
                        self.b
                            .decorate(v, Decoration::Location, [SOp::LiteralBit32(p.reg as u32)]);
                        if c != 0 {
                            self.b
                                .decorate(v, Decoration::Component, [SOp::LiteralBit32(c)]);
                        }
                        out_vars.insert((p.reg, c), v);
                        gx.iface.push(v);
                        gx.io.push(IoVar {
                            kind: IoKind::VertexOutput,
                            location: p.reg as u32,
                            mask: 1 << c,
                            ty: t,
                            interp: Interp::Smooth,
                            centroid: false,
                            sample: false,
                        });
                        v
                    }
                };
                comps[c as usize] = Some((var, t));
            }
            gx.params.insert(p.param, comps);
        }
        let v3 = self.t.v3u32;
        let iarr = self.b.type_array(v3, cmp);
        gx.prim_idx = self.builtin_var(
            StorageClass::Output,
            iarr,
            BuiltIn::PrimitiveTriangleIndicesEXT,
        );
        let bt = self.t.bool_;
        let carr = self.b.type_array(bt, cmp);
        gx.prim_cull = self.builtin_var(StorageClass::Output, carr, BuiltIn::CullPrimitiveEXT);
        self.b
            .decorate(gx.prim_cull, Decoration::PerPrimitiveEXT, []);
        gx.iface.extend([gx.prim_idx, gx.prim_cull]);

        let (cnv, cnp) = (self.u(nv), self.u(np));
        let inst = SInst::new(
            Op::SetMeshOutputsEXT,
            None,
            None,
            vec![SOp::IdRef(cnv), SOp::IdRef(cnp)],
        );
        self.b
            .insert_into_block(InsertPoint::End, inst)
            .map_err(berr)?;
        let (prim_idx, prim_cull) = (gx.prim_idx, gx.prim_cull);
        for h in 0..self.halves {
            self.set_half(h)?;
            let tid = self.mesh_tid()?;
            let ok = self.bin(Op::ULessThan, tid, cnp)?;
            self.if_then(ok, |e| {
                let t_ = e.bool_c(true);
                let pb = e.b.type_pointer(None, StorageClass::Output, bt);
                let p = e.b.access_chain(pb, None, prim_cull, [tid]).map_err(berr)?;
                e.b.store(p, t_, None, vec![]).map_err(berr)?;
                let z = e.u(0);
                let zz = e.b.composite_construct(v3, None, [z, z, z]).map_err(berr)?;
                let pv = e.b.type_pointer(None, StorageClass::Output, v3);
                let p = e.b.access_chain(pv, None, prim_idx, [tid]).map_err(berr)?;
                e.b.store(p, zz, None, vec![]).map_err(berr)
            })?;
        }
        self.set_half(0)
    }

    /// Hardware thread index of the current lane (console wave x wave size + lane).
    fn mesh_tid(&mut self) -> R<Word> {
        let w = self.u(if self.wave64 { 64 } else { 32 });
        let base = self.bin(Op::IMul, self.mesh_sgid, w)?;
        self.bin(Op::IAdd, base, self.lane)
    }

    /// One half's mesh export: `pos*` / `param*` write vertex `tid`, `prim`
    /// writes primitive `tid` (three 9-bit indices at bits 0/10/20, bit 31 =
    /// culled). Exports past the output counts are dropped (as the hardware
    /// does); a primitive naming a vertex past the vertex count is culled
    /// with zero indices (Vulkan leaves such indices undefined).
    fn mesh_export(&mut self, i: &Instruction) -> R<()> {
        let Extra::Exp {
            target, en, compr, ..
        } = i.extra
        else {
            return unsup(i, "exp");
        };
        let act = self.active()?;
        let vals = self.exp_values(i, en, compr)?;
        let tid = self.mesh_tid()?;
        let g = self.gfx.as_ref().unwrap();
        let (mv, mp) = g.mesh_count;
        // (variable, element type, extra index, value bits)
        let mut stores: Vec<(Word, IoType, Option<u32>, Word)> = vec![];
        let limit;
        match target {
            12 => {
                limit = mv;
                let pos = g.position;
                for (c, v) in vals.iter().enumerate() {
                    if let Some(v) = v {
                        stores.push((pos, IoType::Float, Some(c as u32), *v));
                    }
                }
            }
            13..=14 => {
                limit = mv;
                let (clip, cull) = (g.clip, g.cull);
                let nclip = clip.map_or(0, |c| c.1);
                for (c, v) in vals.iter().enumerate() {
                    let Some(v) = v else { continue };
                    let d = 4 * (target as u32 - 13) + c as u32;
                    if d < nclip {
                        stores.push((clip.unwrap().0, IoType::Float, Some(d), *v));
                    } else if let Some((cv, n)) = cull
                        && d - nclip < n
                    {
                        stores.push((cv, IoType::Float, Some(d - nclip), *v));
                    }
                }
            }
            32..=63 => {
                limit = mv;
                let Some(comps) = g.params.get(&(target - 32)).copied() else {
                    return Ok(());
                };
                for (c, v) in vals.iter().enumerate() {
                    if let (Some(v), Some((var, t))) = (v, comps[c]) {
                        stores.push((var, t, None, *v));
                    }
                }
            }
            20 => {
                let (pi, pc) = (g.prim_idx, g.prim_cull);
                let Some(v) = vals[0] else {
                    return unsup(i, "primitive export without data");
                };
                let cmp = self.u(mp);
                let inb = self.bin(Op::ULessThan, tid, cmp)?;
                let cond = self.bin(Op::LogicalAnd, act, inb)?;
                let m9 = self.u(0x1ff);
                let nv = self.u(mv);
                let mut idx = [0; 3];
                let mut oob = self.bool_c(false);
                for (k, x) in idx.iter_mut().enumerate() {
                    let sh = self.u(10 * k as u32);
                    let y = self.bin(Op::ShiftRightLogical, v, sh)?;
                    *x = self.bin(Op::BitwiseAnd, y, m9)?;
                    let past = self.bin(Op::UGreaterThanEqual, *x, nv)?;
                    oob = self.bin(Op::LogicalOr, oob, past)?;
                }
                let z = self.u(0);
                for x in idx.iter_mut() {
                    *x = self.sel(self.t.u32, oob, z, *x)?;
                }
                let c31 = self.u(31);
                let hi = self.bin(Op::ShiftRightLogical, v, c31)?;
                let culled = self.nz(hi)?;
                let culled = self.bin(Op::LogicalOr, culled, oob)?;
                let (v3, bt) = (self.t.v3u32, self.t.bool_);
                return self.if_then(cond, |e| {
                    let iv = e.b.composite_construct(v3, None, idx).map_err(berr)?;
                    let pv = e.b.type_pointer(None, StorageClass::Output, v3);
                    let p = e.b.access_chain(pv, None, pi, [tid]).map_err(berr)?;
                    e.b.store(p, iv, None, vec![]).map_err(berr)?;
                    let pb = e.b.type_pointer(None, StorageClass::Output, bt);
                    let p = e.b.access_chain(pb, None, pc, [tid]).map_err(berr)?;
                    e.b.store(p, culled, None, vec![]).map_err(berr)
                });
            }
            _ => return unsup(i, "mesh export target"),
        }
        if stores.is_empty() {
            return Ok(());
        }
        let cl = self.u(limit);
        let inb = self.bin(Op::ULessThan, tid, cl)?;
        let cond = self.bin(Op::LogicalAnd, act, inb)?;
        let mut idx_c = vec![];
        for (_, _, c, _) in &stores {
            idx_c.push(c.map(|c| self.u(c)));
        }
        self.if_then(cond, |e| {
            for ((var, t, _, v), c) in stores.into_iter().zip(idx_c) {
                let st = e.io_scalar_ty(t);
                let p = e.b.type_pointer(None, StorageClass::Output, st);
                let ix: Vec<Word> = std::iter::once(tid).chain(c).collect();
                let ptr = e.b.access_chain(p, None, var, ix).map_err(berr)?;
                let val = if t == IoType::Uint {
                    v
                } else {
                    e.b.bitcast(st, None, v).map_err(berr)?
                };
                e.b.store(ptr, val, None, vec![]).map_err(berr)?;
            }
            Ok(())
        })
    }

    /// `v_interp_*`: the interpolated (or flat) attribute value.
    pub(super) fn vintrp(&mut self, i: &Instruction) -> R<()> {
        let Extra::Vintrp { attr, chan, .. } = i.extra else {
            return unsup(i, "interp");
        };
        let Some(&(var, t)) = self.gfx.as_ref().and_then(|g| g.slots.get(&(attr, chan))) else {
            return unsup(i, "interpolant without an FSSM record");
        };
        if i.name == "v_interp_mov_f32" && !matches!(i.src.first(), Some(Operand::Int(_)) | None) {
            // src0 selects P10 / P20 / P0; only P0 (2) is a plain flat read.
        }
        let st = self.io_scalar_ty(t);
        let x = self.b.load(st, None, var, None, vec![]).map_err(berr)?;
        let bits = if t == IoType::Uint { x } else { self.bc_u(x)? };
        let Some(Operand::Vreg { idx, .. }) = i.dst.first().copied() else {
            return unsup(i, "interp destination");
        };
        let act = self.active()?;
        let val = match i.name {
            "v_interp_p2_f16" => {
                let f = self.bc_f(bits)?;
                let h = self.f2h(f)?;
                let old = self.rd_v(idx as u32)?;
                let hi = matches!(i.extra, Extra::Vintrp { high: true, .. });
                let (o, w) = (self.u(if hi { 16 } else { 0 }), self.u(16));
                self.op(Op::BitFieldInsert, self.t.u32, &[old, h, o, w])?
            }
            "v_interp_p1_f32" | "v_interp_p2_f32" | "v_interp_mov_f32" | "v_interp_p1ll_f16"
            | "v_interp_p1lv_f16" => bits,
            _ => return unsup(i, "interp op"),
        };
        self.wr_v_pred(idx as u32, val, act)
    }

    /// The fetch-shader call: vertex attributes into their VGPRs.
    pub(super) fn vertex_fetch(&mut self) -> R<()> {
        let fetch = self
            .gfx
            .as_ref()
            .map(|g| g.fetch.clone())
            .unwrap_or_default();
        for (f, var, t) in fetch {
            let vt = self.io_vec_ty(t);
            let v = self.b.load(vt, None, var, None, vec![]).map_err(berr)?;
            for c in 0..f.ncomp as u32 {
                let st = self.io_scalar_ty(t);
                let x = self.b.composite_extract(st, None, v, [c]).map_err(berr)?;
                let bits = if t == IoType::Uint { x } else { self.bc_u(x)? };
                let r = f.vgpr as u32 + c;
                if (r as usize) < self.v[0].len() {
                    self.st(self.v[0][r as usize], bits)?;
                }
            }
        }
        Ok(())
    }
}
