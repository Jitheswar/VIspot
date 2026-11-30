//! Title compute coverage report (`shaders.rpf`, read-only, in memory; counts
//! only): translation coverage of every CS program, the first failure per
//! untranslated program, and what the untranslated programs contain (BVH
//! intersection, non-2D image ops, non-immediate samplers). Also how S# are
//! found (sampler origins; table S# slots by user SGPR). `--dump N
//! [--origin Table|Unknown|DynamicTable]` prints the scalar code building
//! the S# of the first N matching programs (a few instructions, RE aid).
//!
//! `cargo run --release -p vispot-rdna2 --example title_cs_report [-- --dump N [--origin O]]`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::{Encoding, Extra};
use vispot_rdna2::resources::{Origin, Role};
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::title;
use vispot_rdna2::translator::{Frontend, title_compute_frontend};

fn origin_key(o: &Origin) -> &'static str {
    match o {
        Origin::Table { .. } => "Table",
        Origin::DynamicTable { .. } => "DynamicTable",
        Origin::RootVa { .. } => "RootVa",
        Origin::Immediate(_) => "Immediate",
        Origin::Unknown => "Unknown",
    }
}

/// Error text without offsets and register numbers.
fn bucket(e: &str) -> String {
    let mut key = String::new();
    let mut last = false;
    for ch in e.trim_start_matches("emit: ").chars() {
        if ch.is_ascii_hexdigit() && (last || ch.is_ascii_digit()) {
            if !last {
                key.push('N');
            }
            last = true;
        } else {
            last = false;
            key.push(ch);
        }
    }
    key.split(" dmask")
        .next()
        .unwrap_or("")
        .chars()
        .take(100)
        .collect()
}

/// (BVH op, non-2D image op, non-immediate sampler) present in the program.
fn contents(fe: &Frontend) -> (bool, bool, bool) {
    let bvh = fe.insts.iter().any(|i| i.name.starts_with("image_bvh"));
    let non2d = fe.insts.iter().any(|i| {
        i.enc == Encoding::Mimg
            && !i.name.starts_with("image_bvh")
            && matches!(i.extra, Extra::Mimg { dim, .. } if dim != 1)
    });
    let dyn_s = fe
        .resources
        .uses
        .iter()
        .any(|u| u.role == Role::Sampler && !matches!(u.origin, Origin::Immediate(_)));
    (bvh, non2d, dyn_s)
}

#[derive(Default)]
struct Acc {
    total: usize,
    ok: usize,
    fail: BTreeMap<String, usize>,
    /// Untranslated programs containing (BVH, non-2D image op, dynamic S#).
    has: [usize; 3],
    only_bvh: usize,
    origins: BTreeMap<String, usize>,
    programs: BTreeMap<String, usize>,
    slots: BTreeMap<(u8, i32), usize>,
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let arg = |k: &str| {
        args.iter()
            .position(|a| a == k)
            .and_then(|i| args.get(i + 1).cloned())
    };
    let dump: usize = arg("--dump").and_then(|v| v.parse().ok()).unwrap_or(0);
    let want = arg("--origin");
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let work: Vec<(usize, Vec<u8>)> = title::scan(&file)
        .iter()
        .filter_map(|rec| Some((rec.offset, rec.inflate()?)))
        .filter(|(_, d)| Container::parse(d).is_ok_and(|c| title::shader_kind(&c) == Some(5)))
        .collect();
    let acc = Mutex::new(Acc::default());
    let dumped = Mutex::new(0usize);
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let (acc, dumped, want) = (&acc, &dumped, &want);
            sc.spawn(move || {
                for (offset, dxbc) in chunk {
                    let c = Container::parse(dxbc).unwrap();
                    let Ok(raw) = title::fssm_bytes(&c) else {
                        continue;
                    };
                    let Ok(f) = Fssm::parse(&raw) else { continue };
                    let Some(cs) = f.compute.as_ref() else {
                        continue;
                    };
                    let fe = match title_compute_frontend(cs) {
                        Ok(fe) => fe,
                        Err(e) => {
                            let mut a = acc.lock().unwrap();
                            a.total += 1;
                            *a.fail.entry(bucket(&e.to_string())).or_default() += 1;
                            continue;
                        }
                    };
                    let r = emit(&fe, EmitOptions::default());
                    let (bvh, non2d, dyn_s) = contents(&fe);
                    let mut a = acc.lock().unwrap();
                    a.total += 1;
                    match &r {
                        Ok(_) => a.ok += 1,
                        Err(e) => {
                            *a.fail.entry(bucket(&e.to_string())).or_default() += 1;
                            for (k, h) in [bvh, non2d, dyn_s].into_iter().enumerate() {
                                a.has[k] += h as usize;
                            }
                            a.only_bvh += (bvh && !non2d && !dyn_s) as usize;
                        }
                    }
                    let mut set = std::collections::BTreeSet::new();
                    let mut pick = None;
                    for u in fe.resources.uses.iter().filter(|u| u.role == Role::Sampler) {
                        let k = origin_key(&u.origin).to_string();
                        *a.origins.entry(k.clone()).or_default() += 1;
                        set.insert(k.clone());
                        if let Origin::Table {
                            user_sgpr,
                            byte_offset,
                        } = u.origin
                        {
                            *a.slots.entry((user_sgpr, byte_offset)).or_default() += 1;
                        }
                        let hit = match want {
                            Some(w) => k == *w,
                            None => !matches!(u.origin, Origin::Immediate(_)),
                        };
                        if hit && pick.is_none() {
                            pick = Some(u.inst);
                        }
                    }
                    for k in set {
                        *a.programs.entry(k).or_default() += 1;
                    }
                    drop(a);
                    let Some(at) = pick else { continue };
                    let mut d = dumped.lock().unwrap();
                    if *d >= dump {
                        continue;
                    }
                    *d += 1;
                    println!(
                        "== record {offset:#x}: {} user SGPRs, wave32 {}",
                        cs.user_sgprs, cs.wave32
                    );
                    for b in fe
                        .accc
                        .bindings
                        .hw()
                        .filter(|b| b.kind != 0x300 && b.kind != 0x303)
                    {
                        println!("  binding {b:?}");
                    }
                    let lo = at.saturating_sub(40);
                    for (j, i) in fe.insts[lo..=at].iter().enumerate() {
                        if i.name.starts_with("s_") || j + lo == at {
                            println!("  {:5} {}", j + lo, i.to_llvm());
                        }
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    let bad = a.total - a.ok;
    let pct = |n: usize, d: usize| 100.0 * n as f64 / d.max(1) as f64;
    println!(
        "CS {}/{} translated ({:.1}%), {bad} untranslated",
        a.ok,
        a.total,
        pct(a.ok, a.total)
    );
    println!("untranslated programs containing (any position, not only the first failure):");
    for (k, name) in [
        "BVH intersection",
        "non-2D image op",
        "non-immediate sampler",
    ]
    .iter()
    .enumerate()
    {
        println!("  {:5} ({:5.1}%) {name}", a.has[k], pct(a.has[k], bad));
    }
    println!(
        "  {:5} ({:5.1}%) BVH only",
        a.only_bvh,
        pct(a.only_bvh, bad)
    );
    let mut f: Vec<_> = a.fail.into_iter().collect();
    f.sort_by_key(|x| std::cmp::Reverse(x.1));
    println!("first failure:");
    for (k, n) in f.iter().take(20) {
        println!("  {n:5} {k}");
    }
    println!("sampler uses by origin: {:?}", a.origins);
    println!("programs per sampler origin: {:?}", a.programs);
    let mut sv: Vec<_> = a.slots.into_iter().collect();
    sv.sort_by_key(|x| std::cmp::Reverse(x.1));
    println!("table S# slots (user SGPR, byte offset): uses");
    for ((u, b), n) in sv.iter().take(12) {
        println!("  {n:6} s{u} +{b:#x}");
    }
}
