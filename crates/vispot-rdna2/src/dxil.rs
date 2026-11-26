//! Description of the stripped `DXIL` chunks (+ `PRIV`) embedded in
//! `game_scarlett_master.exe`.
//!
//! The DXIL program header is the public DXC layout:
//! `u32 program_version (kind << 16 | major << 4 | minor) | u32 size_in_dwords |
//!  'DXIL' | u32 dxil_version | u32 bitcode_offset (from 'DXIL') | u32 bitcode_size`.
//!
//! In the Xbox build the "bitcode" is the 4-byte marker `NOBC` and the space
//! between the header and the marker is an `XDAT` table:
//! `'XDAT' | u32 count | u32 table_bytes | {u32 id, u32 offset, u32 size} * count`
//! where offsets are relative to the DXIL chunk payload. Observed ids:
//! `0x12` (16-byte hash), `0x0d` (`XBCH` zlib-compressed blob: version, packed
//! size, unpacked size, then a `78 9c` zlib stream), `0x07` (tail block that
//! ends with the `NOBC` marker).

use crate::bytes::{Le, ParseError};

pub const DXIL_MAGIC: u32 = u32::from_le_bytes(*b"DXIL");
pub const XDAT_MAGIC: u32 = u32::from_le_bytes(*b"XDAT");
pub const XBCH_MAGIC: u32 = u32::from_le_bytes(*b"XBCH");

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct XdatEntry {
    pub id: u32,
    pub offset: u32,
    pub size: u32,
}

/// `XBCH` compressed-blob header (XDAT id 0x0d).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Xbch {
    pub version: u32,
    pub packed_size: u32,
    pub unpacked_size: u32,
    /// True when the payload begins with a zlib header (`78 9c`/`78 da`/`78 01`).
    pub zlib: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DxilChunk {
    /// PSVShaderKind encoded in the program version (0 PS, 1 VS, 5 CS, ...).
    pub shader_kind: u16,
    pub shader_model: (u8, u8),
    pub size_dwords: u32,
    pub dxil_version: u32,
    pub bitcode_offset: u32,
    pub bitcode_size: u32,
    /// True when the bitcode is LLVM IR (`BC\xc0\xde`).
    pub has_llvm_bitcode: bool,
    /// True when the bitcode is the `NOBC` (no bitcode) marker.
    pub stripped: bool,
    pub xdat: Vec<XdatEntry>,
    pub xbch: Option<Xbch>,
}

impl DxilChunk {
    pub fn parse(data: &[u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "DXIL");
        let pv = r.u32(0)?;
        let size_dwords = r.u32(4)?;
        let magic = r.u32(8)?;
        if magic != DXIL_MAGIC {
            return Err(ParseError::BadMagic {
                what: "DXIL",
                found: magic,
            });
        }
        let dxil_version = r.u32(12)?;
        let bitcode_offset = r.u32(16)?;
        let bitcode_size = r.u32(20)?;
        let bc = r.bytes(8 + bitcode_offset as usize, bitcode_size as usize)?;
        let has_llvm_bitcode = bc.starts_with(b"BC\xc0\xde");
        let stripped = bc == b"NOBC";
        let mut xdat = Vec::new();
        let mut xbch = None;
        if r.u32(24).ok() == Some(XDAT_MAGIC) {
            let count = r.u32(28)?;
            if count > 64 {
                return Err(r.invalid(count as u64));
            }
            for i in 0..count as usize {
                let e = XdatEntry {
                    id: r.u32(36 + 12 * i)?,
                    offset: r.u32(40 + 12 * i)?,
                    size: r.u32(44 + 12 * i)?,
                };
                r.bytes(e.offset as usize, e.size as usize)?;
                if r.u32(e.offset as usize).ok() == Some(XBCH_MAGIC) {
                    let o = e.offset as usize;
                    let z = r.bytes(o + 24, 2).unwrap_or(&[0, 0]);
                    xbch = Some(Xbch {
                        version: r.u32(o + 4)?,
                        packed_size: r.u32(o + 8)?,
                        unpacked_size: r.u32(o + 16)?,
                        zlib: z[0] == 0x78 && matches!(z[1], 0x01 | 0x5e | 0x9c | 0xda),
                    });
                }
                xdat.push(e);
            }
        }
        Ok(DxilChunk {
            shader_kind: (pv >> 16) as u16,
            shader_model: ((pv >> 4 & 0xf) as u8, (pv & 0xf) as u8),
            size_dwords,
            dxil_version,
            bitcode_offset,
            bitcode_size,
            has_llvm_bitcode,
            stripped,
            xdat,
            xbch,
        })
    }
}

/// The 12-byte `PRIV` chunk paired with stripped DXIL. The executable checks
/// for the `dc e2` prefix (see `analysis/shader-format.md`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PrivChunk {
    pub words: [u32; 3],
}

impl PrivChunk {
    pub fn parse(data: &[u8]) -> Result<Self, ParseError> {
        let r = Le::new(data, "PRIV");
        if data.len() != 12 {
            return Err(r.invalid(data.len() as u64));
        }
        Ok(PrivChunk {
            words: [r.u32(0)?, r.u32(4)?, r.u32(8)?],
        })
    }

    /// Bytes 0..2 == `dc e2`, the tag the executable looks for.
    pub fn has_xbox_tag(&self) -> bool {
        self.words[0] & 0xffff == 0xe2dc
    }

    /// Byte 2 (0 or 1 in the corpus; differs between paired shaders).
    pub fn variant(&self) -> u8 {
        (self.words[0] >> 16) as u8
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn build_stripped() -> Vec<u8> {
        // header (24) + XDAT (12 + 12*2) + hash(16) + XBCH(24 + 4) + tail(8 with NOBC)
        let mut w: Vec<u32> = vec![0x0001_0066, 0, DXIL_MAGIC, 0x106, 0, 4];
        w.extend([XDAT_MAGIC, 2, 24]);
        let hash_off = 4 * (w.len() as u32 + 6);
        w.extend([0x12, hash_off, 16, 0x0d, hash_off + 16, 28]);
        w.extend([1, 2, 3, 4]);
        w.extend([
            XBCH_MAGIC,
            3,
            4,
            0,
            0x4dd,
            0,
            u32::from_le_bytes([0x78, 0x9c, 0, 0]),
        ]);
        w.push(u32::from_le_bytes(*b"NOBC"));
        let n = w.len() as u32;
        w[1] = n;
        w[4] = 4 * (n - 1) - 8;
        w.iter().flat_map(|x| x.to_le_bytes()).collect()
    }

    #[test]
    fn parses_stripped_dxil() {
        let d = DxilChunk::parse(&build_stripped()).unwrap();
        assert_eq!(d.shader_kind, 1);
        assert_eq!(d.shader_model, (6, 6));
        assert!(d.stripped && !d.has_llvm_bitcode);
        assert_eq!(d.xdat.len(), 2);
        assert_eq!(d.xdat[0].id, 0x12);
        let x = d.xbch.unwrap();
        assert_eq!(
            (x.version, x.packed_size, x.unpacked_size, x.zlib),
            (3, 4, 0x4dd, true)
        );
    }

    #[test]
    fn priv_chunk() {
        let p = PrivChunk::parse(&[0xdc, 0xe2, 0x01, 0x00, 0, 0, 1, 0, 0x32, 0, 0, 0]).unwrap();
        assert!(p.has_xbox_tag());
        assert_eq!(p.variant(), 1);
        assert!(PrivChunk::parse(&[0; 8]).is_err());
    }
}
