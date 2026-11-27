//! Bounds-checked little-endian readers shared by the container parsers.

use std::fmt;

/// Error produced by every container / chunk parser in this crate.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ParseError {
    /// A read of `len` bytes at `offset` ran past the end of a `size`-byte buffer.
    Truncated {
        what: &'static str,
        offset: usize,
        len: usize,
        size: usize,
    },
    /// A magic number / FourCC did not match.
    BadMagic { what: &'static str, found: u32 },
    /// A structurally invalid value (count, size, offset, version, ...).
    Invalid { what: &'static str, value: u64 },
}

impl fmt::Display for ParseError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            ParseError::Truncated {
                what,
                offset,
                len,
                size,
            } => {
                write!(
                    f,
                    "{what}: read of {len} bytes at {offset:#x} exceeds {size:#x}-byte buffer"
                )
            }
            ParseError::BadMagic { what, found } => write!(f, "{what}: bad magic {found:#010x}"),
            ParseError::Invalid { what, value } => write!(f, "{what}: invalid value {value:#x}"),
        }
    }
}

impl std::error::Error for ParseError {}

/// A bounds-checked little-endian view over a byte slice.
#[derive(Clone, Copy)]
pub(crate) struct Le<'a> {
    pub data: &'a [u8],
    pub what: &'static str,
}

impl<'a> Le<'a> {
    pub fn new(data: &'a [u8], what: &'static str) -> Self {
        Le { data, what }
    }

    pub fn bytes(&self, offset: usize, len: usize) -> Result<&'a [u8], ParseError> {
        offset
            .checked_add(len)
            .filter(|&end| end <= self.data.len())
            .map(|end| &self.data[offset..end])
            .ok_or(ParseError::Truncated {
                what: self.what,
                offset,
                len,
                size: self.data.len(),
            })
    }

    pub fn u8(&self, offset: usize) -> Result<u8, ParseError> {
        Ok(self.bytes(offset, 1)?[0])
    }

    pub fn u16(&self, offset: usize) -> Result<u16, ParseError> {
        let b = self.bytes(offset, 2)?;
        Ok(u16::from_le_bytes([b[0], b[1]]))
    }

    pub fn u32(&self, offset: usize) -> Result<u32, ParseError> {
        let b = self.bytes(offset, 4)?;
        Ok(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }

    pub fn u64(&self, offset: usize) -> Result<u64, ParseError> {
        Ok(self.u32(offset)? as u64 | (self.u32(offset + 4)? as u64) << 32)
    }

    pub fn invalid(&self, value: u64) -> ParseError {
        ParseError::Invalid {
            what: self.what,
            value,
        }
    }
}

/// Reads a NUL-terminated string starting at `offset` (lossy, bounded by `data`).
pub(crate) fn cstr(data: &[u8], offset: usize) -> String {
    let tail = data.get(offset..).unwrap_or(&[]);
    let end = tail.iter().position(|&b| b == 0).unwrap_or(tail.len());
    String::from_utf8_lossy(&tail[..end]).into_owned()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bounds_are_checked() {
        let r = Le::new(&[1, 2, 3, 4, 5], "t");
        assert_eq!(r.u32(0).unwrap(), 0x04030201);
        assert_eq!(r.u16(3).unwrap(), 0x0504);
        assert!(matches!(r.u32(2), Err(ParseError::Truncated { .. })));
        assert!(matches!(
            r.bytes(usize::MAX, 2),
            Err(ParseError::Truncated { .. })
        ));
        assert_eq!(cstr(b"ab\0cd", 0), "ab");
        assert_eq!(cstr(b"ab", 5), "");
    }
}
