//! The frozen `ShaderTranslator` contract (analysis/architecture.md §3) and
//! the tranche-1 front-end pipeline that feeds it.
//!
//! `Rdna2Translator::translate` runs the complete front end (container ->
//! ACCC -> decode -> CFG -> resources) and then returns
//! [`ShaderError::EmissionUnimplemented`]: SPIR-V emission is tranche 2. It
//! never returns placeholder SPIR-V.

use crate::ParseError;
use crate::accc::Accc;
use crate::cfg::{Cfg, CfgError, Structure};
use crate::dxbc::{Container, FourCC};
use crate::isa::{DecodeError, Instruction, decode_all};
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

/// Translated output (populated from tranche 2 on).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranslatedSpirv {
    pub words: Vec<u32>,
    /// Required subgroup size (wave size) for `VK_EXT_subgroup_size_control`.
    pub subgroup_size: u32,
    pub local_size: [u32; 3],
}

#[derive(Debug)]
pub enum ShaderError {
    Parse(ParseError),
    MissingChunk(&'static str),
    Decode(DecodeError),
    Cfg(CfgError),
    /// Front end succeeded; SPIR-V emission is not implemented yet (tranche 2).
    EmissionUnimplemented,
}

impl fmt::Display for ShaderError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            ShaderError::Parse(e) => write!(f, "container: {e}"),
            ShaderError::MissingChunk(c) => write!(f, "missing {c} chunk"),
            ShaderError::Decode(e) => write!(f, "decode: {e}"),
            ShaderError::Cfg(e) => write!(f, "cfg: {e}"),
            ShaderError::EmissionUnimplemented => {
                write!(f, "SPIR-V emission not implemented (tranche 2)")
            }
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

/// Everything the front end knows about one ACCC shader.
#[derive(Debug, Clone)]
pub struct Frontend<'a> {
    pub accc: Accc<'a>,
    pub insts: Vec<Instruction>,
    pub cfg: Cfg,
    pub structure: Structure,
    pub resources: Report,
}

/// Runs the tranche-1 front end on a DXBC container holding an `ACCC` chunk.
pub fn frontend<'a>(container: &Container<'a>) -> Result<Frontend<'a>, ShaderError> {
    let chunk = container
        .chunk(FourCC::ACCC)
        .ok_or(ShaderError::MissingChunk("ACCC"))?;
    let accc = Accc::parse(chunk.data)?;
    let insts = decode_all(accc.program(), !accc.hw.wave32())?;
    let cfg = Cfg::build(&insts)?;
    let structure = cfg.structure();
    let resources = resources::analyze(&accc, &insts, &cfg);
    Ok(Frontend {
        accc,
        insts,
        cfg,
        structure,
        resources,
    })
}

/// `vispot-rdna2` implementation of the contract.
#[derive(Debug, Default, Clone, Copy)]
pub struct Rdna2Translator;

impl ShaderTranslator for Rdna2Translator {
    fn translate(
        &self,
        blob: &[u8],
        _reflection: &ShaderMetadata,
    ) -> Result<TranslatedSpirv, ShaderError> {
        let container = Container::parse(blob)?;
        frontend(&container)?;
        Err(ShaderError::EmissionUnimplemented)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::accc::tests::build_fspx;
    use crate::dxbc::tests::build;

    #[test]
    fn frontend_runs_and_emission_is_explicitly_unimplemented() {
        // s_mov_b32 s0, 0 ; s_endpgm
        let fspx = build_fspx(&[3; 16], &[0xbe80_0380, 0xbf81_0000], true);
        let blob = build(&[(b"SFI0", &[0; 8]), (b"ACCC", &fspx)]);
        let c = Container::parse(&blob).unwrap();
        let fe = frontend(&c).unwrap();
        assert_eq!(fe.insts.len(), 2);
        assert_eq!(fe.cfg.blocks.len(), 1);
        let meta = ShaderMetadata::from_container(&c).unwrap();
        assert!(matches!(
            Rdna2Translator.translate(&blob, &meta),
            Err(ShaderError::EmissionUnimplemented)
        ));
        let no_accc = build(&[(b"SFI0", &[0; 8])]);
        assert!(matches!(
            Rdna2Translator.translate(&no_accc, &meta),
            Err(ShaderError::MissingChunk("ACCC"))
        ));
    }
}
