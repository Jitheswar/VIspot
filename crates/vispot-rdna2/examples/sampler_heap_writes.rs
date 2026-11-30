//! What the title's sampler-heap compute programs write (`shaders.rpf`,
//! read-only, in memory; counts only). For every translated CS program,
//! split by "reads S# through a sampler table / the bindless sampler heap"
//! or not:
//! * stores and atomics by descriptor provenance (binding record, constant
//!   table offset, run-time slot of an unrecorded table, root VA, unknown)
//!   and by op (`idxen`/`offen`);
//! * programs with FLAT/global/scratch memory ops or `s_setreg`;
//! * programs whose 4-SGPR root V# span (binding kind 0x2/0x100, 4 dwords)
//!   covers a heap SGPR (the sampler heap, or the unrecorded bindless
//!   resource heap the host fills with the window base), and whether any
//!   write goes through a descriptor fetched from such a covered heap.
//!
//! `--dump N [--record 0xOFFSET]` prints, for the first N sampler-heap
//! programs, the binding records, every instruction that reads or writes a
//! user SGPR from s6 up, the descriptor fetches and the memory writes.
//!
//! `cargo run --release -p vispot-rdna2 --example sampler_heap_writes [-- --dump N]`

use std::collections::{BTreeMap, BTreeSet};
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::{Extra, Operand};
use vispot_rdna2::resources::{Access, Origin, Role};
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::title;
use vispot_rdna2::translator::title_compute_frontend;

fn key(o: &Origin, recorded: bool) -> String {
    let r = if recorded { "recorded" } else { "unrecorded" };
    match o {
        Origin::Table { user_sgpr, .. } => format!("Table s{user_sgpr} ({r})"),
        Origin::DynamicTable { user_sgpr } => format!("DynamicTable s{user_sgpr} ({r})"),
        Origin::RootVa { user_sgpr, .. } => format!("RootVa s{user_sgpr} ({r})"),
        Origin::Immediate(_) => "Immediate".into(),
        Origin::Unknown => format!("Unknown ({r})"),
    }
}

fn origin_sgpr(o: &Origin) -> Option<u8> {
    match *o {
        Origin::Table { user_sgpr, .. }
        | Origin::DynamicTable { user_sgpr }
        | Origin::RootVa { user_sgpr, .. } => Some(user_sgpr),
        _ => None,
    }
}

#[derive(Default)]
struct Acc {
    programs: [usize; 2],
    writers: [usize; 2],
    writes: [BTreeMap<String, usize>; 2],
    ops: [BTreeMap<String, usize>; 2],
    reads: [BTreeMap<String, usize>; 2],
    flat: [BTreeMap<String, usize>; 2],
    /// Programs whose root V# span covers (sampler heap, resource heap).
    covered: [[usize; 2]; 2],
    /// Writes through a descriptor fetched from a covered heap SGPR.
    covered_writes: [usize; 2],
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let arg = |k: &str| {
        args.iter()
            .position(|a| a == k)
            .and_then(|i| args.get(i + 1).cloned())
    };
    let dump: usize = arg("--dump").and_then(|v| v.parse().ok()).unwrap_or(0);
    let want = arg("--record");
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
                    let Ok(fe) = title_compute_frontend(cs) else {
                        continue;
                    };
                    if emit(&fe, EmitOptions::default()).is_err() {
                        continue;
                    }
                    let st = fe.resources.sampler_tables().unwrap_or_default();
                    let sh = !st.is_empty() as usize;
                    let recorded: Vec<u8> = fe.accc.bindings.hw().map(|b| b.user_sgpr).collect();
                    let heaps = fe.resources.resource_heaps(&recorded, cs.user_sgprs);
                    let spans: Vec<(u8, u8)> = fe
                        .accc
                        .bindings
                        .hw()
                        .filter(|b| matches!(b.kind, 0x2 | 0x100) && b.dwords == 4)
                        .map(|b| (b.user_sgpr, b.user_sgpr + 4))
                        .collect();
                    let covered = |r: u8| spans.iter().any(|&(lo, hi)| r >= lo && r < hi);
                    let mut a = acc.lock().unwrap();
                    a.programs[sh] += 1;
                    a.covered[sh][0] += st.iter().any(|&r| covered(r)) as usize;
                    a.covered[sh][1] += heaps.iter().any(|&r| covered(r)) as usize;
                    let mut wrote = false;
                    for u in fe.resources.uses.iter().filter(|u| u.role == Role::Resource) {
                        let sgpr = origin_sgpr(&u.origin);
                        let rec = u.binding.is_some() || sgpr.is_some_and(|s| recorded.contains(&s));
                        let k = key(&u.origin, rec);
                        if !matches!(u.access, Access::Store | Access::Atomic) {
                            *a.reads[sh].entry(k).or_default() += 1;
                            continue;
                        }
                        wrote = true;
                        *a.writes[sh].entry(k).or_default() += 1;
                        if let Origin::DynamicTable { user_sgpr } = u.origin
                            && heaps.contains(&user_sgpr)
                            && covered(user_sgpr)
                        {
                            a.covered_writes[sh] += 1;
                        }
                        let mode = match fe.insts[u.inst].extra {
                            Extra::Mubuf { idxen, offen, .. } => {
                                format!(" idxen {idxen} offen {offen}")
                            }
                            _ => String::new(),
                        };
                        *a.ops[sh].entry(format!("{}{mode}", u.op)).or_default() += 1;
                    }
                    a.writers[sh] += wrote as usize;
                    let names: BTreeSet<String> = fe
                        .insts
                        .iter()
                        .filter(|i| {
                            ["flat_", "global_", "scratch_", "s_setreg", "s_store", "s_buffer_store"]
                                .iter()
                                .any(|p| i.name.starts_with(p))
                        })
                        .map(|i| {
                            if i.name.starts_with("s_setreg") {
                                i.to_llvm()
                            } else {
                                i.name.to_string()
                            }
                        })
                        .collect();
                    for n in names {
                        *a.flat[sh].entry(n).or_default() += 1;
                    }
                    drop(a);
                    if sh == 0 || want.as_ref().is_some_and(|w| *w != format!("{offset:#x}")) {
                        continue;
                    }
                    let mut d = dumped.lock().unwrap();
                    if *d >= dump {
                        continue;
                    }
                    *d += 1;
                    println!(
                        "== record {offset:#x}: {} user SGPRs, wave32 {}, sampler tables {st:?}, resource heaps {heaps:?}",
                        cs.user_sgprs, cs.wave32
                    );
                    for b in fe.accc.bindings.hw() {
                        println!("  binding {b:?}");
                    }
                    let hi = cs.user_sgprs;
                    let touches = |o: &Operand| {
                        matches!(*o, Operand::Sreg { idx, count } if idx < hi && idx + count > 6)
                    };
                    for i in &fe.insts {
                        if i.src.iter().chain(&i.dst).any(touches) {
                            println!("  {:6x}: {}", i.offset, i.to_llvm());
                        }
                    }
                    for f in &fe.resources.fetches {
                        println!("  fetch {f:?}");
                    }
                    for u in &fe.resources.uses {
                        if matches!(u.access, Access::Store | Access::Atomic) {
                            println!(
                                "  +{:#06x} {:?} {} {:?} binding {:?}",
                                u.offset, u.access, u.op, u.origin, u.binding
                            );
                        }
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    for (sh, name) in ["no sampler heap", "sampler heap / sampler table"]
        .iter()
        .enumerate()
    {
        println!(
            "== {name}: {} translated programs, {} write memory",
            a.programs[sh], a.writers[sh]
        );
        println!("  writes by descriptor origin:");
        for (k, n) in &a.writes[sh] {
            println!("    {n:6} {k}");
        }
        println!("  write ops:");
        for (k, n) in &a.ops[sh] {
            println!("    {n:6} {k}");
        }
        println!("  reads by descriptor origin:");
        for (k, n) in &a.reads[sh] {
            println!("    {n:6} {k}");
        }
        println!(
            "  root V# span (4 SGPRs) covers the sampler heap in {} programs, the resource heap in {}; writes through a covered heap: {}",
            a.covered[sh][0], a.covered[sh][1], a.covered_writes[sh]
        );
        println!("  programs with FLAT/global/scratch/scalar-store ops, s_setreg:");
        for (k, n) in &a.flat[sh] {
            println!("    {n:6} {k}");
        }
    }
}
