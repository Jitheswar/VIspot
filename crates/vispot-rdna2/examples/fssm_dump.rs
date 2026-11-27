//! Local RE aid: prints FSSM structure and disassembly of title shaders from
//! `shaders.rpf` (read-only, in memory) to the terminal. Never writes files.
//!
//! `cargo run --release -p vispot-rdna2 --example fssm_dump -- <dxil-kind> [count] [skip] [name-substring]`

use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::title;

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let kind: u16 = a.get(1).and_then(|s| s.parse().ok()).unwrap_or(0);
    let count: usize = a.get(2).and_then(|s| s.parse().ok()).unwrap_or(1);
    let skip: usize = a.get(3).and_then(|s| s.parse().ok()).unwrap_or(0);
    let filter = a.get(4).cloned().unwrap_or_default();
    let hex = std::env::var("HEX").is_ok();
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let (mut seen, mut shown) = (0, 0);
    for rec in title::scan(&file) {
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        if title::shader_kind(&c) != Some(kind) {
            continue;
        }
        let Ok(raw) = title::fssm_bytes(&c) else {
            continue;
        };
        let name = raw
            .rsplit(|&b| b == 0)
            .find(|s| !s.is_empty())
            .map(|s| String::from_utf8_lossy(s).into_owned())
            .unwrap_or_default();
        let at = format!("{:#x}", rec.offset);
        if !(name.contains(&filter) || at == filter) {
            continue;
        }
        seen += 1;
        if seen <= skip {
            continue;
        }
        let Ok(f) = Fssm::parse(&raw) else {
            println!("parse failed");
            continue;
        };
        println!("==== {name} (rpf+{:#x}, fssm {} B)", rec.offset, raw.len());
        for (tag, fcc) in [
            ("in ", vispot_rdna2::dxbc::FourCC::ISG1),
            ("out", vispot_rdna2::dxbc::FourCC::OSG1),
        ] {
            if let Some(ch) = c.chunk(fcc)
                && let Ok(els) = vispot_rdna2::sig::parse(ch.data)
            {
                let v: Vec<String> = els
                    .iter()
                    .map(|e| {
                        format!(
                            "{}{} r{} m{:x} sv{} {:?}",
                            e.name, e.index, e.register as i32, e.mask, e.system_value, e.comp
                        )
                    })
                    .collect();
                println!("   {tag}: {}", v.join(" | "));
            }
        }
        if let Ok(v) = std::env::var("HEAD") {
            // Package header words (HEAD=<hex byte count>).
            let n = usize::from_str_radix(&v, 16).unwrap_or(0x80).min(raw.len());
            for (j, ch) in raw[..n].chunks(32).enumerate() {
                let w: Vec<String> = ch
                    .chunks(4)
                    .map(|c| {
                        let mut b = [0u8; 4];
                        b[..c.len()].copy_from_slice(c);
                        format!("{:08x}", u32::from_le_bytes(b))
                    })
                    .collect();
                println!("   {:05x} {}", j * 32, w.join(" "));
            }
        }
        if std::env::var("TAIL").is_ok() {
            let end = f
                .stages
                .iter()
                .map(|s| s.code.as_ptr() as usize - raw.as_ptr() as usize + s.code.len())
                .max()
                .unwrap_or(0);
            println!("-- tail from {end:#x}");
            for (j, ch) in raw[end..].chunks(32).enumerate() {
                let w: Vec<String> = ch
                    .chunks(4)
                    .map(|c| {
                        let mut b = [0u8; 4];
                        b[..c.len()].copy_from_slice(c);
                        format!("{:08x}", u32::from_le_bytes(b))
                    })
                    .collect();
                let asc: String = ch
                    .iter()
                    .map(|&b| if b.is_ascii_graphic() { b as char } else { '.' })
                    .collect();
                println!("   {:05x} {} {asc}", end + j * 32, w.join(" "));
            }
        }
        for s in &f.stages {
            println!(
                "-- stage {:?} record {:#x} code {} B",
                s.stage,
                s.record,
                s.code.len()
            );
            let rr = &raw[s.record
                ..(s.record
                    + std::env::var("REC")
                        .ok()
                        .and_then(|v| usize::from_str_radix(&v, 16).ok())
                        .unwrap_or(0x200))
                .min(raw.len())];
            for (j, ch) in rr.chunks(32).enumerate() {
                let w: Vec<String> = ch
                    .chunks(4)
                    .map(|c| format!("{:08x}", u32::from_le_bytes(c.try_into().unwrap_or([0; 4]))))
                    .collect();
                println!("   +{:03x} {}", j * 32, w.join(" "));
            }
            let wave64 = std::env::var("W64").is_ok();
            let d = vispot_rdna2::isa::Decoder { wave64 };
            let mut at = 0;
            while at < s.code.len() {
                match d.decode(s.code, at) {
                    Ok(i) => {
                        if i.name == "s_code_end" {
                            break;
                        }
                        let b = &s.code[at..at + i.size as usize];
                        let h = if hex {
                            b.chunks(4)
                                .map(|c| {
                                    format!("{:08x}", u32::from_le_bytes(c.try_into().unwrap()))
                                })
                                .collect::<Vec<_>>()
                                .join(" ")
                        } else {
                            String::new()
                        };
                        println!("  {:5x}  {:<60} {h}", at, i.to_llvm());
                        at += i.size as usize;
                    }
                    Err(e) => {
                        let w: Vec<String> = s.code[at..(at + 32).min(s.code.len())]
                            .chunks(4)
                            .map(|c| {
                                format!(
                                    "{:08x}",
                                    u32::from_le_bytes(c.try_into().unwrap_or([0; 4]))
                                )
                            })
                            .collect();
                        println!("  {at:5x}  <{e}> {}", w.join(" "));
                        at += 4;
                    }
                }
            }
        }
        shown += 1;
        if shown >= count {
            break;
        }
    }
}
