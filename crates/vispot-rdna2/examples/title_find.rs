//! Local RE aid: finds the `shaders.rpf` containers whose stage code carries
//! the given 16-byte hash-prologue digests (hex). Reads the archive read-only
//! in memory and prints record offsets, kinds and stages. Never writes files.
//!
//! `cargo run --release -p vispot-rdna2 --example title_find -- <digest-hex>...`

use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::title;

/// Digest from the first two `v_nop` triples of a code prologue.
fn digest(code: &[u8]) -> Option<[u8; 16]> {
    let w = |i: usize| -> Option<u32> {
        Some(u32::from_le_bytes(
            code.get(4 * i..4 * i + 4)?.try_into().ok()?,
        ))
    };
    let mut d = [0u8; 16];
    for h in 0..2 {
        let (w0, w1, w2): (u32, u32, u32) = (w(3 * h)?, w(3 * h + 1)?, w(3 * h + 2)?);
        if w0 >> 16 != 0xd580 {
            return None;
        }
        let o = 8 * h;
        d[o] = w0 as u8;
        d[o + 1] = (w0 >> 8) as u8;
        d[o + 2] = w1 as u8;
        d[o + 3] = (w1 >> 9) as u8;
        d[o + 4..o + 8].copy_from_slice(&w2.to_le_bytes());
    }
    Some(d)
}

fn main() {
    let want: Vec<[u8; 16]> = std::env::args()
        .skip(1)
        .filter_map(|h| {
            let b: Vec<u8> = (0..h.len() / 2)
                .filter_map(|i| u8::from_str_radix(&h[2 * i..2 * i + 2], 16).ok())
                .collect();
            b.try_into().ok()
        })
        .collect();
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    for rec in title::scan(&file) {
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        let Ok(raw) = title::fssm_bytes(&c) else {
            continue;
        };
        let Ok(f) = Fssm::parse(&raw) else { continue };
        let mut codes: Vec<(String, &[u8])> = f
            .stages
            .iter()
            .map(|s| (format!("{:?}", s.stage), s.code))
            .collect();
        if let Some(cs) = &f.compute {
            codes.push(("Cs".into(), cs.code));
        }
        for (stage, code) in codes {
            if let Some(d) = digest(code)
                && want.contains(&d)
            {
                let hex: String = d.iter().map(|b| format!("{b:02x}")).collect();
                println!(
                    "{hex}: rpf+{:#x} kind {:?} stage {stage} code {} B, dxbc {} B",
                    rec.offset,
                    title::shader_kind(&c),
                    code.len(),
                    dxbc.len()
                );
            }
        }
    }
}
