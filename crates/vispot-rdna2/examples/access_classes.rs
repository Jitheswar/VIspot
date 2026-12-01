//! Full-corpus sweep of every device-memory access across:
//! - `shaders.rpf` (read-only, in memory — VS, PS, MS, CS)
//! - `.cache/pso-dump/` (native CS and GFX dumps from title runs)
//! - `amd_fidelityfx_upscaler_xbox.dll` (FidelityFX CS)
//!
//! Uses `vispot_rdna2::resources::unbounded_accesses` to classify every
//! reachable device-memory instruction as bounded or unbounded by provenance.
//!
//! `ACCESS_SHOW=<substr>` prints disassembly around the first 3 matching sites
//! whose class name contains `<substr>`.
//! `PSO_DUMP_DIR=<path>` overrides `.cache/pso-dump`.
//!
//! `cargo run --release -p vispot-rdna2 --example access_classes`

use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;
use std::sync::Mutex;
use vispot_rdna2::accc::Accc;
use vispot_rdna2::access::{AccessClass, BoundReason, BoundStatus, unbounded_accesses};
use vispot_rdna2::corpus::{FIDELITYFX_DLL, accc_shaders, read_game_file};
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::title;
use vispot_rdna2::translator::{
    Frontend, GraphicsProgram, frontend_from_accc, graphics_frontend, title_compute_frontend,
};

#[derive(Default)]
struct ClassStats {
    accesses: usize,
    programs: usize,
    by_bucket: BTreeMap<&'static str, usize>,
    examples: Vec<String>,
}

#[derive(Default)]
struct Totals {
    programs: BTreeMap<&'static str, usize>,
    failed: BTreeMap<&'static str, usize>,
    total_accesses: usize,
    bounded: BTreeMap<BoundReason, usize>,
    classes: BTreeMap<AccessClass, ClassStats>,
    shown: usize,
}

impl Totals {
    fn merge(&mut self, o: Totals) {
        for (k, v) in o.programs {
            *self.programs.entry(k).or_default() += v;
        }
        for (k, v) in o.failed {
            *self.failed.entry(k).or_default() += v;
        }
        self.total_accesses += o.total_accesses;
        for (k, v) in o.bounded {
            *self.bounded.entry(k).or_default() += v;
        }
        for (cls, st) in o.classes {
            let e = self.classes.entry(cls).or_default();
            e.accesses += st.accesses;
            e.programs += st.programs;
            for (b, c) in st.by_bucket {
                *e.by_bucket.entry(b).or_default() += c;
            }
            for ex in st.examples {
                if e.examples.len() < 3 {
                    e.examples.push(ex);
                }
            }
        }
    }
}

fn scan_one(
    fe: &Frontend,
    bucket: &'static str,
    label: &str,
    show: Option<&str>,
    show_limit: usize,
    out: &mut Totals,
) {
    *out.programs.entry(bucket).or_default() += 1;
    let rep = unbounded_accesses(fe);
    out.total_accesses += rep.accesses.len();
    let mut seen_classes: BTreeSet<AccessClass> = BTreeSet::new();
    for a in &rep.accesses {
        match a.status {
            BoundStatus::Bounded(r) => {
                *out.bounded.entry(r).or_default() += 1;
            }
            BoundStatus::Unbounded(cls) => {
                let st = out.classes.entry(cls).or_default();
                st.accesses += 1;
                *st.by_bucket.entry(bucket).or_default() += 1;
                if seen_classes.insert(cls) {
                    st.programs += 1;
                }
                if st.examples.len() < 3 {
                    st.examples
                        .push(format!("{label}+{:#x} {} ({})", a.offset, a.op, a.detail));
                }
                if let Some(pat) = show
                    && cls.to_string().contains(pat)
                    && out.shown < show_limit
                {
                    out.shown += 1;
                    eprintln!(
                        "=== {cls} [{label}+{:#x}] user_sgprs={} {} ===",
                        a.offset, fe.accc.hw.rsrc2.user_sgpr, a.detail
                    );
                    for b in fe.accc.bindings.hw() {
                        eprintln!(
                            "  bind kind={:#x} reg={} dwords={} user=s{} param={} tbl_dw={:#x}",
                            b.kind,
                            b.register,
                            b.dwords,
                            b.user_sgpr,
                            b.root_param,
                            b.table_dword_offset
                        );
                    }
                    let lo = a.inst.saturating_sub(60);
                    let hi = (a.inst + 3).min(fe.insts.len());
                    for (idx, inst) in fe.insts[lo..hi].iter().enumerate() {
                        let mark = if lo + idx == a.inst { ">>>" } else { "   " };
                        eprintln!("  {mark} {:5x}: {}", inst.offset, inst.to_llvm());
                    }
                    if a.detail.contains("unk") {
                        let target = &fe.insts[a.inst];
                        eprintln!("  -- writers of source regs before {:#x}:", a.offset);
                        for src in &target.src {
                            if let vispot_rdna2::isa::Operand::Sreg { idx: base, count } = *src
                                && count >= 2
                            {
                                for w in fe.insts[..a.inst].iter().rev() {
                                    let hits = w.dst.iter().any(|d| {
                                        matches!(
                                            *d,
                                            vispot_rdna2::isa::Operand::Sreg { idx, count: c }
                                                if idx < base + count && base < idx + c
                                        )
                                    });
                                    if hits {
                                        eprintln!("     {:5x}: {}", w.offset, w.to_llvm());
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

fn scan_ffx(show: Option<&str>, show_limit: usize, out: &mut Totals) {
    let Some(pe) = read_game_file(FIDELITYFX_DLL) else {
        println!("ffx: skipped ({FIDELITYFX_DLL} not available)");
        return;
    };
    let Ok(shaders) = accc_shaders(&pe) else {
        println!("ffx: failed to parse {FIDELITYFX_DLL}");
        return;
    };
    for sh in shaders {
        let label = format!("ffx:{}", sh.entry());
        match frontend_from_accc(sh.accc) {
            Ok(fe) => scan_one(&fe, "FFX", &label, show, show_limit, out),
            Err(_) => *out.failed.entry("FFX").or_default() += 1,
        }
    }
}

fn scan_pso_dump(show: Option<&str>, show_limit: usize, out: &mut Totals) {
    let dir = std::env::var("PSO_DUMP_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from(".cache/pso-dump"));
    let Ok(entries) = std::fs::read_dir(&dir) else {
        println!("pso-dump: skipped ({} not found)", dir.display());
        return;
    };
    let mut paths: Vec<PathBuf> = entries.filter_map(|e| e.ok().map(|e| e.path())).collect();
    paths.sort();
    for p in paths {
        let Some(name) = p.file_name().and_then(|n| n.to_str()) else {
            continue;
        };
        if let Some(prefix) = name.strip_suffix("-hw.bin") {
            let base = dir.join(prefix);
            let rd = |s: &str| std::fs::read(format!("{}-{s}.bin", base.display())).ok();
            let (Some(hw), Some(id), Some(code), Some(bind)) =
                (rd("hw"), rd("id"), rd("code"), rd("bind"))
            else {
                continue;
            };
            match Accc::from_parts(&hw, &id, &code, &bind)
                .ok()
                .and_then(|a| frontend_from_accc(a).ok())
            {
                Some(fe) => scan_one(&fe, "dump-CS", prefix, show, show_limit, out),
                None => *out.failed.entry("dump-CS").or_default() += 1,
            }
        } else if name.ends_with("-vs.bin")
            || name.ends_with("-ps.bin")
            || name.ends_with("-ms.bin")
        {
            let Ok(blob) = std::fs::read(&p) else {
                continue;
            };
            let bucket = if name.ends_with("-ps.bin") {
                "dump-PS"
            } else if name.ends_with("-ms.bin") {
                "dump-MS"
            } else {
                "dump-VS/MS"
            };
            let ok = Container::parse(&blob)
                .ok()
                .and_then(|c| {
                    let gp = GraphicsProgram::from_container(&c).ok()?;
                    let fe = graphics_frontend(&gp).ok()?;
                    scan_one(&fe, bucket, name, show, show_limit, out);
                    Some(())
                })
                .is_some();
            if !ok {
                *out.failed.entry(bucket).or_default() += 1;
            }
        }
    }
}

fn scan_rpf(show: Option<&str>, show_limit: usize, only_off: Option<usize>, out: &mut Totals) {
    let Some(file) = title::read_archive() else {
        println!("shaders.rpf: skipped (game files not available)");
        return;
    };
    let work: Vec<(usize, Vec<u8>)> = title::scan(&file)
        .iter()
        .filter(|rec| only_off.is_none_or(|o| rec.offset == o))
        .filter_map(|rec| Some((rec.offset, rec.inflate()?)))
        .collect();
    let acc: Mutex<Totals> = Mutex::new(Totals::default());
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
                let mut local = Totals::default();
                for (off, dxbc) in chunk {
                    let Ok(c) = Container::parse(dxbc) else {
                        continue;
                    };
                    let bucket = match title::shader_kind(&c) {
                        Some(1) => "rpf-VS",
                        Some(0) => "rpf-PS",
                        Some(13) => "rpf-MS",
                        Some(5) => "rpf-CS",
                        _ => continue,
                    };
                    let label = format!("rpf@{off:#x}({bucket})");
                    let ok = if bucket == "rpf-CS" {
                        title::fssm_bytes(&c)
                            .ok()
                            .and_then(|raw| {
                                let f = Fssm::parse(&raw).ok()?;
                                let cs = f.compute.as_ref()?;
                                let fe = title_compute_frontend(cs).ok()?;
                                scan_one(&fe, bucket, &label, show, show_limit, &mut local);
                                Some(())
                            })
                            .is_some()
                    } else {
                        GraphicsProgram::from_container(&c)
                            .ok()
                            .and_then(|p| {
                                let fe = graphics_frontend(&p).ok()?;
                                scan_one(&fe, bucket, &label, show, show_limit, &mut local);
                                Some(())
                            })
                            .is_some()
                    };
                    if !ok {
                        *local.failed.entry(bucket).or_default() += 1;
                    }
                }
                acc.lock().unwrap().merge(local);
            });
        }
    });
    out.merge(acc.into_inner().unwrap());
}

fn main() {
    let show = std::env::var("ACCESS_SHOW").ok();
    let show_limit = std::env::var("ACCESS_SHOW_LIMIT")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or(3);
    let no_rpf = std::env::var("ACCESS_NO_RPF").is_ok();
    let only_off = std::env::var("ACCESS_RPF_OFFSET")
        .ok()
        .and_then(|v| usize::from_str_radix(v.trim_start_matches("0x"), 16).ok());
    let mut totals = Totals::default();
    if only_off.is_none() {
        scan_ffx(show.as_deref(), show_limit, &mut totals);
        scan_pso_dump(show.as_deref(), show_limit, &mut totals);
    }
    if !no_rpf {
        scan_rpf(show.as_deref(), show_limit, only_off, &mut totals);
    }

    let total_progs: usize = totals.programs.values().sum();
    let total_failed: usize = totals.failed.values().sum();
    let total_bounded: usize = totals.bounded.values().sum();
    let total_unbounded: usize = totals.classes.values().map(|s| s.accesses).sum();

    println!("=== Device-Memory Access Class Sweep ===");
    println!(
        "Programs: {total_progs} scanned ({total_failed} failed) | Accesses: {} total, {total_bounded} bounded, {total_unbounded} unbounded",
        totals.total_accesses
    );
    print!("By bucket:");
    for (b, n) in &totals.programs {
        let f = totals.failed.get(b).copied().unwrap_or(0);
        print!(" {b}={n}");
        if f > 0 {
            print!("(fail:{f})");
        }
    }
    println!();
    print!("Bounded breakdown:");
    for (r, n) in &totals.bounded {
        print!(" {r:?}={n}");
    }
    println!("\n");

    let mut rows: Vec<_> = totals.classes.iter().collect();
    rows.sort_by(|a, b| b.1.accesses.cmp(&a.1.accesses).then_with(|| a.0.cmp(b.0)));

    println!(
        "{:<36} {:>9} {:>8}  {:<32}  Examples",
        "Class", "Accesses", "Programs", "Stages"
    );
    println!("{}", "-".repeat(120));
    for (cls, st) in rows {
        let stages = st
            .by_bucket
            .iter()
            .map(|(b, c)| format!("{b}:{c}"))
            .collect::<Vec<_>>()
            .join(", ");
        let ex = st.examples.join(" ; ");
        println!(
            "{:<36} {:>9} {:>8}  {:<32}  {ex}",
            cls.to_string(),
            st.accesses,
            st.programs,
            stages
        );
    }
}
