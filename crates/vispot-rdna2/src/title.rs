//! Title shader corpus: the packed DXBC records inside `shaders.rpf`.
//!
//! `shaders.rpf` stores RAGE effect files whose shader blobs are individually
//! deflated records (found by in-memory scanning; the archive is never
//! extracted and nothing is written):
//!
//! ```text
//! +0  u16 0xdce7   record magic
//! +2  u16 13       record version (only 13 observed)
//! +4  u32 packed size
//! +8  u32 unpacked size
//! +12 raw deflate stream (RFC 1951) -> one DXBC container
//! ```
//!
//! Every container has `SFI0 ISG1 OSG1 PSV0 HASH DXIL PRIV`. The `DXIL` chunk
//! is stripped (`XDAT` + `NOBC`); its `XBCH` entry (XDAT id 0x0d) is a zlib
//! stream holding the native program package, an `FSSM` blob ([`crate::fssm`]).

use crate::ParseError;
use crate::dxbc::{Container, FourCC};
use crate::dxil::{DxilChunk, XBCH_MAGIC};

pub const SHADERS_RPF: &str = "shaders.rpf";
pub const RECORD_MAGIC: [u8; 4] = [0xe7, 0xdc, 0x0d, 0x00];

/// One packed record located in the archive.
#[derive(Debug, Clone, Copy)]
pub struct PackedRecord<'a> {
    /// File offset of the record magic.
    pub offset: usize,
    pub packed: &'a [u8],
    pub unpacked_size: usize,
}

impl PackedRecord<'_> {
    /// Inflates the record into its DXBC container bytes.
    pub fn inflate(&self) -> Option<Vec<u8>> {
        let out =
            miniz_oxide::inflate::decompress_to_vec_with_limit(self.packed, self.unpacked_size)
                .ok()?;
        (out.len() == self.unpacked_size && out.starts_with(b"DXBC")).then_some(out)
    }
}

/// Finds every plausible packed record (header sanity only; callers inflate).
pub fn scan(file: &[u8]) -> Vec<PackedRecord<'_>> {
    let mut out = vec![];
    let mut pos = 0;
    while let Some(i) = find(&file[pos..], &RECORD_MAGIC).map(|i| i + pos) {
        pos = i + 1;
        let Some(h) = file.get(i..i + 12) else { break };
        let packed = u32::from_le_bytes(h[4..8].try_into().unwrap()) as usize;
        let size = u32::from_le_bytes(h[8..12].try_into().unwrap()) as usize;
        if packed == 0 || !(32..=64 << 20).contains(&size) || i + 12 + packed > file.len() {
            continue;
        }
        out.push(PackedRecord {
            offset: i,
            packed: &file[i + 12..i + 12 + packed],
            unpacked_size: size,
        });
        pos = i + 12 + packed;
    }
    out
}

fn find(hay: &[u8], needle: &[u8; 4]) -> Option<usize> {
    let mut i = 0;
    while let Some(k) = hay[i..].iter().position(|&b| b == needle[0]) {
        let at = i + k;
        if hay.get(at..at + 4) == Some(needle) {
            return Some(at);
        }
        i = at + 1;
    }
    None
}

/// The inflated `FSSM` package of a title container (from `DXIL`/`XBCH`).
pub fn fssm_bytes(c: &Container<'_>) -> Result<Vec<u8>, ParseError> {
    let dxil = c.chunk(FourCC::DXIL).ok_or(ParseError::Invalid {
        what: "missing DXIL chunk",
        value: 0,
    })?;
    let d = DxilChunk::parse(dxil.data)?;
    let x = d
        .xdat
        .iter()
        .find(|e| e.id == 0x0d)
        .ok_or(ParseError::Invalid {
            what: "XDAT without XBCH entry",
            value: 0,
        })?;
    let body = &dxil.data[x.offset as usize..(x.offset + x.size) as usize];
    let w = |o: usize| u32::from_le_bytes(body[o..o + 4].try_into().unwrap());
    if body.len() < 24 || w(0) != XBCH_MAGIC {
        return Err(ParseError::Invalid {
            what: "XBCH header",
            value: 0,
        });
    }
    let (packed, unpacked) = (w(8) as usize, w(16) as usize);
    let z = body.get(24..24 + packed).ok_or(ParseError::Invalid {
        what: "XBCH size",
        value: packed as u64,
    })?;
    let out =
        miniz_oxide::inflate::decompress_to_vec_zlib_with_limit(z, unpacked).map_err(|_| {
            ParseError::Invalid {
                what: "XBCH zlib stream",
                value: 0,
            }
        })?;
    if out.len() != unpacked {
        return Err(ParseError::Invalid {
            what: "XBCH unpacked size",
            value: out.len() as u64,
        });
    }
    Ok(out)
}

/// Shader stage from the DXIL program version (PSV shader kind).
pub fn shader_kind(c: &Container<'_>) -> Option<u16> {
    let d = c.chunk(FourCC::DXIL)?;
    Some((u32::from_le_bytes(d.data.get(0..4)?.try_into().ok()?) >> 16) as u16)
}

/// Reads `shaders.rpf` (read-only, whole file in memory) or `None`.
pub fn read_archive() -> Option<Vec<u8>> {
    crate::corpus::read_game_file(SHADERS_RPF)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn scans_and_inflates_a_synthetic_record() {
        let dxbc = crate::dxbc::tests::build(&[(b"SFI0", &[0; 8])]);
        let packed = miniz_oxide::deflate::compress_to_vec(&dxbc, 6);
        let mut file = vec![0x55u8; 37];
        file.extend(RECORD_MAGIC);
        file.extend((packed.len() as u32).to_le_bytes());
        file.extend((dxbc.len() as u32).to_le_bytes());
        file.extend(&packed);
        file.extend([0xe7, 0xdc, 0x0d]);
        let recs = scan(&file);
        assert_eq!(recs.len(), 1);
        assert_eq!(recs[0].offset, 37);
        assert_eq!(recs[0].inflate().unwrap(), dxbc);
    }
}
