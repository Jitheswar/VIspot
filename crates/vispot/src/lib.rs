pub mod pe;

use std::env;
use std::fs;
use std::io::{self, Read};
use std::path::{Path, PathBuf};

/// Errors returned while resolving or validating the game directory.
#[derive(Debug)]
pub enum ConfigError {
    NotFound,
    Io(io::Error),
    InvalidFormat(String),
    MissingExecutable(PathBuf),
}

impl std::fmt::Display for ConfigError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            ConfigError::NotFound => write!(
                f,
                "VISPOT_GAME_DIR is not set and .vispot.local was not found"
            ),
            ConfigError::Io(e) => write!(f, "I/O error: {e}"),
            ConfigError::InvalidFormat(msg) => write!(f, "invalid .vispot.local: {msg}"),
            ConfigError::MissingExecutable(p) => {
                write!(f, "expected executable not found at {}", p.display())
            }
        }
    }
}

impl std::error::Error for ConfigError {}

impl From<io::Error> for ConfigError {
    fn from(err: io::Error) -> Self {
        ConfigError::Io(err)
    }
}

/// Resolves the game directory from `VISPOT_GAME_DIR` or `.vispot.local`.
///
/// Precedence:
/// 1. `VISPOT_GAME_DIR` environment variable (if non-empty).
/// 2. `.vispot.local` in `start_dir` or any ancestor directory.
pub fn resolve_game_dir(start_dir: &Path) -> Result<PathBuf, ConfigError> {
    if let Ok(val) = env::var("VISPOT_GAME_DIR") {
        let trimmed = val.trim();
        if !trimmed.is_empty() {
            return Ok(PathBuf::from(trimmed));
        }
    }

    for dir in start_dir.ancestors() {
        let candidate = dir.join(".vispot.local");
        if candidate.is_file() {
            let content = fs::read_to_string(&candidate)?;
            return parse_vispot_local(&content);
        }
    }

    Err(ConfigError::NotFound)
}

/// Parses `VISPOT_GAME_DIR=/path` from `.vispot.local` contents.
pub fn parse_vispot_local(content: &str) -> Result<PathBuf, ConfigError> {
    for line in content.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if let Some(rest) = line.strip_prefix("VISPOT_GAME_DIR=") {
            let path = rest.trim().trim_matches('"').trim_matches('\'');
            if path.is_empty() {
                return Err(ConfigError::InvalidFormat(
                    "VISPOT_GAME_DIR value is empty".to_string(),
                ));
            }
            return Ok(PathBuf::from(path));
        }
    }
    Err(ConfigError::InvalidFormat(
        "missing VISPOT_GAME_DIR=... entry".to_string(),
    ))
}

/// Performs a read-only sanity check that `game_scarlett_master.exe` is a PE32+ x86-64 binary.
pub fn verify_pe32plus_x64(exe_path: &Path) -> Result<(), ConfigError> {
    if !exe_path.is_file() {
        return Err(ConfigError::MissingExecutable(exe_path.to_path_buf()));
    }

    let mut file = fs::File::open(exe_path)?;
    let mut header = [0u8; 4096];
    let n = file.read(&mut header)?;
    if n < 0x40 || &header[0..2] != b"MZ" {
        return Err(ConfigError::InvalidFormat("missing MZ header".to_string()));
    }
    let lfanew = u32::from_le_bytes(header[0x3C..0x40].try_into().unwrap()) as usize;
    if lfanew + 26 > n || &header[lfanew..lfanew + 4] != b"PE\0\0" {
        return Err(ConfigError::InvalidFormat(
            "missing PE signature".to_string(),
        ));
    }
    let machine = u16::from_le_bytes(header[lfanew + 4..lfanew + 6].try_into().unwrap());
    let magic = u16::from_le_bytes(header[lfanew + 24..lfanew + 26].try_into().unwrap());
    if machine != 0x8664 || magic != 0x020b {
        return Err(ConfigError::InvalidFormat(format!(
            "unexpected PE machine=0x{machine:04x} magic=0x{magic:04x}"
        )));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_vispot_local_line() {
        let parsed = parse_vispot_local("# comment\nVISPOT_GAME_DIR=/tmp/example\n").unwrap();
        assert_eq!(parsed, PathBuf::from("/tmp/example"));
    }

    #[test]
    fn rejects_missing_key() {
        assert!(parse_vispot_local("OTHER=123\n").is_err());
    }
}
