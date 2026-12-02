//! The frozen `ShaderTranslator` contract (analysis/architecture.md §3) and
//! the tranche-1 front-end pipeline that feeds it.
//!
//! `Rdna2Translator::translate` runs the front end (container -> ACCC ->
//! decode -> CFG -> resources), emits SPIR-V ([`crate::spirv`]) and, when a
//! cache directory is configured, stores/loads it via [`crate::cache`].

use crate::ParseError;
use crate::accc::Accc;
use crate::cfg::{Cfg, CfgError, Structure};
use crate::dxbc::{Container, FourCC};
use crate::isa::{DecodeError, Instruction, Operand};
use crate::psv0::Psv0;
use crate::resources::{self, Report};
use crate::rts0::RootSignature;
use std::fmt;

/// Reflection gathered from the container chunks.
#[derive(Debug, Clone)]
pub struct ShaderMetadata {
    pub entry: Option<String>,
    pub psv0: Option<Psv0>,
    pub root_signature: Option<RootSignature>,
    /// Digest from the `HASH` chunk.
    pub hash: Option<[u8; 16]>,
}

impl ShaderMetadata {
    pub fn from_container(c: &Container) -> Result<Self, ShaderError> {
        let psv0 = c
            .chunk(FourCC::PSV0)
            .map(|ch| Psv0::parse(ch.data))
            .transpose()?;
        let root_signature = c
            .chunk(FourCC::RTS0)
            .map(|ch| RootSignature::parse(ch.data))
            .transpose()?;
        let hash = c
            .chunk(FourCC::HASH)
            .and_then(|h| h.data.get(4..20))
            .map(|d| d.try_into().unwrap());
        Ok(ShaderMetadata {
            entry: psv0.as_ref().and_then(|p| p.entry_name.clone()),
            psv0,
            root_signature,
            hash,
        })
    }
}

/// Translated output: SPIR-V words plus pipeline requirements.
pub type TranslatedSpirv = crate::spirv::Emitted;

#[derive(Debug)]
pub enum ShaderError {
    Parse(ParseError),
    MissingChunk(&'static str),
    Decode(DecodeError),
    Cfg(CfgError),
    Emit(crate::spirv::EmitError),
    Unsupported(String),
}

impl fmt::Display for ShaderError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            ShaderError::Parse(e) => write!(f, "container: {e}"),
            ShaderError::MissingChunk(c) => write!(f, "missing {c} chunk"),
            ShaderError::Decode(e) => write!(f, "decode: {e}"),
            ShaderError::Cfg(e) => write!(f, "cfg: {e}"),
            ShaderError::Emit(e) => write!(f, "emit: {e}"),
            ShaderError::Unsupported(s) => write!(f, "unsupported: {s}"),
        }
    }
}

impl std::error::Error for ShaderError {}

impl From<ParseError> for ShaderError {
    fn from(e: ParseError) -> Self {
        ShaderError::Parse(e)
    }
}
impl From<DecodeError> for ShaderError {
    fn from(e: DecodeError) -> Self {
        ShaderError::Decode(e)
    }
}
impl From<CfgError> for ShaderError {
    fn from(e: CfgError) -> Self {
        ShaderError::Cfg(e)
    }
}

/// Frozen subsystem contract shared by `vispot-rdna2`, `dxil-spirv` and
/// native-FSR replacements.
pub trait ShaderTranslator {
    fn translate(
        &self,
        blob: &[u8],
        reflection: &ShaderMetadata,
    ) -> Result<TranslatedSpirv, ShaderError>;
}

/// Everything the front end knows about one shader. Compute shaders come
/// from ACCC; title VS/PS come from FSSM, whose stage metadata is presented
/// through the same [`Accc`] view (hardware state + binding records).
#[derive(Debug, Clone)]
pub struct Frontend<'a> {
    pub accc: Accc<'a>,
    pub insts: Vec<Instruction>,
    pub cfg: Cfg,
    pub structure: Structure,
    pub resources: Report,
    /// Graphics-stage interface (None for compute).
    pub graphics: Option<GraphicsStage>,
}

/// Graphics stage targeted by a title program.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Stage {
    Vertex,
    Pixel,
    /// Mesh (NGG) stage: a compute-like workgroup whose lane n exports
    /// vertex n and primitive n.
    Mesh,
}

/// Launch shape of a mesh program (FSSM mesh record).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MeshInfo {
    /// Hardware lanes (threads) per workgroup.
    pub lanes: u16,
    pub max_vertices: u16,
    pub max_primitives: u16,
    pub lds_bytes: u32,
}

/// First SGPR of a mesh program's user data (merged-shader layout).
pub const MESH_USER_SGPR_BASE: u8 = 8;

/// Stage interface of a graphics program (signatures + FSSM stage metadata).
#[derive(Debug, Clone)]
pub struct GraphicsStage {
    pub stage: Stage,
    pub wave32: bool,
    pub inputs: Vec<crate::sig::Element>,
    pub outputs: Vec<crate::sig::Element>,
    /// VS and mesh: output (`exp param`) records; VS: fetch records.
    pub vs: Option<crate::fssm::VsInfo>,
    pub ps: Option<crate::fssm::PsInfo>,
    pub mesh: Option<MeshInfo>,
    /// PS only: the pipeline's VS output signature. Inputs are then linked
    /// by semantic (Location/Component of the matching VS output); without
    /// it, `Location = input register`, `Component = channel`.
    pub link: Option<Vec<crate::sig::Element>>,
}

/// An owned, translation-ready title graphics program (from an FSSM package).
#[derive(Debug, Clone)]
pub struct GraphicsProgram {
    /// Code image: prologue removed, PS export sites patched, trailing inline
    /// data kept (decoding follows reachability).
    pub code: Vec<u8>,
    pub user_sgprs: u8,
    pub bindings: Vec<crate::accc::HwBinding>,
    pub interface: GraphicsStage,
    /// `HASH` chunk digest (cache key).
    pub hash: Option<[u8; 16]>,
}

/// Name given to the fetch-shader call (`s_swappc_b64 s[4:5], s[4:5]`) of a
/// vertex shader; the emitter materialises vertex attributes there.
pub const VERTEX_FETCH: &str = "x_vertex_fetch";

impl GraphicsProgram {
    /// Builds the program for a title DXBC container (`DXIL` kind 1 = VS, 0 = PS).
    pub fn from_container(c: &Container) -> Result<Self, ShaderError> {
        let kind = crate::title::shader_kind(c).ok_or(ShaderError::MissingChunk("DXIL"))?;
        let raw = crate::title::fssm_bytes(c)?;
        let f = crate::fssm::Fssm::parse(&raw)?;
        let sig = |cc: FourCC| -> Result<Vec<crate::sig::Element>, ShaderError> {
            Ok(match c.chunk(cc) {
                Some(ch) => crate::sig::parse(ch.data)?,
                None => vec![],
            })
        };
        let hash = c
            .chunk(FourCC::HASH)
            .and_then(|h| h.data.get(4..20))
            .map(|d| d.try_into().unwrap());
        if kind == 13 {
            let m = f.mesh.as_ref().ok_or_else(|| {
                ShaderError::Unsupported("mesh container without a mesh record".into())
            })?;
            if m.topology != 2 {
                return Err(ShaderError::Unsupported(format!(
                    "mesh topology {}",
                    m.topology
                )));
            }
            // Binding SGPRs count from s8: rebase them so the program sees
            // user SGPRs s0.. (s0..s7 are system SGPRs, written at entry).
            let base = MESH_USER_SGPR_BASE;
            let bindings = m
                .bindings
                .iter()
                .map(|b| {
                    let mut b = *b;
                    if b.kind != 0x401 {
                        b.user_sgpr += base;
                    }
                    b
                })
                .collect();
            let program = crate::fssm::StageProgram {
                stage: crate::fssm::HwStage::Vs,
                record: m.record,
                code: m.code,
                wave32: m.wave32,
                user_sgprs: m.user_sgprs,
                bindings: vec![],
                vs: None,
                ps: None,
            };
            return Ok(GraphicsProgram {
                code: program.translation_code()?,
                user_sgprs: base + m.user_sgprs,
                bindings,
                interface: GraphicsStage {
                    stage: Stage::Mesh,
                    wave32: m.wave32,
                    inputs: vec![],
                    outputs: sig(FourCC::OSG1)?,
                    vs: Some(crate::fssm::VsInfo {
                        fetch_shader: false,
                        fetch: vec![],
                        params: m.params.clone(),
                    }),
                    ps: None,
                    mesh: Some(MeshInfo {
                        lanes: m.lanes,
                        max_vertices: m.max_vertices,
                        max_primitives: m.max_primitives,
                        lds_bytes: m.lds_bytes,
                    }),
                    link: None,
                },
                hash,
            });
        }
        let (stage, hw) = match kind {
            0 => (Stage::Pixel, crate::fssm::HwStage::Ps),
            1 => (Stage::Vertex, crate::fssm::HwStage::Vs),
            k => {
                return Err(ShaderError::Unsupported(format!(
                    "DXIL shader kind {k} (not VS/PS/MS)"
                )));
            }
        };
        let p = f.stage(hw).ok_or_else(|| {
            ShaderError::Unsupported(format!("no {hw:?} hardware stage (e.g. VS feeding GS)"))
        })?;
        Ok(GraphicsProgram {
            code: p.translation_code()?,
            user_sgprs: p.user_sgprs,
            bindings: p.bindings.clone(),
            interface: GraphicsStage {
                stage,
                wave32: p.wave32,
                inputs: sig(FourCC::ISG1)?,
                outputs: sig(FourCC::OSG1)?,
                vs: p.vs.clone(),
                ps: p.ps.clone(),
                mesh: None,
                link: None,
            },
            hash,
        })
    }
}

/// Result of [`translate_graphics_stage`]: the SPIR-V module (stage, interface
/// variables, static samplers in `emitted`) plus what the host needs to fill
/// the stage's user SGPRs (binding records) and build the pipeline.
#[derive(Debug, Clone)]
pub struct GraphicsTranslation {
    pub emitted: TranslatedSpirv,
    pub stage: Stage,
    pub user_sgprs: u8,
    /// FSSM binding records (ACCC layout): user SGPR <- root parameter.
    pub bindings: Vec<crate::accc::HwBinding>,
    pub hash: Option<[u8; 16]>,
    /// True when the VS calls a fetch shader (vertex attributes come from
    /// `VertexInput` interface variables at `Location = ISG1 register`).
    pub vertex_fetch: bool,
    /// How far descriptor fetches reach per table user SGPR (numbered like
    /// `bindings`): the host sizes raw descriptor-table copies by it.
    pub table_extents: std::collections::BTreeMap<u8, crate::resources::TableExtent>,
    /// User SGPRs holding the title's bindless sampler heap: the base of S#
    /// fetches with no binding record (numbered like `bindings`).
    pub sampler_heaps: Vec<u8>,
    /// User SGPRs holding the title's bindless resource heap: the base of
    /// run-time-offset descriptor fetches with no binding record (numbered
    /// like `bindings`; ABI 9).
    pub resource_heaps: Vec<u8>,
    /// Sorted unique user SGPRs referenced by `root_bounds` (numbered like
    /// `bindings`; index = push-constant root-bound slot, ABI 9).
    pub root_bound_sgprs: Vec<u8>,
}

/// Translates one title graphics stage from the DXBC container the title
/// passes in its PSO stream (`DXIL` kind 1 = VS, 0 = PS). The native program
/// travels inside the container (`DXIL` -> `XDAT` entry 0x0d -> `XBCH` zlib
/// -> `FSSM`); no external lookup is needed. For a PS, `vs_dxbc` (the
/// pipeline's VS container) links inputs to VS outputs by semantic.
/// Cache-first when `cache_dir` is given (key: `HASH` digest + options +
/// link signature).
pub fn translate_graphics_stage(
    dxbc: &[u8],
    vs_dxbc: Option<&[u8]>,
    opts: crate::spirv::EmitOptions,
    cache_dir: Option<&std::path::Path>,
) -> Result<GraphicsTranslation, ShaderError> {
    Ok(translate_graphics(dxbc, vs_dxbc, opts, cache_dir, None, false)?.0)
}

/// Translates the given stage for VSPV injection. Layout-dependent output is
/// built in memory for the current PSO, separate from the ABI v1 shader cache.
pub fn translate_graphics_vkd3d(
    dxbc: &[u8],
    vs_dxbc: Option<&[u8]>,
    opts: crate::spirv::EmitOptions,
    root: &crate::rts0::RootSignature,
    layout: crate::spirv::Vkd3dLayout,
) -> Result<(GraphicsTranslation, Vec<[u32; 6]>), ShaderError> {
    translate_graphics(dxbc, vs_dxbc, opts, None, Some((root, layout)), false)
}

/// Translates a title stage with ABI v1 memory semantics and VSPV descriptors.
pub fn translate_graphics_hybrid(
    dxbc: &[u8],
    vs_dxbc: Option<&[u8]>,
    opts: crate::spirv::EmitOptions,
) -> Result<(GraphicsTranslation, Vec<[u32; 6]>), ShaderError> {
    translate_graphics(dxbc, vs_dxbc, opts, None, None, true)
}

fn translate_graphics(
    dxbc: &[u8],
    vs_dxbc: Option<&[u8]>,
    opts: crate::spirv::EmitOptions,
    cache_dir: Option<&std::path::Path>,
    vkd3d: Option<(&crate::rts0::RootSignature, crate::spirv::Vkd3dLayout)>,
    hybrid: bool,
) -> Result<(GraphicsTranslation, Vec<[u32; 6]>), ShaderError> {
    let c = Container::parse(dxbc)?;
    let mut p = GraphicsProgram::from_container(&c)?;
    let mut link_tag = String::new();
    if p.interface.stage == Stage::Pixel
        && let Some(v) = vs_dxbc
    {
        let vc = Container::parse(v)?;
        let osg = match vc.chunk(FourCC::OSG1) {
            Some(ch) => crate::sig::parse(ch.data)?,
            None => vec![],
        };
        let mut h = 0xcbf2_9ce4_8422_2325u64;
        for e in &osg {
            for b in e
                .name
                .bytes()
                .chain([e.index as u8, e.register as u8, e.mask, 0xff])
            {
                h = (h ^ b as u64).wrapping_mul(0x0100_0000_01b3);
            }
        }
        link_tag = format!("-l{h:016x}");
        p.interface.link = Some(osg);
    }
    let cache = cache_dir.and_then(|d| crate::cache::ShaderCache::open(d).ok());
    let key = p
        .hash
        .map(|h| crate::cache::ShaderCache::key(&h, opts) + "-gfx2" + &link_tag);
    let hit = match (&cache, &key) {
        (Some(c), Some(k)) => c.get(k),
        _ => None,
    };
    let mut bindings = p.bindings.clone();
    // Built on cache hits too: the host metadata below comes from the
    // resource analysis.
    let fe = graphics_frontend(&p)?;
    let recorded_all: Vec<u8> = p
        .bindings
        .iter()
        .filter(|b| b.kind != 0x401)
        .map(|b| b.user_sgpr)
        .collect();
    let raw_resource_heaps = fe.resources.resource_heaps(&recorded_all, p.user_sgprs);
    let raw_sampler_tables = fe.resources.sampler_tables().unwrap_or_default();
    let (emitted, relocations) = match hit {
        Some(e) => (e, vec![]),
        None => {
            if hybrid {
                // FSSM can describe root bindings the stage never reads.
                // Only require a title argument for a live input SGPR, stopping
                // each multi-SGPR binding before the next binding or heap SGPR
                // so a live heap at `u + 2` never keeps a dead 4-dword binding.
                let occupied: std::collections::BTreeSet<u8> = recorded_all
                    .iter()
                    .copied()
                    .chain(raw_resource_heaps.iter().copied())
                    .chain(raw_sampler_tables.iter().copied())
                    .collect();
                let live = crate::ir::liveness(&fe.cfg, &fe.insts, !p.interface.wave32);
                if let Some(entry) = live.live_in.first() {
                    bindings.retain(|b| {
                        if b.kind == 0x401 {
                            return true;
                        }
                        let mut span = b.dwords.max(1);
                        for d in 1..span {
                            if b.user_sgpr
                                .checked_add(d)
                                .is_some_and(|r| occupied.contains(&r))
                            {
                                span = d;
                                break;
                            }
                        }
                        (0..span).any(|d| {
                            b.user_sgpr
                                .checked_add(d)
                                .is_some_and(|reg| entry.contains(&crate::ir::Reg::S(reg)))
                        })
                    });
                }
            }
            let (e, relocations) = match vkd3d {
                Some((root, layout)) => {
                    let psv = c
                        .chunk(FourCC::PSV0)
                        .and_then(|ch| crate::psv0::Psv0::parse(ch.data).ok());
                    crate::spirv::emit_vkd3d_reflected(
                        &fe,
                        opts,
                        root,
                        layout,
                        psv.as_ref().map_or(&[], |p| p.resources.as_slice()),
                    )
                }
                None if hybrid => crate::spirv::emit_hybrid(&fe, opts),
                None => crate::spirv::emit(&fe, opts).map(|e| (e, vec![])),
            }
            .map_err(ShaderError::Emit)?;
            if let (Some(c), Some(k)) = (&cache, &key) {
                let _ = c.put(k, &e);
            }
            (e, relocations)
        }
    };
    // The host fills push-constant user words by the stored (s8-based) numbers.
    let base = if p.interface.stage == Stage::Mesh {
        MESH_USER_SGPR_BASE
    } else {
        0
    };
    for b in bindings.iter_mut().filter(|b| b.kind != 0x401) {
        b.user_sgpr -= base;
    }
    let table_extents = fe
        .resources
        .table_extents()
        .into_iter()
        .filter_map(|(sgpr, e)| Some((sgpr.checked_sub(base)?, e)))
        .collect();
    // A table that holds both S# and T#/V# (none in the title corpus) gets
    // no sampler-heap record.
    let sampler_heaps = raw_sampler_tables
        .into_iter()
        .filter_map(|sgpr| sgpr.checked_sub(base))
        .filter(|&sgpr| {
            !bindings
                .iter()
                .any(|b| b.kind == 0x301 && b.user_sgpr == sgpr)
        })
        .collect();
    let resource_heaps = raw_resource_heaps
        .into_iter()
        .filter_map(|sgpr| sgpr.checked_sub(base))
        .collect();
    let root_bound_sgprs = fe
        .resources
        .root_bound_sgprs()
        .into_iter()
        .filter_map(|sgpr| sgpr.checked_sub(base))
        .collect();
    Ok((
        GraphicsTranslation {
            emitted,
            stage: p.interface.stage,
            user_sgprs: p.user_sgprs,
            bindings,
            hash: p.hash,
            vertex_fetch: p.interface.vs.as_ref().is_some_and(|v| v.fetch_shader),
            table_extents,
            sampler_heaps,
            resource_heaps,
            root_bound_sgprs,
        },
        relocations,
    ))
}

/// Front end for a title compute program (FSSM CS record). The launch state
/// that the native PSO descriptor carries in its HwState block is rebuilt
/// from the record (`COMPUTE_PGM_RSRC1` is not stored and is not needed by
/// the translator).
pub fn title_compute_frontend<'a>(
    c: &crate::fssm::ComputeProgram<'a>,
) -> Result<Frontend<'a>, ShaderError> {
    use crate::accc::{BindingRecord, Bindings, HwState, PgmRsrc1, PgmRsrc2, ShaderId};
    let start = crate::fssm::prologue_len(c.code);
    let end = crate::fssm::reachable_end(c.code, start, !c.wave32).unwrap_or(c.code.len());
    let narrow = |v: u32| u16::try_from(v).unwrap_or(u16::MAX);
    let accc = Accc {
        bytes: c.code,
        version: 0,
        sections: vec![],
        hw: HwState {
            ident: [0; 3],
            threads: [
                narrow(c.threads[0]),
                narrow(c.threads[1]),
                narrow(c.threads[2]),
            ],
            flags: if c.wave32 { HwState::WAVE32_FLAG } else { 0 },
            rsrc1: PgmRsrc1::decode(0),
            rsrc2: PgmRsrc2::decode(c.rsrc2),
        },
        id: ShaderId { id: 0, tag: 0 },
        code_section: c.code,
        prologue: None,
        program_start: start,
        program_end: end,
        trailer: None,
        bindings: Bindings {
            version: 0x403,
            code_dwords: (c.code.len() / 4) as u32,
            record_format: 0x440,
            records: c.bindings.iter().map(|b| BindingRecord::Hw(*b)).collect(),
        },
    };
    frontend_from_accc(accc)
}

/// Front end for a title graphics program.
pub fn graphics_frontend(p: &GraphicsProgram) -> Result<Frontend<'_>, ShaderError> {
    use crate::accc::{BindingRecord, Bindings, HwState, PgmRsrc1, PgmRsrc2, ShaderId};
    let g = &p.interface;
    let wave = if g.wave32 { 32 } else { 64 };
    let (threads, lds_field) = match &g.mesh {
        Some(m) => (m.lanes, m.lds_bytes.div_ceil(512).min(0x1ff)),
        None => (wave, 0),
    };
    let accc = Accc {
        bytes: &p.code,
        version: 0,
        sections: vec![],
        hw: HwState {
            ident: [0; 3],
            threads: [threads, 1, 1],
            flags: if g.wave32 { HwState::WAVE32_FLAG } else { 0 },
            rsrc1: PgmRsrc1::decode(0),
            rsrc2: PgmRsrc2::decode((p.user_sgprs as u32 & 0x1f) << 1 | lds_field << 15),
        },
        id: ShaderId { id: 0, tag: 0 },
        code_section: &p.code,
        prologue: None,
        program_start: 0,
        program_end: crate::fssm::reachable_end(&p.code, 0, !g.wave32)?,
        trailer: None,
        bindings: Bindings {
            version: 0x403,
            code_dwords: (p.code.len() / 4) as u32,
            record_format: 0x440,
            records: p.bindings.iter().map(|b| BindingRecord::Hw(*b)).collect(),
        },
    };
    let mut insts = crate::fssm::reachable_insts(&p.code, 0, !g.wave32)?;
    if g.vs.as_ref().is_some_and(|v| v.fetch_shader) {
        let fetch = Operand::Sreg { idx: 4, count: 2 };
        if let Some(i) = insts
            .iter_mut()
            .find(|i| i.name == "s_swappc_b64" && i.src.first() == Some(&fetch))
        {
            i.name = VERTEX_FETCH;
            i.dst.clear();
            i.src.clear();
            i.mods.clear();
        }
    }
    let cfg = Cfg::build(&insts)?;
    let structure = cfg.structure();
    let resources = resources::analyze(&accc, &insts, &cfg);
    Ok(Frontend {
        accc,
        insts,
        cfg,
        structure,
        resources,
        graphics: Some(g.clone()),
    })
}

/// Runs the tranche-1 front end on a DXBC container holding an `ACCC` chunk.
pub fn frontend<'a>(container: &Container<'a>) -> Result<Frontend<'a>, ShaderError> {
    let chunk = container
        .chunk(FourCC::ACCC)
        .ok_or(ShaderError::MissingChunk("ACCC"))?;
    frontend_from_accc(Accc::parse(chunk.data)?)
}

/// [`frontend`] for an already-assembled package (e.g. [`Accc::from_parts`]).
pub fn frontend_from_accc(accc: Accc<'_>) -> Result<Frontend<'_>, ShaderError> {
    let insts = crate::fssm::reachable_insts(accc.program(), 0, !accc.hw.wave32())?;
    let cfg = Cfg::build(&insts)?;
    let structure = cfg.structure();
    let resources = resources::analyze(&accc, &insts, &cfg);
    Ok(Frontend {
        accc,
        insts,
        cfg,
        structure,
        resources,
        graphics: None,
    })
}

/// `vispot-rdna2` implementation of the contract.
#[derive(Debug, Default, Clone)]
pub struct Rdna2Translator {
    pub opts: crate::spirv::EmitOptions,
    /// SPIR-V cache directory (e.g. [`crate::cache::default_dir`]); `None` disables caching.
    pub cache_dir: Option<std::path::PathBuf>,
}

impl ShaderTranslator for Rdna2Translator {
    fn translate(
        &self,
        blob: &[u8],
        reflection: &ShaderMetadata,
    ) -> Result<TranslatedSpirv, ShaderError> {
        let container = Container::parse(blob)?;
        let key = reflection
            .hash
            .map(|h| crate::cache::ShaderCache::key(&h, self.opts));
        let cache = self
            .cache_dir
            .as_ref()
            .and_then(|d| crate::cache::ShaderCache::open(d).ok());
        if let (Some(c), Some(k)) = (&cache, &key)
            && let Some(hit) = c.get(k)
        {
            return Ok(hit);
        }
        let fe = frontend(&container)?;
        let out = crate::spirv::emit(&fe, self.opts).map_err(ShaderError::Emit)?;
        if let (Some(c), Some(k)) = (&cache, &key) {
            // A failed cache write is not a translation failure.
            let _ = c.put(k, &out);
        }
        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::accc::tests::build_fspx;
    use crate::dxbc::tests::build;

    #[test]
    fn translates_and_caches() {
        // s_mov_b32 s0, 0 ; s_endpgm
        let fspx = build_fspx(&[3; 16], &[0xbe80_0380, 0xbf81_0000], true);
        let mut hash = vec![0u8; 4];
        hash.extend([3u8; 16]);
        let blob = build(&[(b"SFI0", &[0; 8]), (b"HASH", &hash), (b"ACCC", &fspx)]);
        let c = Container::parse(&blob).unwrap();
        let fe = frontend(&c).unwrap();
        assert_eq!(fe.insts.len(), 2);
        assert_eq!(fe.cfg.blocks.len(), 1);
        let meta = ShaderMetadata::from_container(&c).unwrap();
        let dir = crate::test_tmp("rdna2-translate");
        let t = Rdna2Translator {
            opts: Default::default(),
            cache_dir: Some(dir.clone()),
        };
        let a = t.translate(&blob, &meta).unwrap();
        assert_eq!(a.words[0], 0x0723_0203);
        assert_eq!(
            (a.local_size, a.subgroup_size, a.lanes_per_invocation),
            ([64, 1, 1], 32, 1)
        );
        assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 2);
        assert_eq!(t.translate(&blob, &meta).unwrap(), a);
        std::fs::remove_dir_all(&dir).unwrap();
        let no_accc = build(&[(b"SFI0", &[0; 8])]);
        assert!(matches!(
            Rdna2Translator::default().translate(&no_accc, &meta),
            Err(ShaderError::MissingChunk("ACCC"))
        ));
    }
}
