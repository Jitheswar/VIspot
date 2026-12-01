//! How often title programs use the instruction forms whose translation the
//! ISA conformance suite (`tests/isa_conformance.rs`) corrected: integer
//! VOP3 clamp, 64-bit scalar compares, `v_cvt_pkrtz_f16_f32`, DPP16
//! bank/row masks, plus float clamp and omod for context. Every stage of every
//! `shaders.rpf` container (read-only, in memory; counts only).
//!
//! `cargo run --release -p vispot-rdna2 --example conformance_usage`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::{Fssm, prologue_len, reachable_insts};
use vispot_rdna2::isa::{Dpp, Extra, Instruction};
use vispot_rdna2::title;

fn features(i: &Instruction) -> Vec<&'static str> {
    let mut f = vec![];
    let (clamp, omod, dpp) = match i.extra {
        Extra::Valu {
            clamp, omod, dpp, ..
        } => (clamp, omod, dpp),
        _ => (false, 0, None),
    };
    let n = i.name;
    let int_addsub = matches!(
        n,
        "v_add_nc_u32"
            | "v_sub_nc_u32"
            | "v_subrev_nc_u32"
            | "v_add_co_u32"
            | "v_sub_co_u32"
            | "v_subrev_co_u32"
            | "v_add_co_ci_u32"
            | "v_sub_co_ci_u32"
            | "v_subrev_co_ci_u32"
    );
    if int_addsub && clamp {
        f.push("integer add/sub with clamp");
    }
    if n.starts_with("v_") && !int_addsub && clamp && n.contains("_f32") {
        f.push("f32 op with clamp");
    }
    if omod != 0 {
        f.push("omod");
    }
    if matches!(n, "s_cmp_eq_u64" | "s_cmp_lg_u64") {
        f.push("s_cmp_eq/lg_u64");
    }
    if n == "v_cvt_pkrtz_f16_f32" {
        f.push("v_cvt_pkrtz_f16_f32");
    }
    if let Some(Dpp::Dpp16 {
        row_mask,
        bank_mask,
        ..
    }) = dpp
    {
        f.push("DPP16");
        if bank_mask != 0xf {
            f.push("DPP16 bank_mask != 0xf");
        }
        if row_mask != 0xf {
            f.push("DPP16 row_mask != 0xf");
        }
    }
    if n == "v_ldexp_f32" {
        f.push("v_ldexp_f32");
    }
    f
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
    // feature -> (programs, instructions)
    #[allow(clippy::type_complexity)]
    let acc: Mutex<(
        BTreeMap<&'static str, (usize, usize)>,
        usize,
        BTreeMap<String, usize>,
    )> = Mutex::default();
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
                for dxbc in chunk {
                    let Ok(c) = Container::parse(dxbc) else {
                        continue;
                    };
                    let Ok(raw) = title::fssm_bytes(&c) else {
                        continue;
                    };
                    let Ok(f) = Fssm::parse(&raw) else { continue };
                    let mut progs: Vec<(&[u8], bool)> =
                        f.stages.iter().map(|s| (s.code, s.wave32)).collect();
                    progs.extend(f.compute.iter().map(|c| (c.code, c.wave32)));
                    progs.extend(f.mesh.iter().map(|m| (m.code, m.wave32)));
                    for (code, wave32) in progs {
                        let Ok(insts) = reachable_insts(code, prologue_len(code), !wave32) else {
                            continue;
                        };
                        let mut local: BTreeMap<&'static str, usize> = BTreeMap::new();
                        let mut shapes = vec![];
                        for i in &insts {
                            for k in features(i) {
                                *local.entry(k).or_default() += 1;
                            }
                            if matches!(i.name, "s_cmp_eq_u64" | "s_cmp_lg_u64") {
                                // Operand shape: registers -> s#, constants kept.
                                let t = i.to_llvm();
                                let shape: String = t
                                    .split([' ', ','])
                                    .filter(|w| !w.is_empty())
                                    .map(|w| {
                                        if w.starts_with("s[") {
                                            "s[..]".to_string()
                                        } else {
                                            w.to_string()
                                        }
                                    })
                                    .collect::<Vec<_>>()
                                    .join(" ");
                                shapes
                                    .push(format!("wave{} {shape}", if wave32 { 32 } else { 64 }));
                            }
                        }
                        let mut a = acc.lock().unwrap();
                        a.1 += 1;
                        for sh in shapes {
                            *a.2.entry(sh).or_default() += 1;
                        }
                        for (k, n) in local {
                            let e = a.0.entry(k).or_default();
                            e.0 += 1;
                            e.1 += n;
                        }
                    }
                }
            });
        }
    });
    let (m, programs, shapes) = acc.into_inner().unwrap();
    println!("{programs} programs");
    for (k, (p, n)) in m {
        println!("{p:8} programs {n:9} instructions  {k}");
    }
    println!("64-bit scalar compares by operand shape:");
    let mut v: Vec<_> = shapes.into_iter().collect();
    v.sort_by_key(|x| std::cmp::Reverse(x.1));
    for (k, n) in v.iter().take(12) {
        println!("{n:8}  {k}");
    }
}
