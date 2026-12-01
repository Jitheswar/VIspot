//! Scalar (`s_load_dword*`) and FLAT/GLOBAL (`flat_load*`/`global_load*`)
//! loads of the title corpus (`shaders.rpf`, read-only in memory, and
//! `.cache/pso-dump/`) that the resource analysis does not recognise as
//! descriptor-table fetches (counts only).
//!
//! The emitter reads an unclassified load from the raw 64-bit SGPR or VGPR
//! pair, an unbounded device address: when the pair is really a 32-bit table
//! pointer plus a run-time offset (a waterfall loop's
//! `s_add_u32 lo, s_heap, s_index` / `s_add_u32 hi, 0, src_scc`, or a VGPR
//! pair `{s_heap + v_idx, 0}`), that is an address the GPU has no mapping for,
//! and the load never completes (Xid 109, story-loading.md §12.8 & §12.10).
//!
//! Per stage: programs, programs with unclassified `s_load` / `flat_load`,
//! load counts, and the instructions that last wrote the address pair
//! (pattern counts).
//!
//! Buffer accesses (`buffer_*`, `tbuffer_*`, `s_buffer_load*`): how many go
//! through a V# built from a 4-SGPR root descriptor's address words (bounded
//! by the root size, abi.rs ABI 8: mesh aa2a2ee0d26579bf, story-loading.md
//! §12.14), and how many through a V# of unknown origin (raw base, the
//! shader's own num_records), keyed by the writers of V# words 0/1.
//!
//! `SMEM_SHOW=<pattern>` / `FLAT_SHOW=<pattern>` prints the instructions before
//! the first matching load of a program whose writer matches `<pattern>`.
//! `PSO_DUMP_DIR=<path>` overrides `.cache/pso-dump`.
//!
//! `cargo run --release -p vispot-rdna2 --example smem_pointer_report`

use std::collections::{BTreeMap, HashSet};
use std::path::PathBuf;
use std::sync::Mutex;
use vispot_rdna2::accc::Accc;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::{Encoding, Extra, FlatSeg, Instruction, Operand};
use vispot_rdna2::resources::{Origin, Role};
use vispot_rdna2::title;
use vispot_rdna2::translator::{
    Frontend, GraphicsProgram, frontend_from_accc, graphics_frontend, title_compute_frontend,
};

const STAGES: [&str; 4] = ["VS", "PS", "MS", "CS"];

#[derive(Default)]
struct Stage {
    programs: usize,
    failed: usize,
    with_raw_smem: usize,
    raw_smem: usize,
    /// Writer of the SMEM base pair's low half (and high half).
    smem_writers: BTreeMap<String, usize>,
    with_raw_flat: usize,
    raw_flat: usize,
    /// Writer of the FLAT/GLOBAL address pair (`v[lo:hi]` or `s[lo:hi]`).
    flat_writers: BTreeMap<String, usize>,
    /// Subset of raw SMEM/FLAT loads whose high half looks like 0/carry or
    /// whose addressing mode uses `saddr` (32-bit table-pointer suspects).
    suspects: BTreeMap<String, usize>,
    /// Buffer accesses bounded by a root descriptor size (and programs).
    root_bounded: usize,
    with_root_bounded: usize,
    /// Buffer accesses through a V# of unknown origin (and programs).
    unknown_vsharp: usize,
    with_unknown_vsharp: usize,
    /// Writers of an unknown V#'s words 0 / 1.
    vsharp_writers: BTreeMap<String, usize>,
}

impl Stage {
    fn add(&mut self, o: Stage) {
        self.with_raw_smem += o.with_raw_smem;
        self.raw_smem += o.raw_smem;
        self.with_raw_flat += o.with_raw_flat;
        self.raw_flat += o.raw_flat;
        self.root_bounded += o.root_bounded;
        self.with_root_bounded += o.with_root_bounded;
        self.unknown_vsharp += o.unknown_vsharp;
        self.with_unknown_vsharp += o.with_unknown_vsharp;
        for (dst, src) in [
            (&mut self.smem_writers, o.smem_writers),
            (&mut self.flat_writers, o.flat_writers),
            (&mut self.suspects, o.suspects),
            (&mut self.vsharp_writers, o.vsharp_writers),
        ] {
            for (k, v) in src {
                *dst.entry(k).or_default() += v;
            }
        }
    }
}

fn is_zero_hi(hi: &str) -> bool {
    hi.ends_with(" 0x0")
        || hi.contains("0x0,0x0")
        || hi.contains("0x0,Scc")
        || hi.contains("Scc,0x0")
        || hi.starts_with("v_add_co_ci_u32 0x0,0x0")
        || hi.starts_with("s_addc_u32 0x0,0x0")
}

fn operand_kind(o: &Operand) -> String {
    match o {
        Operand::Sreg { idx, count: 1 } => format!("s{idx}"),
        Operand::Sreg { idx, count } => format!("s[{idx}:{}]", idx + count - 1),
        Operand::Vreg { count: 1, .. } => "v".into(),
        Operand::Vreg { count, .. } => format!("v[{count}]"),
        Operand::Special(s) => format!("{s:?}"),
        o => match o.const_u32() {
            Some(c) => format!("{c:#x}"),
            None => "?".into(),
        },
    }
}

fn writer_str(p: Option<&Instruction>, fallback: String) -> String {
    match p {
        Some(p) => format!(
            "{} {}",
            p.name,
            p.src.iter().map(operand_kind).collect::<Vec<_>>().join(",")
        ),
        None => fallback,
    }
}

fn last_sreg_writer(insts: &[Instruction], reg: u8) -> Option<&Instruction> {
    insts.iter().rev().find(|p| {
        p.dst
            .iter()
            .any(|d| matches!(*d, Operand::Sreg { idx, count } if idx <= reg && reg < idx + count))
    })
}

fn last_vreg_writer(insts: &[Instruction], reg: u8) -> Option<&Instruction> {
    insts.iter().rev().find(|p| {
        p.dst
            .iter()
            .any(|d| matches!(*d, Operand::Vreg { idx, count } if idx <= reg && reg < idx + count))
    })
}

fn scan(fe: &Frontend, label: &str, s: &mut Stage) {
    let fetches: HashSet<usize> = fe.resources.fetches.iter().map(|f| f.inst).collect();
    let smem_show = std::env::var("SMEM_SHOW").ok();
    let flat_show = std::env::var("FLAT_SHOW").ok();
    let mut n_smem = 0;
    let mut n_flat = 0;
    let mut shown_smem = false;
    let mut shown_flat = false;
    let (mut n_root, mut n_unknown) = (0, 0);
    for u in &fe.resources.uses {
        let i = &fe.insts[u.inst];
        let buffer = matches!(i.enc, Encoding::Mubuf | Encoding::Mtbuf)
            || i.name.starts_with("s_buffer_load");
        if !buffer || u.role != Role::Resource {
            continue;
        }
        if fe.resources.root_bound(u.inst).is_some() {
            n_root += 1;
        } else if u.origin == Origin::Unknown {
            n_unknown += 1;
            let base = match i.enc {
                Encoding::Smem => i.src.first(),
                _ => i.src.get(i.src.len().wrapping_sub(2)),
            };
            if let Some(&Operand::Sreg { idx, .. }) = base {
                let w = |r: u8| {
                    writer_str(
                        last_sreg_writer(&fe.insts[..u.inst], r),
                        format!("user s{r}"),
                    )
                };
                *s.vsharp_writers
                    .entry(format!("{} | w1: {}", w(idx), w(idx + 1)))
                    .or_default() += 1;
            }
        }
    }
    s.root_bounded += n_root;
    s.with_root_bounded += (n_root > 0) as usize;
    s.unknown_vsharp += n_unknown;
    s.with_unknown_vsharp += (n_unknown > 0) as usize;
    for (k, i) in fe.insts.iter().enumerate() {
        if fetches.contains(&k) {
            continue;
        }
        if i.enc == Encoding::Smem && i.name.starts_with("s_load") {
            n_smem += 1;
            let Some(Operand::Sreg { idx: base, .. }) = i.src.first().copied() else {
                continue;
            };
            let lo = writer_str(
                last_sreg_writer(&fe.insts[..k], base),
                format!("user s{base}"),
            );
            let hi = writer_str(
                last_sreg_writer(&fe.insts[..k], base + 1),
                format!("user s{}", base + 1),
            );
            let key = format!("{lo} | hi: {hi}");
            if is_zero_hi(&hi) {
                *s.suspects.entry(format!("SMEM {key}")).or_default() += 1;
            }
            if smem_show.as_ref().is_some_and(|v| key.contains(v)) && !shown_smem {
                shown_smem = true;
                eprintln!(
                    "=== SMEM [{label}] user_sgprs={} key={key} ===",
                    fe.accc.hw.rsrc2.user_sgpr
                );
                for p in &fe.insts[k.saturating_sub(80)..=k] {
                    eprintln!("  {:5x}: {}", p.offset, p.to_llvm());
                }
            }
            *s.smem_writers.entry(key).or_default() += 1;
        } else if i.enc == Encoding::Flat
            && i.name.contains("load")
            && !matches!(
                i.extra,
                Extra::Flat {
                    seg: FlatSeg::Scratch,
                    ..
                }
            )
        {
            n_flat += 1;
            let saddr = match i.src.last() {
                Some(&Operand::Sreg { idx, .. }) if i.src.len() > 1 => Some(idx),
                _ => None,
            };
            let (key, suspect) = match saddr {
                Some(sa) => {
                    let lo =
                        writer_str(last_sreg_writer(&fe.insts[..k], sa), format!("user s{sa}"));
                    let hi = writer_str(
                        last_sreg_writer(&fe.insts[..k], sa + 1),
                        format!("user s{}", sa + 1),
                    );
                    let susp = is_zero_hi(&hi);
                    (format!("saddr: {lo} | hi: {hi}"), susp)
                }
                None => match i.src.first().copied() {
                    Some(Operand::Vreg { idx: va, count: 2 }) => {
                        let lo =
                            writer_str(last_vreg_writer(&fe.insts[..k], va), format!("in v{va}"));
                        let hi = writer_str(
                            last_vreg_writer(&fe.insts[..k], va + 1),
                            format!("in v{}", va + 1),
                        );
                        let susp = is_zero_hi(&hi);
                        (format!("vaddr64: {lo} | hi: {hi}"), susp)
                    }
                    other => (format!("vaddr?: {other:?}"), true),
                },
            };
            if suspect {
                *s.suspects.entry(format!("FLAT {key}")).or_default() += 1;
            }
            if flat_show.as_ref().is_some_and(|v| key.contains(v)) && !shown_flat {
                shown_flat = true;
                eprintln!(
                    "=== FLAT [{label}] user_sgprs={} key={key} ===",
                    fe.accc.hw.rsrc2.user_sgpr
                );
                for p in &fe.insts[k.saturating_sub(80)..=k] {
                    eprintln!("  {:5x}: {}", p.offset, p.to_llvm());
                }
            }
            *s.flat_writers.entry(key).or_default() += 1;
        }
    }
    s.raw_smem += n_smem;
    s.with_raw_smem += (n_smem > 0) as usize;
    s.raw_flat += n_flat;
    s.with_raw_flat += (n_flat > 0) as usize;
}

fn print_stage(name: &str, s: &Stage) {
    println!(
        "{name}: {} programs ({} failed), SMEM raw {} ({} progs), FLAT raw {} ({} progs), \
         buffer V# root-bounded {} ({} progs), unknown V# {} ({} progs)",
        s.programs,
        s.failed,
        s.raw_smem,
        s.with_raw_smem,
        s.raw_flat,
        s.with_raw_flat,
        s.root_bounded,
        s.with_root_bounded,
        s.unknown_vsharp,
        s.with_unknown_vsharp
    );
    if !s.vsharp_writers.is_empty() {
        println!("  [unknown buffer V#: w0 | w1 writers]");
        let mut w: Vec<_> = s.vsharp_writers.iter().collect();
        w.sort_by(|a, b| b.1.cmp(a.1));
        for (k, v) in w.iter().take(12) {
            println!("    {v:6}  {k}");
        }
    }
    if !s.smem_writers.is_empty() {
        println!("  [SMEM]");
        let mut w: Vec<_> = s.smem_writers.iter().collect();
        w.sort_by(|a, b| b.1.cmp(a.1));
        for (k, v) in w.iter().take(12) {
            println!("    {v:6}  {k}");
        }
    }
    if !s.flat_writers.is_empty() {
        println!("  [FLAT/GLOBAL]");
        let mut w: Vec<_> = s.flat_writers.iter().collect();
        w.sort_by(|a, b| b.1.cmp(a.1));
        for (k, v) in w.iter().take(20) {
            println!("    {v:6}  {k}");
        }
    }
    if !s.suspects.is_empty() {
        println!("  [SUSPECT zero-hi]");
        let mut w: Vec<_> = s.suspects.iter().collect();
        w.sort_by(|a, b| b.1.cmp(a.1));
        for (k, v) in w.iter().take(30) {
            println!("    {v:6}  {k}");
        }
    }
}

fn scan_pso_dump() {
    let dir = std::env::var("PSO_DUMP_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from(".cache/pso-dump"));
    let Ok(entries) = std::fs::read_dir(&dir) else {
        println!("pso-dump: skipped ({} not found)", dir.display());
        return;
    };
    let mut cs_stage = Stage::default();
    let mut gfx_stage = Stage::default();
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
                Some(fe) => {
                    cs_stage.programs += 1;
                    scan(&fe, prefix, &mut cs_stage);
                }
                None => cs_stage.failed += 1,
            }
        } else if name.ends_with("-vs.bin")
            || name.ends_with("-ps.bin")
            || name.ends_with("-ms.bin")
        {
            let Ok(blob) = std::fs::read(&p) else {
                continue;
            };
            let ok = Container::parse(&blob)
                .ok()
                .and_then(|c| {
                    let gp = GraphicsProgram::from_container(&c).ok()?;
                    let fe = graphics_frontend(&gp).ok()?;
                    scan(&fe, name, &mut gfx_stage);
                    Some(())
                })
                .is_some();
            if ok {
                gfx_stage.programs += 1;
            } else {
                gfx_stage.failed += 1;
            }
        }
    }
    print_stage("pso-dump CS", &cs_stage);
    print_stage("pso-dump GFX", &gfx_stage);
}

fn main() {
    scan_pso_dump();
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let work: Vec<(usize, Vec<u8>)> = title::scan(&file)
        .iter()
        .filter_map(|rec| Some((rec.offset, rec.inflate()?)))
        .collect();
    let acc: Mutex<[Stage; 4]> = Mutex::new(Default::default());
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
                for (off, dxbc) in chunk {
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
                    let label = format!("rpf@{off:#x} {}", STAGES[stage]);
                    let mut local = Stage::default();
                    let ok = if stage == 3 {
                        let fe = title::fssm_bytes(&c).ok().and_then(|raw| {
                            let f = Fssm::parse(&raw).ok()?;
                            let cs = f.compute.as_ref()?;
                            let fe = title_compute_frontend(cs).ok()?;
                            scan(&fe, &label, &mut local);
                            Some(())
                        });
                        fe.is_some()
                    } else {
                        GraphicsProgram::from_container(&c)
                            .ok()
                            .and_then(|p| {
                                let fe = graphics_frontend(&p).ok()?;
                                scan(&fe, &label, &mut local);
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
                    s.add(local);
                }
            });
        }
    });
    for (name, s) in STAGES.iter().zip(acc.lock().unwrap().iter()) {
        print_stage(name, s);
    }
}
