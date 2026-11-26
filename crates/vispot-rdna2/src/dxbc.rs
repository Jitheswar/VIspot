//! DXBC container parsing and in-memory discovery inside PE images.
//!
//! Layout (little endian):
//!
//! | off | size | field                                   |
//! |-----|------|-----------------------------------------|
//! | 0   | 4    | `"DXBC"`                                 |
//! | 4   | 16   | digest (zero in the Xbox FidelityFX dll) |
//! | 20  | 2+2  | version major / minor (`1.0`)            |
//! | 24  | 4    | total container size                     |
//! | 28  | 4    | chunk count                              |
//! | 32  | 4*n  | chunk offsets (from container start)     |
//!
//! Each chunk is `FourCC (4) | size (4) | payload (size)`.

use crate::bytes::{Le, ParseError};
use std::fmt;

/// A four-character chunk code, stored as the little-endian `u32` of its bytes.
#[derive(Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct FourCC(pub [u8; 4]);

impl FourCC {
    pub const DXBC: FourCC = FourCC(*b"DXBC");
    pub const ACCC: FourCC = FourCC(*b"ACCC");
    pub const SFI0: FourCC = FourCC(*b"SFI0");
    pub const ISG1: FourCC = FourCC(*b"ISG1");
    pub const OSG1: FourCC = FourCC(*b"OSG1");
    pub const PSV0: FourCC = FourCC(*b"PSV0");
    pub const RTS0: FourCC = FourCC(*b"RTS0");
    pub const HASH: FourCC = FourCC(*b"HASH");
    pub const DXIL: FourCC = FourCC(*b"DXIL");
    pub const PRIV: FourCC = FourCC(*b"PRIV");
    pub const STAT: FourCC = FourCC(*b"STAT");
    pub const ILDN: FourCC = FourCC(*b"ILDN");

    pub fn as_str(&self) -> String {
        self.0
            .iter()
            .map(|&b| if b.is_ascii_graphic() { b as char } else { '?' })
            .collect()
    }
}

impl fmt::Debug for FourCC {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.as_str())
    }
}

impl fmt::Display for FourCC {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.as_str())
    }
}

/// One chunk of a DXBC container.
#[derive(Debug, Clone, Copy)]
pub struct Chunk<'a> {
    pub fourcc: FourCC,
    /// Offset of the chunk header from the start of the container.
    pub offset: u32,
    /// Payload (excluding the 8-byte chunk header).
    pub data: &'a [u8],
}

/// A parsed DXBC container borrowing its bytes.
#[derive(Debug, Clone)]
pub struct Container<'a> {
    /// Exactly `total_size` bytes starting at the `DXBC` magic.
    pub bytes: &'a [u8],
    pub digest: [u8; 16],
    pub version: (u16, u16),
    pub chunks: Vec<Chunk<'a>>,
}

/// Upper bound on chunk counts; real containers have <= 16.
const MAX_CHUNKS: u32 = 64;

impl<'a> Container<'a> {
    /// Parses a container starting at `data[0]`. `data` may extend past the
    /// container; only `total_size` bytes are borrowed.
    pub fn parse(data: &'a [u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "DXBC header");
        let magic = r.u32(0)?;
        if r.bytes(0, 4)? != b"DXBC" {
            return Err(ParseError::BadMagic {
                what: "DXBC",
                found: magic,
            });
        }
        let mut digest = [0u8; 16];
        digest.copy_from_slice(r.bytes(4, 16)?);
        let version = (r.u16(20)?, r.u16(22)?);
        let total = r.u32(24)? as usize;
        let count = r.u32(28)?;
        if count > MAX_CHUNKS {
            return Err(r.invalid(count as u64));
        }
        let header_end = 32 + 4 * count as usize;
        if total < header_end || total > data.len() {
            return Err(ParseError::Invalid {
                what: "DXBC total size",
                value: total as u64,
            });
        }
        let bytes = &data[..total];
        let c = Le::new(bytes, "DXBC chunk");
        let mut chunks = Vec::with_capacity(count as usize);
        for i in 0..count as usize {
            let off = c.u32(32 + 4 * i)? as usize;
            if off < header_end {
                return Err(ParseError::Invalid {
                    what: "DXBC chunk offset",
                    value: off as u64,
                });
            }
            let fourcc = FourCC(c.bytes(off, 4)?.try_into().unwrap());
            let size = c.u32(off + 4)? as usize;
            let payload = c.bytes(off + 8, size)?;
            chunks.push(Chunk {
                fourcc,
                offset: off as u32,
                data: payload,
            });
        }
        Ok(Container {
            bytes,
            digest,
            version,
            chunks,
        })
    }

    pub fn chunk(&self, fourcc: FourCC) -> Option<&Chunk<'a>> {
        self.chunks.iter().find(|c| c.fourcc == fourcc)
    }

    pub fn fourccs(&self) -> Vec<FourCC> {
        self.chunks.iter().map(|c| c.fourcc).collect()
    }
}

/// A container found while scanning a file image.
#[derive(Debug, Clone)]
pub struct Located<'a> {
    /// Byte offset of the `DXBC` magic within the scanned buffer.
    pub file_offset: usize,
    /// PE section containing the container, if the buffer is a PE image.
    pub section: Option<String>,
    /// Relative virtual address (file offset mapped through the section table).
    pub rva: Option<u64>,
    pub container: Container<'a>,
}

/// Scans an arbitrary byte buffer for well-formed DXBC containers.
/// Matches that fail structural validation are skipped; scanning resumes
/// after each accepted container (containers never overlap).
pub fn scan(data: &[u8]) -> Vec<(usize, Container<'_>)> {
    let mut out = Vec::new();
    let mut pos = 0usize;
    while let Some(rel) = find(&data[pos..], b"DXBC") {
        let at = pos + rel;
        match Container::parse(&data[at..]) {
            Ok(c) => {
                pos = at + c.bytes.len();
                out.push((at, c));
            }
            Err(_) => pos = at + 4,
        }
    }
    out
}

/// Scans a PE file image in memory. Only bytes inside raw section data are
/// searched; each hit is annotated with its section name and RVA.
pub fn scan_pe(file: &[u8]) -> Result<Vec<Located<'_>>, object::Error> {
    use object::read::pe::PeFile64;
    use object::{Object, ObjectSection};
    let pe = PeFile64::parse(file)?;
    let mut out = Vec::new();
    for section in pe.sections() {
        let Some((start, size)) = section.file_range() else {
            continue;
        };
        let (start, size) = (start as usize, size as usize);
        let Some(raw) = file.get(start..start + size) else {
            continue;
        };
        let name = section.name().unwrap_or("?").to_string();
        for (off, container) in scan(raw) {
            out.push(Located {
                file_offset: start + off,
                section: Some(name.clone()),
                rva: Some(section.address() - pe.relative_address_base() + off as u64),
                container,
            });
        }
    }
    Ok(out)
}

fn find(hay: &[u8], needle: &[u8]) -> Option<usize> {
    hay.windows(needle.len()).position(|w| w == needle)
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// Builds a synthetic DXBC container from `(fourcc, payload)` pairs.
    pub fn build(chunks: &[(&[u8; 4], &[u8])]) -> Vec<u8> {
        let header = 32 + 4 * chunks.len();
        let mut body = Vec::new();
        let mut offsets = Vec::new();
        for (cc, payload) in chunks {
            offsets.push((header + body.len()) as u32);
            body.extend_from_slice(*cc);
            body.extend_from_slice(&(payload.len() as u32).to_le_bytes());
            body.extend_from_slice(payload);
        }
        let mut out = Vec::new();
        out.extend_from_slice(b"DXBC");
        out.extend_from_slice(&[0u8; 16]);
        out.extend_from_slice(&1u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&((header + body.len()) as u32).to_le_bytes());
        out.extend_from_slice(&(chunks.len() as u32).to_le_bytes());
        for o in offsets {
            out.extend_from_slice(&o.to_le_bytes());
        }
        out.extend_from_slice(&body);
        out
    }

    #[test]
    fn parses_synthetic_container() {
        let blob = build(&[(b"SFI0", &[0; 8]), (b"HASH", &[7; 20])]);
        let c = Container::parse(&blob).unwrap();
        assert_eq!(c.version, (1, 0));
        assert_eq!(c.fourccs(), vec![FourCC::SFI0, FourCC::HASH]);
        assert_eq!(c.chunk(FourCC::HASH).unwrap().data, &[7; 20]);
        assert_eq!(c.chunk(FourCC::HASH).unwrap().offset, 32 + 8 + 16);
        assert!(c.chunk(FourCC::ACCC).is_none());
    }

    #[test]
    fn rejects_corrupt_containers() {
        let mut blob = build(&[(b"SFI0", &[0; 8])]);
        assert!(Container::parse(&blob[..blob.len() - 1]).is_err());
        blob[28] = 200; // chunk count
        assert!(Container::parse(&blob).is_err());
        assert!(matches!(
            Container::parse(b"DXBX"),
            Err(ParseError::Truncated { .. }) | Err(ParseError::BadMagic { .. })
        ));
    }

    #[test]
    fn scan_skips_false_positives_and_finds_back_to_back() {
        let a = build(&[(b"SFI0", &[1; 8])]);
        let b = build(&[(b"HASH", &[2; 20])]);
        let mut hay = b"junkDXBCjunk".to_vec();
        let a_at = hay.len();
        hay.extend_from_slice(&a);
        let b_at = hay.len();
        hay.extend_from_slice(&b);
        hay.extend_from_slice(b"DXBC");
        let found = scan(&hay);
        assert_eq!(
            found.iter().map(|f| f.0).collect::<Vec<_>>(),
            vec![a_at, b_at]
        );
    }
}
