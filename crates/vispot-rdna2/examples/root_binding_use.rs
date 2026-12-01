//! How title compute programs use the user SGPRs of their 4-dword root
//! bindings (binding kind `0x2` / `0x100`, `dwords` 4; `shaders.rpf`,
//! read-only, in memory; counts only). The host fills such a span with a
//! root-descriptor V# (`VR2_BIND_ROOT_VSHARP`); a program that reads the
//! SGPRs as plain values (counts, masks) instead needs root constants.
//!
//! For each kind: programs, and how many read the span as a buffer resource
//! (MUBUF/MTBUF `srsrc`, `s_buffer_load` base) vs only as scalar values.
//!
//! `cargo run --release -p vispot-rdna2 --example root_binding_use`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::{Encoding, Operand};
use vispot_rdna2::title;
use vispot_rdna2::translator::title_compute_frontend;

#[derive(Default)]
struct Acc {
    /// (kind, register) -> [programs, as V#, as values only, unused]
    by: BTreeMap<(u32, u32), [usize; 4]>,
}

fn main() {
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let work: Vec<Vec<u8>> = title::scan(&file)
        .iter()
        .filter_map(|rec| rec.inflate())
        .filter(|d| Container::parse(d).is_ok_and(|c| title::shader_kind(&c) == Some(5)))
        .collect();
    let acc = Mutex::new(Acc::default());
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
                for dxbc in chunk {
                    let c = Container::parse(dxbc).unwrap();
                    let Ok(raw) = title::fssm_bytes(&c) else {
                        continue;
                    };
                    let Ok(f) = Fssm::parse(&raw) else { continue };
                    let Some(cs) = f.compute.as_ref() else {
                        continue;
                    };
                    let Ok(fe) = title_compute_frontend(cs) else {
                        continue;
                    };
                    for b in fe
                        .accc
                        .bindings
                        .hw()
                        .filter(|b| matches!(b.kind, 0x2 | 0x100) && b.dwords == 4)
                    {
                        let (lo, hi) = (b.user_sgpr, b.user_sgpr + 4);
                        let (mut vsharp, mut value) = (false, false);
                        for i in &fe.insts {
                            let resource =
                                matches!(i.enc, Encoding::Mubuf | Encoding::Mtbuf | Encoding::Mimg)
                                    || (i.enc == Encoding::Smem && i.name.starts_with("s_buffer_"));
                            for o in &i.src {
                                let Operand::Sreg { idx, count } = *o else {
                                    continue;
                                };
                                if idx + count <= lo || idx >= hi {
                                    continue;
                                }
                                if resource && count == 4 && idx == lo {
                                    vsharp = true;
                                } else {
                                    value = true;
                                }
                            }
                        }
                        let mut a = acc.lock().unwrap();
                        let e = a.by.entry((b.kind, b.register)).or_default();
                        e[0] += 1;
                        e[1] += vsharp as usize;
                        e[2] += (value && !vsharp) as usize;
                        e[3] += (!value && !vsharp) as usize;
                    }
                }
            });
        }
    });
    println!("kind  register  programs  as V#  values only  unused");
    for ((k, r), v) in &acc.lock().unwrap().by {
        println!(
            "{k:#5x}  {r:8}  {:8}  {:5}  {:11}  {:6}",
            v[0], v[1], v[2], v[3]
        );
    }
}
