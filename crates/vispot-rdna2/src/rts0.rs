//! `RTS0` (serialized D3D12 root signature) chunk parser, versions 1.0 and 1.1.
//!
//! Layout: `u32 version | u32 num_params | u32 params_offset |
//! u32 num_static_samplers | u32 samplers_offset | u32 flags`; parameters are
//! `{type, visibility, payload_offset}` (12 bytes), static samplers 52 bytes.
//! All offsets are relative to the chunk payload.

use crate::bytes::{Le, ParseError};

pub const VERSION_1_0: u32 = 1;
pub const VERSION_1_1: u32 = 2;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RangeType {
    Srv,
    Uav,
    Cbv,
    Sampler,
}

impl RangeType {
    fn from_u32(v: u32) -> Result<Self, ParseError> {
        Ok(match v {
            0 => RangeType::Srv,
            1 => RangeType::Uav,
            2 => RangeType::Cbv,
            3 => RangeType::Sampler,
            o => {
                return Err(ParseError::Invalid {
                    what: "RTS0 range type",
                    value: o as u64,
                });
            }
        })
    }

    pub fn register_class(&self) -> char {
        match self {
            RangeType::Srv => 't',
            RangeType::Uav => 'u',
            RangeType::Cbv => 'b',
            RangeType::Sampler => 's',
        }
    }
}

/// `D3D12_DESCRIPTOR_RANGE1` (flags = 0 for v1.0).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct DescriptorRange {
    pub range_type: RangeType,
    /// `u32::MAX` = unbounded.
    pub num_descriptors: u32,
    pub base_register: u32,
    pub space: u32,
    pub flags: u32,
    /// `u32::MAX` = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND.
    pub offset_in_table: u32,
}

pub const APPEND: u32 = u32::MAX;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ParameterKind {
    Table(Vec<DescriptorRange>),
    Constants {
        register: u32,
        space: u32,
        num_values: u32,
    },
    Cbv {
        register: u32,
        space: u32,
        flags: u32,
    },
    Srv {
        register: u32,
        space: u32,
        flags: u32,
    },
    Uav {
        register: u32,
        space: u32,
        flags: u32,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Parameter {
    pub kind: ParameterKind,
    /// D3D12_SHADER_VISIBILITY (0 = ALL).
    pub visibility: u32,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct StaticSampler {
    pub filter: u32,
    pub address: [u32; 3],
    pub mip_lod_bias: f32,
    pub max_anisotropy: u32,
    pub comparison: u32,
    pub border_color: u32,
    pub min_lod: f32,
    pub max_lod: f32,
    pub register: u32,
    pub space: u32,
    pub visibility: u32,
}

#[derive(Debug, Clone, PartialEq)]
pub struct RootSignature {
    pub version: u32,
    pub flags: u32,
    pub parameters: Vec<Parameter>,
    pub static_samplers: Vec<StaticSampler>,
}

impl RootSignature {
    pub fn parse(data: &[u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "RTS0");
        let version = r.u32(0)?;
        if version != VERSION_1_0 && version != VERSION_1_1 {
            return Err(r.invalid(version as u64));
        }
        let (np, po, ns, so, flags) = (
            r.u32(4)?,
            r.u32(8)? as usize,
            r.u32(12)?,
            r.u32(16)? as usize,
            r.u32(20)?,
        );
        if np > 64 || ns > 2048 {
            return Err(r.invalid(np.max(ns) as u64));
        }
        let mut parameters = Vec::new();
        for i in 0..np as usize {
            let q = po + 12 * i;
            let (ty, visibility, off) = (r.u32(q)?, r.u32(q + 4)?, r.u32(q + 8)? as usize);
            let kind = match ty {
                0 => {
                    let (nr, ro) = (r.u32(off)?, r.u32(off + 4)? as usize);
                    if nr > 1024 {
                        return Err(r.invalid(nr as u64));
                    }
                    let stride = if version == VERSION_1_1 { 24 } else { 20 };
                    let mut ranges = Vec::new();
                    for k in 0..nr as usize {
                        let b = ro + stride * k;
                        let (flags, offset_in_table) = if version == VERSION_1_1 {
                            (r.u32(b + 16)?, r.u32(b + 20)?)
                        } else {
                            (0, r.u32(b + 16)?)
                        };
                        ranges.push(DescriptorRange {
                            range_type: RangeType::from_u32(r.u32(b)?)?,
                            num_descriptors: r.u32(b + 4)?,
                            base_register: r.u32(b + 8)?,
                            space: r.u32(b + 12)?,
                            flags,
                            offset_in_table,
                        });
                    }
                    ParameterKind::Table(ranges)
                }
                1 => ParameterKind::Constants {
                    register: r.u32(off)?,
                    space: r.u32(off + 4)?,
                    num_values: r.u32(off + 8)?,
                },
                2..=4 => {
                    let (register, space) = (r.u32(off)?, r.u32(off + 4)?);
                    let flags = if version == VERSION_1_1 {
                        r.u32(off + 8)?
                    } else {
                        0
                    };
                    match ty {
                        2 => ParameterKind::Cbv {
                            register,
                            space,
                            flags,
                        },
                        3 => ParameterKind::Srv {
                            register,
                            space,
                            flags,
                        },
                        _ => ParameterKind::Uav {
                            register,
                            space,
                            flags,
                        },
                    }
                }
                o => {
                    return Err(ParseError::Invalid {
                        what: "RTS0 parameter type",
                        value: o as u64,
                    });
                }
            };
            parameters.push(Parameter { kind, visibility });
        }
        let mut static_samplers = Vec::new();
        for i in 0..ns as usize {
            let b = so + 52 * i;
            let f = |k: usize| r.u32(b + 4 * k);
            static_samplers.push(StaticSampler {
                filter: f(0)?,
                address: [f(1)?, f(2)?, f(3)?],
                mip_lod_bias: f32::from_bits(f(4)?),
                max_anisotropy: f(5)?,
                comparison: f(6)?,
                border_color: f(7)?,
                min_lod: f32::from_bits(f(8)?),
                max_lod: f32::from_bits(f(9)?),
                register: f(10)?,
                space: f(11)?,
                visibility: f(12)?,
            });
        }
        Ok(RootSignature {
            version,
            flags,
            parameters,
            static_samplers,
        })
    }

    /// Resolves the descriptor-table slot of `(class, register, space)` for a
    /// table parameter, applying `OFFSET_APPEND` semantics. Returns
    /// `(parameter index, slot index within the table)`.
    pub fn table_slot(&self, class: RangeType, register: u32, space: u32) -> Option<(usize, u32)> {
        for (pi, p) in self.parameters.iter().enumerate() {
            let ParameterKind::Table(ranges) = &p.kind else {
                continue;
            };
            let mut next = 0u32;
            for r in ranges {
                let start = if r.offset_in_table == APPEND {
                    next
                } else {
                    r.offset_in_table
                };
                let n = r.num_descriptors;
                if r.range_type == class
                    && r.space == space
                    && register >= r.base_register
                    && (n == u32::MAX || register < r.base_register.saturating_add(n))
                {
                    return Some((pi, start + (register - r.base_register)));
                }
                next = if n == u32::MAX { start } else { start + n };
            }
        }
        None
    }

    /// Index of the root CBV parameter bound to `b<register>, space`.
    pub fn root_cbv(&self, register: u32, space: u32) -> Option<usize> {
        self.parameters.iter().position(
            |p| matches!(p.kind, ParameterKind::Cbv { register: r, space: s, .. } if r == register && s == space),
        )
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// v1.1 root signature: UAV table (u0..u12), SRV table (t0..t20), CBVs b0..b1, one static sampler.
    pub fn build_fsr_like() -> Vec<u8> {
        let mut w: Vec<u32> = vec![VERSION_1_1, 4, 24, 1, 0, 0];
        // params at 24: 4 * 12 bytes = 48 -> payloads at 72
        let p_tab0 = 72u32;
        let p_tab1 = p_tab0 + 8 + 24;
        let p_cbv0 = p_tab1 + 8 + 24;
        let p_cbv1 = p_cbv0 + 12;
        let samplers = p_cbv1 + 12;
        w[4] = samplers;
        w.extend([0, 0, p_tab0, 0, 0, p_tab1, 2, 0, p_cbv0, 2, 0, p_cbv1]);
        w.extend([1, p_tab0 + 8, 1, 13, 0, 0, 0, APPEND]);
        w.extend([1, p_tab1 + 8, 0, 21, 0, 0, 0, APPEND]);
        w.extend([0, 0, 0, 1, 0, 0]);
        w.extend([21, 3, 3, 3, 0, 16, 4, 0, 0, 0x7f7fffff, 0, 0, 0]);
        w.iter().flat_map(|x| x.to_le_bytes()).collect()
    }

    #[test]
    fn parses_v11_signature() {
        let rs = RootSignature::parse(&build_fsr_like()).unwrap();
        assert_eq!(rs.version, VERSION_1_1);
        assert_eq!(rs.parameters.len(), 4);
        let ParameterKind::Table(r) = &rs.parameters[0].kind else {
            panic!()
        };
        assert_eq!(r[0].range_type, RangeType::Uav);
        assert_eq!(r[0].num_descriptors, 13);
        assert_eq!(
            rs.parameters[3].kind,
            ParameterKind::Cbv {
                register: 1,
                space: 0,
                flags: 0
            }
        );
        assert_eq!(rs.static_samplers.len(), 1);
        assert_eq!(rs.static_samplers[0].address, [3, 3, 3]);
        assert_eq!(rs.table_slot(RangeType::Uav, 11, 0), Some((0, 11)));
        assert_eq!(rs.table_slot(RangeType::Srv, 17, 0), Some((1, 17)));
        assert_eq!(rs.table_slot(RangeType::Srv, 21, 0), None);
        assert_eq!(rs.root_cbv(1, 0), Some(3));
    }

    #[test]
    fn append_offsets_accumulate() {
        let rs = RootSignature {
            version: VERSION_1_1,
            flags: 0,
            parameters: vec![Parameter {
                visibility: 0,
                kind: ParameterKind::Table(vec![
                    DescriptorRange {
                        range_type: RangeType::Srv,
                        num_descriptors: 1,
                        base_register: 6,
                        space: 0,
                        flags: 0,
                        offset_in_table: APPEND,
                    },
                    DescriptorRange {
                        range_type: RangeType::Srv,
                        num_descriptors: 2,
                        base_register: 17,
                        space: 0,
                        flags: 0,
                        offset_in_table: APPEND,
                    },
                ]),
            }],
            static_samplers: vec![],
        };
        assert_eq!(rs.table_slot(RangeType::Srv, 6, 0), Some((0, 0)));
        assert_eq!(rs.table_slot(RangeType::Srv, 18, 0), Some((0, 2)));
    }

    #[test]
    fn rejects_bad_version() {
        let mut b = build_fsr_like();
        b[0] = 9;
        assert!(RootSignature::parse(&b).is_err());
    }
}
