//! How title programs use the user SGPRs of their root bindings of kind
//! `0x2` / `0x100` (2 or 4 dwords; `shaders.rpf`, read-only, in memory;
//! counts only), per stage (VS, PS, MS, CS).
//!
//! The host fills a 4-dword span with a root-descriptor V#
//! (`VR2_BIND_ROOT_VSHARP`) and a 2-dword span with a root VA; a program that
//! reads the SGPRs as plain values (counts, masks, offsets) instead needs the
//! root 32-bit constants themselves.
//!
//! Per (stage, kind, register, dwords): programs, how many use the span as an
//! address (4 dwords: MUBUF/MTBUF/MIMG `srsrc` or `s_buffer_load` base at the
//! span start; 2 dwords: an SMEM base, or a V#/pointer built from it, per the
//! resource analysis), as values only, both, or not at all.
//!
//! `cargo run --release -p vispot-rdna2 --example root_binding_use`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::{Encoding, Operand};
use vispot_rdna2::resources::Origin;
use vispot_rdna2::title;
use vispot_rdna2::translator::{
    Frontend, GraphicsProgram, graphics_frontend, title_compute_frontend,
};

const STAGES: [&str; 4] = ["VS", "PS", "MS", "CS"];

/// (stage, kind, register, dwords) -> [programs, address, values only, both, unused]
type Acc = BTreeMap<(usize, u32, u32, u8), [usize; 5]>;

fn scan(fe: &Frontend, stage: usize, acc: &mut Acc) {
    for b in fe
        .accc
        .bindings
        .hw()
        .filter(|b| matches!(b.kind, 0x2 | 0x100) && matches!(b.dwords, 2 | 4))
    {
        let (lo, hi) = (b.user_sgpr, b.user_sgpr + b.dwords);
        // Address use through the resource analysis (root VA origin, CB
        // reads through it, or descriptor fetches based at it).
        let mut address = fe
            .resources
            .uses
            .iter()
            .any(|u| matches!(u.origin, Origin::RootVa { user_sgpr, .. } if user_sgpr == lo))
            || fe.resources.cb_reads.contains_key(&lo)
            || fe.resources.fetches.iter().any(|f| f.user_sgpr == lo);
        let mut value = false;
        for i in &fe.insts {
            let resource = matches!(i.enc, Encoding::Mubuf | Encoding::Mtbuf | Encoding::Mimg)
                || (i.enc == Encoding::Smem && i.name.starts_with("s_buffer_"));
            for (n, o) in i.src.iter().enumerate() {
                let Operand::Sreg { idx, count } = *o else {
                    continue;
                };
                if idx + count <= lo || idx >= hi {
                    continue;
                }
                if resource && count == 4 && idx == lo {
                    address = true;
                } else if i.enc == Encoding::Smem && n == 0 && count == 2 && idx == lo {
                    // SMEM base pair.
                    address = true;
                } else if matches!(i.name, "s_mov_b64" | "s_mov_b32") {
                    // Copies: classified by the resource analysis above.
                } else {
                    value = true;
                }
            }
        }
        let e = acc
            .entry((stage, b.kind, b.register, b.dwords))
            .or_default();
        e[0] += 1;
        match (address, value) {
            (true, false) => e[1] += 1,
            (false, true) => e[2] += 1,
            (true, true) => e[3] += 1,
            (false, false) => e[4] += 1,
        }
    }
}

fn main() {
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let work: Vec<Vec<u8>> = title::scan(&file)
        .iter()
        .filter_map(|rec| rec.inflate())
        .collect();
    let acc = Mutex::new(Acc::new());
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
                let mut local = Acc::new();
                for dxbc in chunk {
                    let Ok(c) = Container::parse(dxbc) else {
                        continue;
                    };
                    let stage = match title::shader_kind(&c) {
                        Some(1) => 0,
                        Some(0) => 1,
                        Some(13) => 2,
                        Some(5) => 3,
                        _ => continue,
                    };
                    if stage == 3 {
                        let Ok(raw) = title::fssm_bytes(&c) else {
                            continue;
                        };
                        let Ok(f) = Fssm::parse(&raw) else { continue };
                        let Some(cs) = f.compute.as_ref() else {
                            continue;
                        };
                        if let Ok(fe) = title_compute_frontend(cs) {
                            scan(&fe, stage, &mut local);
                        }
                    } else if let Ok(p) = GraphicsProgram::from_container(&c)
                        && let Ok(fe) = graphics_frontend(&p)
                    {
                        scan(&fe, stage, &mut local);
                    }
                }
                let mut a = acc.lock().unwrap();
                for (k, v) in local {
                    let e = a.entry(k).or_default();
                    for (x, y) in e.iter_mut().zip(v) {
                        *x += y;
                    }
                }
            });
        }
    });
    println!("stage  kind  register  dwords  programs  address  values only  both  unused");
    for ((s, k, r, d), v) in acc.lock().unwrap().iter() {
        println!(
            "{:5}  {k:#5x}  {r:8}  {d:6}  {:8}  {:7}  {:11}  {:4}  {:6}",
            STAGES[*s], v[0], v[1], v[2], v[3], v[4]
        );
    }
}
