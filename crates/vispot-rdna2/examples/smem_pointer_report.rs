//! Scalar loads (`s_load_dword*`) of the title corpus that the resource
//! analysis does not recognise as descriptor-table fetches (`shaders.rpf`,
//! read-only, in memory; counts only). The emitter reads such a load from the
//! raw 64-bit SGPR pair, an unbounded device address: when the pair is really
//! a 32-bit table pointer plus a run-time offset (a waterfall loop's
//! `s_add_u32 lo, s_heap, s_index` / `s_add_u32 hi, 0, src_scc`), that is an
//! address the GPU has no mapping for, and the load never completes
//! (Xid 109, story-loading.md §12.6, eb53b2276964d7db).
//!
//! Per stage: programs, programs with such loads, loads, and the instruction
//! that last wrote the low half of the base pair (pattern counts).
//!
//! `SMEM_SHOW=<pattern>` prints the instructions before the first load of a
//! program whose writer matches `<pattern>` (stderr).
//!
//! Result (2026-12-01, story-loading.md §12.8): the counts are the same
//! before and after the `DynPtr`/`Carry` analysis fix, so `shaders.rpf` has
//! no program with eb53b2's pattern (eb53b2 is a native PSO from title
//! memory). The sampled remaining raw loads are 64-bit pointer arithmetic:
//! root VAs advanced with `s_lshl_b64` + `s_add_u32`/`s_addc_u32` on a full
//! pair, pointers built in VGPRs and read back with `v_readfirstlane`, and
//! `(x << 8) | 48` from a lane value. They are device addresses on the
//! console as well.
//!
//! `cargo run --release -p vispot-rdna2 --example smem_pointer_report`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::{Encoding, Operand};
use vispot_rdna2::title;
use vispot_rdna2::translator::{
    Frontend, GraphicsProgram, graphics_frontend, title_compute_frontend,
};

const STAGES: [&str; 4] = ["VS", "PS", "MS", "CS"];

#[derive(Default)]
struct Stage {
    programs: usize,
    failed: usize,
    with_raw: usize,
    raw_loads: usize,
    /// Writer of the base pair's low half (mnemonic + source kinds) -> loads.
    writers: BTreeMap<String, usize>,
}

fn operand_kind(o: &Operand) -> String {
    match o {
        Operand::Sreg { idx, .. } => format!("s{idx}"),
        Operand::Special(s) => format!("{s:?}"),
        o => match o.const_u32() {
            Some(c) => format!("{c:#x}"),
            None => "?".into(),
        },
    }
}

fn scan(fe: &Frontend, s: &mut Stage) {
    let fetches: std::collections::HashSet<usize> =
        fe.resources.fetches.iter().map(|f| f.inst).collect();
    let mut n = 0;
    for (k, i) in fe.insts.iter().enumerate() {
        if i.enc != Encoding::Smem || !i.name.starts_with("s_load") || fetches.contains(&k) {
            continue;
        }
        n += 1;
        let Some(Operand::Sreg { idx: base, .. }) = i.src.first().copied() else {
            continue;
        };
        // Nearest earlier writer of the low half (straight-line approximation).
        let w = fe.insts[..k].iter().rev().find(|p| {
            p.dst.iter().any(
                |d| matches!(*d, Operand::Sreg { idx, count } if idx <= base && base < idx + count),
            )
        });
        let key = match w {
            Some(p) => format!(
                "{} {}",
                p.name,
                p.src.iter().map(operand_kind).collect::<Vec<_>>().join(",")
            ),
            None => format!("user s{base}"),
        };
        if std::env::var("SMEM_SHOW").is_ok_and(|v| key.contains(&v)) && s.raw_loads == 0 && n == 1
        {
            for p in &fe.insts[k.saturating_sub(12)..=k] {
                eprintln!("    {}", p.to_llvm());
            }
            eprintln!("    --");
        }
        *s.writers.entry(key).or_default() += 1;
    }
    s.raw_loads += n;
    s.with_raw += (n > 0) as usize;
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
    let acc: Mutex<[Stage; 4]> = Mutex::new(Default::default());
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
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
                    let mut local = Stage::default();
                    let ok = if stage == 3 {
                        let fe = title::fssm_bytes(&c).ok().and_then(|raw| {
                            let f = Fssm::parse(&raw).ok()?;
                            let cs = f.compute.as_ref()?;
                            let fe = title_compute_frontend(cs).ok()?;
                            scan(&fe, &mut local);
                            Some(())
                        });
                        fe.is_some()
                    } else {
                        GraphicsProgram::from_container(&c)
                            .ok()
                            .and_then(|p| {
                                let fe = graphics_frontend(&p).ok()?;
                                scan(&fe, &mut local);
                                Some(())
                            })
                            .is_some()
                    };
                    let mut a = acc.lock().unwrap();
                    let s = &mut a[stage];
                    if !ok {
                        s.failed += 1;
                        continue;
                    }
                    s.programs += 1;
                    s.with_raw += local.with_raw;
                    s.raw_loads += local.raw_loads;
                    for (k, v) in local.writers {
                        *s.writers.entry(k).or_default() += v;
                    }
                }
            });
        }
    });
    for (name, s) in STAGES.iter().zip(acc.lock().unwrap().iter()) {
        println!(
            "{name}: {} programs ({} failed), {} with raw-pointer s_load, {} loads",
            s.programs, s.failed, s.with_raw, s.raw_loads
        );
        let mut w: Vec<_> = s.writers.iter().collect();
        w.sort_by(|a, b| b.1.cmp(a.1));
        for (k, v) in w.iter().take(12) {
            println!("  {v:6}  {k}");
        }
    }
}
