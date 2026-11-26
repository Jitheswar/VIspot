//! Read-only access to the local shader corpus (game files).
//!
//! The game directory comes from `vispot::resolve_game_dir` (`VISPOT_GAME_DIR`
//! or `.vispot.local`). Files are only ever opened read-only into memory;
//! nothing is written, copied or extracted. Callers (tests, the report tool)
//! must treat a missing game directory as "skip", never as failure.

use crate::ParseError;
use crate::accc::Accc;
use crate::dxbc::{Container, FourCC, Located, scan_pe};
use crate::psv0::Psv0;
use crate::rts0::RootSignature;
use std::path::{Path, PathBuf};

/// The FidelityFX upscaler DLL that ships native `ACCC` shaders.
pub const FIDELITYFX_DLL: &str = "amd_fidelityfx_upscaler_xbox.dll";
/// The main executable (stripped `DXIL` + `PRIV` containers).
pub const GAME_EXE: &str = "game_scarlett_master.exe";

/// Resolves the game directory, returning `None` when it is not configured
/// or does not exist on this machine.
pub fn game_dir() -> Option<PathBuf> {
    let start = std::env::current_dir().ok()?;
    let dir = vispot::resolve_game_dir(&start)
        .or_else(|_| vispot::resolve_game_dir(Path::new(env!("CARGO_MANIFEST_DIR"))))
        .ok()?;
    dir.is_dir().then_some(dir)
}

/// Reads one game file into memory (read-only open), or `None` if absent.
pub fn read_game_file(name: &str) -> Option<Vec<u8>> {
    let path = game_dir()?.join(name);
    std::fs::read(path).ok()
}

/// One parsed FidelityFX compute shader.
#[derive(Debug, Clone)]
pub struct AcccShader<'a> {
    /// Position among the containers of the file (scan order).
    pub index: usize,
    pub located: Located<'a>,
    pub accc: Accc<'a>,
    pub psv0: Option<Psv0>,
    pub rts0: Option<RootSignature>,
    /// Digest from the `HASH` chunk (bytes 4..20 of the payload).
    pub hash: Option<[u8; 16]>,
}

impl AcccShader<'_> {
    /// PSV0 entry-point name, e.g. `fsr_rcas_pass`.
    pub fn entry(&self) -> String {
        self.psv0
            .as_ref()
            .and_then(|p| p.entry_name.clone())
            .unwrap_or_else(|| format!("shader{}", self.index))
    }
}

/// Parses every DXBC container with an `ACCC` chunk in a PE image.
pub fn accc_shaders(pe: &[u8]) -> Result<Vec<AcccShader<'_>>, ParseError> {
    let located = scan_pe(pe).map_err(|_| ParseError::Invalid {
        what: "PE image",
        value: 0,
    })?;
    let mut out = Vec::new();
    for (index, loc) in located.into_iter().enumerate() {
        let c: &Container = &loc.container;
        let Some(chunk) = c.chunk(FourCC::ACCC) else {
            continue;
        };
        let accc = Accc::parse(chunk.data)?;
        let psv0 = c
            .chunk(FourCC::PSV0)
            .map(|ch| Psv0::parse(ch.data))
            .transpose()?;
        let rts0 = c
            .chunk(FourCC::RTS0)
            .map(|ch| RootSignature::parse(ch.data))
            .transpose()?;
        let hash = c
            .chunk(FourCC::HASH)
            .and_then(|h| h.data.get(4..20))
            .map(|d| d.try_into().unwrap());
        out.push(AcccShader {
            index,
            located: loc,
            accc,
            psv0,
            rts0,
            hash,
        });
    }
    Ok(out)
}
