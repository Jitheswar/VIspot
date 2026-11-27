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

/// Digest index entry: the hash-prologue digest of a container's stage
/// program and where its packed record lives. Lets a host find the DXBC of
/// a shader it only has as resident native code (`native.rs`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IndexEntry {
    pub digest: [u8; 16],
    pub offset: u64,
    pub packed: u32,
    pub unpacked: u32,
}

/// Indexes every stage program (graphics stages and CS) of every record.
/// Inflates all records once, in parallel.
pub fn build_index(file: &[u8]) -> Vec<IndexEntry> {
    let recs = scan(file);
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    let mut out: Vec<IndexEntry> = std::thread::scope(|sc| {
        let hs: Vec<_> = recs
            .chunks(recs.len().div_ceil(threads).max(1))
            .map(|chunk| {
                sc.spawn(move || {
                    let mut v = vec![];
                    for rec in chunk {
                        let Some(dxbc) = rec.inflate() else { continue };
                        let Ok(c) = Container::parse(&dxbc) else {
                            continue;
                        };
                        let Ok(raw) = fssm_bytes(&c) else { continue };
                        let Ok(f) = crate::fssm::Fssm::parse(&raw) else {
                            continue;
                        };
                        let codes = f
                            .stages
                            .iter()
                            .map(|s| s.code)
                            .chain(f.compute.as_ref().map(|c| c.code))
                            .chain(f.mesh.as_ref().map(|m| m.code));
                        for code in codes {
                            if let Some(digest) = crate::fssm::code_digest(code) {
                                v.push(IndexEntry {
                                    digest,
                                    offset: rec.offset as u64,
                                    packed: rec.packed.len() as u32,
                                    unpacked: rec.unpacked_size as u32,
                                });
                            }
                        }
                    }
                    v
                })
            })
            .collect();
        hs.into_iter()
            .flat_map(|h| h.join().unwrap_or_default())
            .collect()
    });
    out.sort_by_key(|e| (e.digest, e.offset));
    out.dedup_by_key(|e| e.digest);
    out
}

/// Reads and inflates one indexed record from the archive (read-only, in memory).
pub fn read_record(path: &std::path::Path, e: &IndexEntry) -> Option<Vec<u8>> {
    use std::io::{Read, Seek, SeekFrom};
    let mut f = std::fs::File::open(path).ok()?;
    f.seek(SeekFrom::Start(e.offset + 12)).ok()?;
    let mut packed = vec![0; e.packed as usize];
    f.read_exact(&mut packed).ok()?;
    PackedRecord {
        offset: e.offset as usize,
        packed: &packed,
        unpacked_size: e.unpacked as usize,
    }
    .inflate()
}

/// Reads `shaders.rpf` (read-only, whole file in memory) or `None`.
pub fn read_archive() -> Option<Vec<u8>> {
    crate::corpus::read_game_file(SHADERS_RPF)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn index_round_trips_and_reads_records() {
        let dxbc = crate::dxbc::tests::build(&[(b"SFI0", &[0; 8])]);
        let packed = miniz_oxide::deflate::compress_to_vec(&dxbc, 6);
        let mut file = vec![0x55u8; 5];
        file.extend(RECORD_MAGIC);
        file.extend((packed.len() as u32).to_le_bytes());
        file.extend((dxbc.len() as u32).to_le_bytes());
        file.extend(&packed);
        let e = IndexEntry {
            digest: [9; 16],
            offset: 5,
            packed: packed.len() as u32,
            unpacked: dxbc.len() as u32,
        };
        let path = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("../../target")
            .join(format!("title-index-test-{}.bin", std::process::id()));
        std::fs::write(&path, &file).unwrap();
        let got = read_record(&path, &e);
        let _ = std::fs::remove_file(&path);
        assert_eq!(got, Some(dxbc));
        // A record without FSSM is not indexed.
        assert!(build_index(&file).is_empty());
    }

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
