//! `PSV0` (DXIL pipeline state validation) chunk parser.
//!
//! Layout (public DirectX Shader Compiler format):
//! `u32 runtime_info_size | PSVRuntimeInfo0..3 | u32 resource_count |
//!  [u32 bind_info_size | PSVResourceBindInfo0/1 * count] |
//!  string table (u32 size + bytes) | semantic index table (u32 count + u32[]) |
//!  [u32 sig_element_size | signature elements ...] | ...`
//!
//! Everything up to and including the signature elements is decoded; the
//! trailing ViewID / dependency bitmaps are kept raw.

use crate::bytes::{Le, ParseError, cstr};

/// DXIL shader stage (`PSVShaderKind`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShaderStage {
    Pixel,
    Vertex,
    Geometry,
    Hull,
    Domain,
    Compute,
    Library,
    RayGeneration,
    Mesh,
    Amplification,
    Other(u8),
}

impl ShaderStage {
    pub fn from_u8(v: u8) -> Self {
        match v {
            0 => ShaderStage::Pixel,
            1 => ShaderStage::Vertex,
            2 => ShaderStage::Geometry,
            3 => ShaderStage::Hull,
            4 => ShaderStage::Domain,
            5 => ShaderStage::Compute,
            6 => ShaderStage::Library,
            7 => ShaderStage::RayGeneration,
            13 => ShaderStage::Mesh,
            14 => ShaderStage::Amplification,
            o => ShaderStage::Other(o),
        }
    }
}

/// `PSVResourceType`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PsvResourceType {
    Invalid,
    Sampler,
    Cbv,
    SrvTyped,
    SrvRaw,
    SrvStructured,
    UavTyped,
    UavRaw,
    UavStructured,
    UavStructuredWithCounter,
    Other(u32),
}

impl PsvResourceType {
    pub fn from_u32(v: u32) -> Self {
        use PsvResourceType::*;
        match v {
            0 => Invalid,
            1 => Sampler,
            2 => Cbv,
            3 => SrvTyped,
            4 => SrvRaw,
            5 => SrvStructured,
            6 => UavTyped,
            7 => UavRaw,
            8 => UavStructured,
            9 => UavStructuredWithCounter,
            o => Other(o),
        }
    }

    /// HLSL register letter for this resource type.
    pub fn register_class(&self) -> char {
        use PsvResourceType::*;
        match self {
            Sampler => 's',
            Cbv => 'b',
            SrvTyped | SrvRaw | SrvStructured => 't',
            UavTyped | UavRaw | UavStructured | UavStructuredWithCounter => 'u',
            _ => '?',
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PsvResource {
    pub res_type: PsvResourceType,
    pub space: u32,
    pub lower_bound: u32,
    pub upper_bound: u32,
    /// DXIL ResourceKind (present with bind-info v1, 24-byte records).
    pub kind: Option<u32>,
    pub flags: Option<u32>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Psv0 {
    pub runtime_info_size: u32,
    /// Raw 16-byte stage union (VS/HS/DS/GS/PS/MS/AS info).
    pub stage_info: [u32; 4],
    pub min_wave_lanes: u32,
    pub max_wave_lanes: u32,
    pub stage: Option<ShaderStage>,
    pub uses_view_id: bool,
    pub sig_input_elements: u8,
    pub sig_output_elements: u8,
    pub sig_patch_const_elements: u8,
    pub num_threads: Option<[u32; 3]>,
    pub entry_name: Option<String>,
    pub resources: Vec<PsvResource>,
    pub string_table: Vec<u8>,
    pub semantic_indices: Vec<u32>,
    pub signature_element_size: Option<u32>,
}

impl Psv0 {
    pub fn parse(data: &[u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "PSV0");
        let info = r.u32(0)?;
        if !(info == 24 || info == 36 || info == 48 || info == 52) {
            return Err(r.invalid(info as u64));
        }
        let base = 4;
        let stage_info = [
            r.u32(base)?,
            r.u32(base + 4)?,
            r.u32(base + 8)?,
            r.u32(base + 12)?,
        ];
        let min_wave_lanes = r.u32(base + 16)?;
        let max_wave_lanes = r.u32(base + 20)?;
        let (mut stage, mut uses_view_id, mut sig_in, mut sig_out, mut sig_pc) =
            (None, false, 0, 0, 0);
        if info >= 36 {
            stage = Some(ShaderStage::from_u8(r.u8(base + 24)?));
            uses_view_id = r.u8(base + 25)? != 0;
            sig_in = r.u8(base + 28)?;
            sig_out = r.u8(base + 29)?;
            sig_pc = r.u8(base + 30)?;
        }
        let num_threads = if info >= 48 {
            Some([r.u32(base + 36)?, r.u32(base + 40)?, r.u32(base + 44)?])
        } else {
            None
        };
        let entry_off = if info >= 52 {
            Some(r.u32(base + 48)?)
        } else {
            None
        };

        let mut p = base + info as usize;
        let count = r.u32(p)?;
        p += 4;
        let mut resources = Vec::new();
        if count > 0 {
            let bind = r.u32(p)? as usize;
            p += 4;
            if bind != 16 && bind != 24 {
                return Err(ParseError::Invalid {
                    what: "PSV0 bind info size",
                    value: bind as u64,
                });
            }
            for i in 0..count as usize {
                let q = p + i * bind;
                resources.push(PsvResource {
                    res_type: PsvResourceType::from_u32(r.u32(q)?),
                    space: r.u32(q + 4)?,
                    lower_bound: r.u32(q + 8)?,
                    upper_bound: r.u32(q + 12)?,
                    kind: if bind >= 24 {
                        Some(r.u32(q + 16)?)
                    } else {
                        None
                    },
                    flags: if bind >= 24 {
                        Some(r.u32(q + 20)?)
                    } else {
                        None
                    },
                });
            }
            p += count as usize * bind;
        }
        // PSV version >= 1 tail (present whenever runtime info >= 36 bytes).
        let (mut string_table, mut semantic_indices, mut signature_element_size) =
            (Vec::new(), Vec::new(), None);
        if info >= 36 && p < data.len() {
            let n = r.u32(p)? as usize;
            string_table = r.bytes(p + 4, n)?.to_vec();
            p += 4 + n;
            let m = r.u32(p)? as usize;
            p += 4;
            for i in 0..m {
                semantic_indices.push(r.u32(p + 4 * i)?);
            }
            p += 4 * m;
            if sig_in as u32 + sig_out as u32 + sig_pc as u32 > 0 {
                signature_element_size = Some(r.u32(p)?);
            }
        }
        let entry_name = entry_off.map(|o| cstr(&string_table, o as usize));
        Ok(Psv0 {
            runtime_info_size: info,
            stage_info,
            min_wave_lanes,
            max_wave_lanes,
            stage,
            uses_view_id,
            sig_input_elements: sig_in,
            sig_output_elements: sig_out,
            sig_patch_const_elements: sig_pc,
            num_threads,
            entry_name,
            resources,
            string_table,
            semantic_indices,
            signature_element_size,
        })
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// Builds a compute-shader PSV0 (RuntimeInfo3, bind info v1).
    pub fn build_cs(threads: [u32; 3], entry: &str, res: &[[u32; 6]]) -> Vec<u8> {
        let mut w: Vec<u32> = vec![
            52,
            0,
            0,
            0,
            0,
            0,
            u32::MAX,
            5,
            0,
            0,
            threads[0],
            threads[1],
            threads[2],
            1,
        ];
        w.push(res.len() as u32);
        if !res.is_empty() {
            w.push(24);
            for r in res {
                w.extend_from_slice(r);
            }
        }
        let mut strings = vec![0u8];
        strings.extend_from_slice(entry.as_bytes());
        strings.push(0);
        while strings.len() % 4 != 0 {
            strings.push(0);
        }
        w.push(strings.len() as u32);
        let mut out: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        out.extend_from_slice(&strings);
        out.extend_from_slice(&0u32.to_le_bytes());
        out
    }

    #[test]
    fn parses_compute_psv0() {
        let blob = build_cs(
            [64, 1, 1],
            "fsr_rcas_pass",
            &[[2, 0, 0, 0, 13, 0], [6, 0, 11, 11, 2, 0]],
        );
        let p = Psv0::parse(&blob).unwrap();
        assert_eq!(p.stage, Some(ShaderStage::Compute));
        assert_eq!(p.num_threads, Some([64, 1, 1]));
        assert_eq!(p.entry_name.as_deref(), Some("fsr_rcas_pass"));
        assert_eq!(p.resources.len(), 2);
        assert_eq!(p.resources[1].res_type, PsvResourceType::UavTyped);
        assert_eq!(p.resources[1].res_type.register_class(), 'u');
        assert_eq!(p.resources[1].kind, Some(2));
        assert_eq!(p.max_wave_lanes, u32::MAX);
    }

    #[test]
    fn rejects_unknown_runtime_info_size() {
        let mut blob = build_cs([1, 1, 1], "x", &[]);
        blob[0] = 40;
        assert!(Psv0::parse(&blob).is_err());
    }
}
