//! Read-only PE32+ import/export inspection used for shim coverage audits.

use object::pe::ImageNtHeaders64;
use object::read::pe::PeFile64;
use std::collections::BTreeMap;
use std::fmt;

/// One imported symbol: by name or by ordinal.
#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum ImportSym {
    Name(String),
    Ordinal(u16),
}

impl fmt::Display for ImportSym {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            ImportSym::Name(n) => f.write_str(n),
            ImportSym::Ordinal(o) => write!(f, "#{o}"),
        }
    }
}

/// Imports of one PE image grouped by DLL (DLL names lower-cased).
pub type ImportMap = BTreeMap<String, Vec<ImportSym>>;

/// Parses the regular (non-delay) import table of a PE32+ image.
pub fn imports(data: &[u8]) -> Result<ImportMap, object::Error> {
    let pe = PeFile64::parse(data)?;
    let mut out = ImportMap::new();
    let Some(table) = pe.import_table()? else {
        return Ok(out);
    };
    let mut descs = table.descriptors()?;
    while let Some(desc) = descs.next()? {
        let dll = String::from_utf8_lossy(table.name(desc.name.get(object::LittleEndian))?)
            .to_ascii_lowercase();
        let thunk_rva = match desc.original_first_thunk.get(object::LittleEndian) {
            0 => desc.first_thunk.get(object::LittleEndian),
            rva => rva,
        };
        let mut thunks = table.thunks(thunk_rva)?;
        let syms = out.entry(dll).or_default();
        while let Some(thunk) = thunks.next::<ImageNtHeaders64>()? {
            let import = table.import::<ImageNtHeaders64>(thunk)?;
            syms.push(match import {
                object::read::pe::Import::Ordinal(o) => ImportSym::Ordinal(o),
                object::read::pe::Import::Name(_, name) => {
                    ImportSym::Name(String::from_utf8_lossy(name).into_owned())
                }
            });
        }
    }
    Ok(out)
}

/// One IAT slot: virtual address of the pointer the loader patches, plus its symbol.
#[derive(Debug, Clone)]
pub struct IatSlot {
    pub va: u64,
    pub dll: String,
    pub sym: ImportSym,
}

/// Lists every IAT slot (by VA relative to the preferred image base).
pub fn iat_slots(data: &[u8]) -> Result<Vec<IatSlot>, object::Error> {
    let pe = PeFile64::parse(data)?;
    let base = pe
        .nt_headers()
        .optional_header
        .image_base
        .get(object::LittleEndian);
    let mut out = Vec::new();
    let Some(table) = pe.import_table()? else {
        return Ok(out);
    };
    let mut descs = table.descriptors()?;
    while let Some(desc) = descs.next()? {
        let le = object::LittleEndian;
        let dll = String::from_utf8_lossy(table.name(desc.name.get(le))?).into_owned();
        let iat = desc.first_thunk.get(le);
        let lookup = match desc.original_first_thunk.get(le) {
            0 => iat,
            rva => rva,
        };
        let mut thunks = table.thunks(lookup)?;
        let mut i = 0u64;
        while let Some(thunk) = thunks.next::<ImageNtHeaders64>()? {
            let sym = match table.import::<ImageNtHeaders64>(thunk)? {
                object::read::pe::Import::Ordinal(o) => ImportSym::Ordinal(o),
                object::read::pe::Import::Name(_, n) => {
                    ImportSym::Name(String::from_utf8_lossy(n).into_owned())
                }
            };
            out.push(IatSlot {
                va: base + u64::from(iat) + i * 8,
                dll: dll.clone(),
                sym,
            });
            i += 1;
        }
    }
    Ok(out)
}

/// Returns exported symbol names of a PE32+ image.
pub fn exports(data: &[u8]) -> Result<Vec<String>, object::Error> {
    let pe = PeFile64::parse(data)?;
    let mut names = Vec::new();
    if let Some(table) = pe.export_table()? {
        for (name_rva, _) in table.name_iter() {
            names.push(String::from_utf8_lossy(table.name_from_pointer(name_rva)?).into_owned());
        }
    }
    Ok(names)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_non_pe() {
        assert!(imports(b"not a pe file").is_err());
    }
}
