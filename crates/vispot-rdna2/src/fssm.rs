//! `FSSM` — the native program package of title shaders (from `XBCH`).
//!
//! Recovered empirically from the 26,503-container `shaders.rpf` corpus;
//! every field below is cross-checked against the DXBC signatures and the
//! code by `tests/title_corpus.rs` (see `analysis/rdna2-translator.md` §10).
//! "Body" offsets are relative to package `+0x10`.
//!
//! ```text
//! +0x00 'FSSM', u16 1, u16 1, u32 package size
//! +0x10 u64 6                      hardware stage count
//! +0x18 u64 stage[6]               body offset of each hardware stage record
//!                                  (LS HS ES GS VS PS); 0xdeadbeefdeadbeef = absent
//! stage record r (package offset):
//!   r+0x00 u64 code offset (body)  r+0x08 u64 code size
//!   r+0x14 u32 flags: [5] wave32, [2] fetch shader at s[4:5], [23:16] user SGPRs
//!   r+0x30 u64 binding records (body) r+0x3c u32 binding count
//!          (5 dwords each: kind, table dword offset, register, dimension,
//!           dwords | user_sgpr << 8 | root_param << 16 — the ACCC layout)
//!   VS: r+0x78  5-byte fetch records {6, sig register, mask, first VGPR, ncomp-1}
//!       r+0x118 u32 fetch record count
//!       r+0x11c 6-byte param records {6 | 7 clip | 8 cull, sig register, param, ..}
//!       r+0x1dc u32 param count       r+0x1e0 u32 SPI_SHADER_PGM_RSRC2_VS
//!   PS: r+0x78  8-byte interpolant records {6, sig register, mask, slot}{..}
//!       r+0x178 u32 interpolant count  r+0x17c u32 SPI_SHADER_PGM_RSRC2_PS
//!       r+0x188 u32 SPI_PS_INPUT_ENA   r+0x18c u32 DB_SHADER_CONTROL
//!       r+0x190 u32 CB_SHADER_MASK
//!       r+0x1a0 8 x MRT export block (404 bytes): u32 patch dword offset
//!               (0xffffffff = MRT unused), then 10 variants (one per
//!               SPI_SHADER_COL_FORMAT 0..9) of 10 dwords: 4 ALU dwords,
//!               2 `exp` dwords, 4 padding.
//! ```
//!
//! Compute containers (DXIL kind 5) leave all six hardware stages absent
//! and put the CS record at stage-table entry 11 (`+0x70`):
//!
//! ```text
//!   r+0x00 u64 code offset (body)  r+0x08 u64 code size   r+0x14 u32 flags (as above)
//!   r+0x30 u64 binding records     r+0x3c u32 binding count (5 dwords each)
//!   r+0x78 u32 COMPUTE_PGM_RSRC2   r+0x7c u32 threads x, r+0x80 y, r+0x84 z
//! ```
//!
//! Mesh containers (DXIL kind 13) leave the six hardware stages absent and
//! put the mesh (NGG) record at stage-table entry 8 (`+0x58`). It shares the
//! VS layout for its outputs; the mesh launch block sits at `r+0x49c`:
//!
//! ```text
//!   r+0x00 u64 code offset (body)  r+0x08 u64 code size   r+0x14 u32 flags (as above)
//!   r+0x30 u64 binding records     r+0x3c u32 binding count
//!   r+0x4c u32 LDS bytes
//!   r+0x11c 6-byte output records (VS param layout)  r+0x1dc u32 count
//!   r+0x1e0 SPI_VS_OUT_CONFIG, SPI_SHADER_POS_FORMAT, PA_CL_VS_OUT_CNTL, ...
//!   r+0x49c u16 lanes, u16 max vertices; r+0x4a0 u16 max primitives,
//!           u8 user SGPRs, u8 topology (2 = triangles)
//! ```
//!
//! Binding-record SGPR numbers of a mesh program count from `s8` (the
//! merged-shader user data); `s0..s7` are system SGPRs (`s3` = wave info).
//!
//! The stored PS code contains one variant at each patch site; the driver
//! patches the variant matching the render-target format. The translator
//! patches the lossless `32_ABGR` variant (9) and lets Vulkan convert.

use crate::bytes::{Le, ParseError};
use crate::isa::Decoder;

pub const FSSM_MAGIC: u32 = u32::from_le_bytes(*b"FSSM");
pub const ABSENT: u64 = 0xdead_beef_dead_beef;
/// Body offsets are relative to this package offset.
pub const BODY: usize = 0x10;
/// `SPI_SHADER_COL_FORMAT` value of the full-precision 4 x 32-bit export.
pub const COL_32_ABGR: usize = 9;

/// Hardware stage slots of the stage table.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum HwStage {
    Ls,
    Hs,
    Es,
    Gs,
    Vs,
    Ps,
}

impl HwStage {
    pub const ALL: [HwStage; 6] = [
        HwStage::Ls,
        HwStage::Hs,
        HwStage::Es,
        HwStage::Gs,
        HwStage::Vs,
        HwStage::Ps,
    ];
}

/// A resource binding record (same fields as ACCC `HwBinding`).
pub type Binding = crate::accc::HwBinding;

/// VS fetch-shader record: attribute with signature register `reg` arrives in
/// VGPRs `vgpr .. vgpr + ncomp`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FetchRecord {
    pub reg: u8,
    pub mask: u8,
    pub vgpr: u8,
    pub ncomp: u8,
}

/// Kind of a VS export parameter.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ParamKind {
    Generic,
    ClipDistance,
    CullDistance,
    Other(u8),
}

/// VS parameter export `param` carries output-signature register `reg`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ParamRecord {
    pub kind: ParamKind,
    pub reg: u8,
    pub param: u8,
}

/// PS interpolant record: attribute `slot` (the `v_interp` attr index) is
/// input-signature register `reg`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct InterpRecord {
    pub slot: u8,
    pub reg: u8,
    pub mask: u8,
    /// Second record dword (interpolation flags; not needed for translation).
    pub flags: u32,
}

/// One MRT's export patch block.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MrtExport {
    pub mrt: u8,
    /// Byte offset of the patch site within the stage code.
    pub patch_offset: usize,
    /// Per `SPI_SHADER_COL_FORMAT` variant: 4 ALU dwords + 2 `exp` dwords.
    pub variants: [[u32; 6]; 10],
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct VsInfo {
    pub fetch_shader: bool,
    pub fetch: Vec<FetchRecord>,
    pub params: Vec<ParamRecord>,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct PsInfo {
    pub input_ena: u32,
    pub db_shader_control: u32,
    pub cb_shader_mask: u32,
    pub interps: Vec<InterpRecord>,
    pub mrts: Vec<MrtExport>,
}

/// One hardware stage program.
#[derive(Debug, Clone)]
pub struct StageProgram<'a> {
    pub stage: HwStage,
    /// Package offset of the stage record.
    pub record: usize,
    /// Code bytes (hash prologue + program + `s_code_end` padding).
    pub code: &'a [u8],
    pub wave32: bool,
    pub user_sgprs: u8,
    pub bindings: Vec<Binding>,
    pub vs: Option<VsInfo>,
    pub ps: Option<PsInfo>,
}

#[derive(Debug, Clone)]
pub struct Fssm<'a> {
    pub bytes: &'a [u8],
    pub stages: Vec<StageProgram<'a>>,
    pub compute: Option<ComputeProgram<'a>>,
    pub mesh: Option<MeshProgram<'a>>,
}

/// Stage-table index of the compute record.
pub const CS_ENTRY: usize = 11;
/// Stage-table index of the mesh (NGG) record.
pub const MS_ENTRY: usize = 8;

/// The mesh program of an MS container (lane n exports vertex n and
/// primitive n; `s_sendmsg GS_ALLOC_REQ` sets the counts).
#[derive(Debug, Clone)]
pub struct MeshProgram<'a> {
    pub record: usize,
    pub code: &'a [u8],
    pub wave32: bool,
    /// User SGPRs counted from `s8`.
    pub user_sgprs: u8,
    /// Binding records as stored (SGPR numbers relative to `s8`).
    pub bindings: Vec<Binding>,
    pub lds_bytes: u32,
    pub params: Vec<ParamRecord>,
    pub lanes: u16,
    pub max_vertices: u16,
    pub max_primitives: u16,
    pub topology: u8,
}

/// The compute program of a CS container.
#[derive(Debug, Clone)]
pub struct ComputeProgram<'a> {
    pub record: usize,
    /// Code bytes (two-triple hash prologue + program + padding).
    pub code: &'a [u8],
    pub wave32: bool,
    pub user_sgprs: u8,
    pub rsrc2: u32,
    pub threads: [u32; 3],
    pub bindings: Vec<Binding>,
}

fn binding_at(r: &Le, at: usize) -> Result<Binding, ParseError> {
    let packed = r.u32(at + 16)?;
    Ok(Binding {
        kind: r.u32(at)?,
        table_dword_offset: r.u32(at + 4)?,
        register: r.u32(at + 8)?,
        dimension: r.u32(at + 12)?,
        dwords: packed as u8,
        user_sgpr: (packed >> 8) as u8,
        root_param: (packed >> 16) as u8,
    })
}

impl<'a> Fssm<'a> {
    pub fn parse(data: &'a [u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "FSSM");
        let magic = r.u32(0)?;
        if magic != FSSM_MAGIC {
            return Err(ParseError::BadMagic {
                what: "FSSM",
                found: magic,
            });
        }
        if r.u32(4)? != 0x0101 || r.u64(0x10)? != 6 {
            return Err(r.invalid(r.u32(4)? as u64));
        }
        let mut stages = vec![];
        for (k, &stage) in HwStage::ALL.iter().enumerate() {
            let p = r.u64(0x18 + 8 * k)?;
            if p == ABSENT {
                continue;
            }
            let rec = BODY + p as usize;
            let off = r.u64(rec)? as usize;
            let size = r.u64(rec + 8)? as usize;
            let code = r.bytes(BODY + off, size)?;
            let flags = r.u32(rec + 0x14)?;
            let mut bindings = vec![];
            if r.u64(rec + 0x30)? != ABSENT {
                let base = BODY + r.u64(rec + 0x30)? as usize;
                let n = r.u32(rec + 0x3c)? as usize;
                if n > 256 {
                    return Err(r.invalid(n as u64));
                }
                for i in 0..n {
                    bindings.push(binding_at(&r, base + 20 * i)?);
                }
            }
            let (mut vs, mut ps) = (None, None);
            match stage {
                HwStage::Vs | HwStage::Es => vs = Some(parse_vs(&r, rec, flags)?),
                HwStage::Ps => ps = Some(parse_ps(&r, rec)?),
                _ => {}
            }
            stages.push(StageProgram {
                stage,
                record: rec,
                code,
                wave32: flags & 0x20 != 0,
                user_sgprs: (flags >> 16) as u8,
                bindings,
                vs,
                ps,
            });
        }
        let mut compute = None;
        let p = r.u64(0x18 + 8 * CS_ENTRY)?;
        if p != ABSENT && stages.is_empty() {
            let rec = BODY + p as usize;
            let off = r.u64(rec)? as usize;
            let size = r.u64(rec + 8)? as usize;
            let flags = r.u32(rec + 0x14)?;
            let mut bindings = vec![];
            if r.u64(rec + 0x30)? != ABSENT {
                let base = BODY + r.u64(rec + 0x30)? as usize;
                let n = r.u32(rec + 0x3c)? as usize;
                if n > 256 {
                    return Err(r.invalid(n as u64));
                }
                for i in 0..n {
                    bindings.push(binding_at(&r, base + 20 * i)?);
                }
            }
            compute = Some(ComputeProgram {
                record: rec,
                code: r.bytes(BODY + off, size)?,
                wave32: flags & 0x20 != 0,
                user_sgprs: (flags >> 16) as u8,
                rsrc2: r.u32(rec + 0x78)?,
                threads: [r.u32(rec + 0x7c)?, r.u32(rec + 0x80)?, r.u32(rec + 0x84)?],
                bindings,
            });
        }
        let mut mesh = None;
        let p = r.u64(0x18 + 8 * MS_ENTRY)?;
        if p != ABSENT && stages.is_empty() {
            let rec = BODY + p as usize;
            let off = r.u64(rec)? as usize;
            let size = r.u64(rec + 8)? as usize;
            let flags = r.u32(rec + 0x14)?;
            let mut bindings = vec![];
            if r.u64(rec + 0x30)? != ABSENT {
                let base = BODY + r.u64(rec + 0x30)? as usize;
                let n = r.u32(rec + 0x3c)? as usize;
                if n > 256 {
                    return Err(r.invalid(n as u64));
                }
                for i in 0..n {
                    bindings.push(binding_at(&r, base + 20 * i)?);
                }
            }
            let launch = r.u32(rec + 0x49c)?;
            let limits = r.u32(rec + 0x4a0)?;
            mesh = Some(MeshProgram {
                record: rec,
                code: r.bytes(BODY + off, size)?,
                wave32: flags & 0x20 != 0,
                user_sgprs: (flags >> 16) as u8,
                bindings,
                lds_bytes: r.u32(rec + 0x4c)?,
                params: parse_params(&r, rec)?,
                lanes: launch as u16,
                max_vertices: (launch >> 16) as u16,
                max_primitives: limits as u16,
                topology: (limits >> 24) as u8,
            });
        }
        Ok(Fssm {
            bytes: data,
            stages,
            compute,
            mesh,
        })
    }

    pub fn stage(&self, s: HwStage) -> Option<&StageProgram<'a>> {
        self.stages.iter().find(|p| p.stage == s)
    }
}

fn parse_vs(r: &Le, rec: usize, flags: u32) -> Result<VsInfo, ParseError> {
    let nfetch = r.u32(rec + 0x118)? as usize;
    let nparam = r.u32(rec + 0x1dc)? as usize;
    if nfetch > 32 || nparam > 32 {
        return Err(r.invalid((nfetch.max(nparam)) as u64));
    }
    let mut fetch = vec![];
    for k in 0..nfetch {
        let b = r.bytes(rec + 0x78 + 5 * k, 5)?;
        if b[0] != 6 {
            return Err(r.invalid(b[0] as u64));
        }
        fetch.push(FetchRecord {
            reg: b[1],
            mask: b[2],
            vgpr: b[3],
            ncomp: b[4] + 1,
        });
    }
    Ok(VsInfo {
        fetch_shader: flags & 4 != 0,
        fetch,
        params: parse_params(r, rec)?,
    })
}

/// VS / mesh output records (`r+0x11c`, count at `r+0x1dc`).
fn parse_params(r: &Le, rec: usize) -> Result<Vec<ParamRecord>, ParseError> {
    let nparam = r.u32(rec + 0x1dc)? as usize;
    if nparam > 32 {
        return Err(r.invalid(nparam as u64));
    }
    let mut params = vec![];
    for k in 0..nparam {
        let b = r.bytes(rec + 0x11c + 6 * k, 6)?;
        params.push(ParamRecord {
            kind: match b[0] {
                6 => ParamKind::Generic,
                7 => ParamKind::ClipDistance,
                8 => ParamKind::CullDistance,
                o => ParamKind::Other(o),
            },
            reg: b[1],
            param: b[2],
        });
    }
    Ok(params)
}

fn parse_ps(r: &Le, rec: usize) -> Result<PsInfo, ParseError> {
    let n = r.u32(rec + 0x178)? as usize;
    if n > 32 {
        return Err(r.invalid(n as u64));
    }
    let mut interps = vec![];
    for k in 0..n {
        let w0 = r.u32(rec + 0x78 + 8 * k)?;
        interps.push(InterpRecord {
            reg: (w0 >> 8) as u8,
            mask: (w0 >> 16) as u8,
            slot: (w0 >> 24) as u8,
            flags: r.u32(rec + 0x7c + 8 * k)?,
        });
    }
    let mut mrts = vec![];
    for m in 0..8 {
        let base = rec + 0x1a0 + 404 * m;
        let patch = r.u32(base)?;
        if patch == u32::MAX {
            continue;
        }
        let mut variants = [[0u32; 6]; 10];
        for (v, var) in variants.iter_mut().enumerate() {
            for (k, w) in var.iter_mut().enumerate() {
                *w = r.u32(base + 4 + 40 * v + 4 * k)?;
            }
        }
        mrts.push(MrtExport {
            mrt: m as u8,
            patch_offset: 4 * patch as usize,
            variants,
        });
    }
    Ok(PsInfo {
        input_ena: r.u32(rec + 0x188)?,
        db_shader_control: r.u32(rec + 0x18c)?,
        cb_shader_mask: r.u32(rec + 0x190)?,
        interps,
        mrts,
    })
}

/// `SPI_PS_INPUT_ENA` bit -> VGPR count, in hardware packing order
/// (PERSP_SAMPLE/CENTER/CENTROID/PULL, LINEAR_SAMPLE/CENTER/CENTROID,
/// LINE_STIPPLE, POS_X/Y/Z/W, FRONT_FACE, ANCILLARY, SAMPLE_COVERAGE, POS_FIXED_PT).
const ENA_VGPRS: [u32; 16] = [2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1];

/// First VGPR of each enabled `SPI_PS_INPUT_ENA` field.
pub fn ps_vgpr_layout(ena: u32) -> [Option<u32>; 16] {
    let mut out = [None; 16];
    let mut next = 0;
    for (bit, &n) in ENA_VGPRS.iter().enumerate() {
        if ena >> bit & 1 != 0 {
            out[bit] = Some(next);
            next += n;
        }
    }
    out
}

/// Number of input VGPRs the hardware loads for `SPI_PS_INPUT_ENA`.
pub fn ps_vgpr_count(ena: u32) -> u32 {
    (0..16)
        .filter(|b| ena >> b & 1 != 0)
        .map(|b| ENA_VGPRS[b])
        .sum()
}

/// 16-byte shader digest from the first two prologue triples (FSSM code
/// carries two; resident native code carries a third, marker triple). The
/// encoding is that of [`crate::accc::Prologue`].
pub fn code_digest(code: &[u8]) -> Option<[u8; 16]> {
    let w = |i: usize| -> Option<u32> {
        Some(u32::from_le_bytes(
            code.get(4 * i..4 * i + 4)?.try_into().ok()?,
        ))
    };
    let mut d = [0u8; 16];
    for h in 0..2 {
        let (w0, w1, w2) = (w(3 * h)?, w(3 * h + 1)?, w(3 * h + 2)?);
        if w0 >> 16 != 0xd580 || (w1 >> 18 & 0x1ff) != 0xff {
            return None;
        }
        let o = 8 * h;
        d[o] = w0 as u8;
        d[o + 1] = (w0 >> 8) as u8;
        d[o + 2] = w1 as u8;
        d[o + 3] = (w1 >> 9) as u8;
        d[o + 4..o + 8].copy_from_slice(&w2.to_le_bytes());
    }
    Some(d)
}

/// Byte length of the leading hash prologue (`v_nop_e64` + literal, 12 bytes each).
pub fn prologue_len(code: &[u8]) -> usize {
    let mut at = 0;
    while at + 12 <= code.len() {
        let w = u32::from_le_bytes(code[at..at + 4].try_into().unwrap());
        let w1 = u32::from_le_bytes(code[at + 4..at + 8].try_into().unwrap());
        if w >> 16 != 0xd580 || (w1 >> 18 & 0x1ff) != 0xff {
            break;
        }
        at += 12;
    }
    at
}

/// End (exclusive byte offset) of the code reachable from `start`, following
/// branches; trailing inline data and padding are excluded.
pub fn reachable_end(
    code: &[u8],
    start: usize,
    wave64: bool,
) -> Result<usize, crate::isa::DecodeError> {
    Ok(reachable_insts(code, start, wave64)?
        .iter()
        .map(|i| i.offset as usize + i.size as usize)
        .max()
        .unwrap_or(start)
        .max(start))
}

/// The instructions reachable from `start` (following branches and
/// `s_getpc_b64`-resolved long branches), in address order. Inline data
/// between code runs (e.g. constant tables read code-relative) is skipped.
/// Offsets are relative to `code`.
pub fn reachable_insts(
    code: &[u8],
    start: usize,
    wave64: bool,
) -> Result<Vec<crate::isa::Instruction>, crate::isa::DecodeError> {
    let d = Decoder { wave64 };
    let mut seen = std::collections::BTreeMap::new();
    let mut work = vec![start];
    while let Some(mut at) = work.pop() {
        // Straight-line run decoded so far: resolves `s_getpc_b64` + add +
        // `s_setpc_b64` long branches to their constant target.
        let mut run: Vec<crate::isa::Instruction> = vec![];
        while at < code.len() && !seen.contains_key(&at) {
            let i = d.decode(code, at)?;
            let next = at + i.size as usize;
            let mut stop = i.is_terminator() || i.name == "s_code_end";
            if let Some(t) = i.branch_target() {
                work.push(t as usize);
                stop |= i.name == "s_branch";
            }
            let setpc = i.name == "s_setpc_b64";
            stop |= setpc;
            seen.insert(at, i.clone());
            run.push(i);
            if setpc && let Some(t) = crate::cfg::resolve_setpc(&run, run.len() - 1) {
                work.push(t as usize);
            }
            if stop {
                break;
            }
            at = next;
        }
    }
    Ok(seen.into_values().collect())
}

impl StageProgram<'_> {
    /// Code image for translation: PS export sites patched with the
    /// `32_ABGR` variant and the hash prologue removed (trailing inline data
    /// and padding kept).
    /// Branch offsets are PC-relative, so stripping the prologue is
    /// position-safe for the remaining program.
    pub fn translation_code(&self) -> Result<Vec<u8>, ParseError> {
        let mut code = self.code.to_vec();
        if let Some(ps) = &self.ps {
            for m in &ps.mrts {
                let at = m.patch_offset;
                if at + 24 > code.len() {
                    return Err(ParseError::Invalid {
                        what: "FSSM export patch offset",
                        value: at as u64,
                    });
                }
                for (k, w) in m.variants[COL_32_ABGR].iter().enumerate() {
                    code[at + 4 * k..at + 4 * k + 4].copy_from_slice(&w.to_le_bytes());
                }
            }
        }
        let p = prologue_len(&code);
        // Decoded by reachability (inline data after or between code runs is
        // skipped); the bytes after the reachable end stay: they hold the
        // constant tables code-relative (`s_getpc_b64`) loads read.
        reachable_end(&code, p, !self.wave32).map_err(|_| ParseError::Invalid {
            what: "FSSM code decode",
            value: 0,
        })?;
        Ok(code[p..].to_vec())
    }

    /// True when the stored export site holds one of the variants (sanity check).
    pub fn export_sites_consistent(&self) -> bool {
        let Some(ps) = &self.ps else { return true };
        ps.mrts.iter().all(|m| {
            let Some(site) = self.code.get(m.patch_offset..m.patch_offset + 24) else {
                return false;
            };
            let w: Vec<u32> = site
                .as_chunks::<4>()
                .0
                .iter()
                .map(|c| u32::from_le_bytes(*c))
                .collect();
            m.variants.iter().any(|v| v[..] == w[..])
        })
    }
}
