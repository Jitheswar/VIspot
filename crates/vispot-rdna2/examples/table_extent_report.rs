//! Descriptor-table fetch extents of the title corpus (`shaders.rpf`,
//! read-only, in memory; counts only). For every VS/PS/MS/CS program: per
//! table user SGPR, the furthest byte its descriptor fetches reach
//! (`Report::table_extents`), grouped by what the FSSM binding records say
//! the SGPR is (resource table, sampler table, no record). Sizes the host's
//! raw descriptor-table copies (`vkexec.c` raw_table / cs_raw_table).
//!
//! Also the S# stride of sampler tables (`0x301`): binding-record byte offset
//! per register, and the byte offsets the code fetches S# at (mod 32).
//!
//! `cargo run --release -p vispot-rdna2 --example table_extent_report`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::resources::{Origin, Role};
use vispot_rdna2::title;
use vispot_rdna2::translator::{GraphicsProgram, graphics_frontend, title_compute_frontend};

const STAGES: [&str; 4] = ["VS", "PS", "MS", "CS"];
const GROUPS: [&str; 5] = [
    "resource table",
    "sampler table",
    "sampler heap (no record)",
    "no record, not S#",
    "root VA",
];
const BUCKETS: [u32; 6] = [256, 512, 1024, 2048, 4096, u32::MAX];

#[derive(Default)]
struct Stage {
    programs: usize,
    failed: usize,
    /// [group][bucket] table count.
    hist: [[usize; BUCKETS.len()]; 5],
    dynamic: [usize; 5],
    /// Max static extent per group: (bytes, record offset, sgpr).
    max: [(u32, usize, u8); 5],
    /// Binding record kinds (excluding static samplers).
    kinds: BTreeMap<u32, usize>,
    /// Programs whose S# table also provides a T#/V#.
    shared_sampler_table: usize,
    /// Unrecorded, non-S# table SGPRs: sgpr -> tables.
    other_sgprs: BTreeMap<u8, usize>,
    /// Sum of resource-table extents per program: (sum, programs).
    sum: (u64, usize),
    /// Programs with any resource/no-record table extent > 256 B.
    over256: usize,
}

#[derive(Default)]
struct Acc {
    st: [Stage; 4],
    /// 0x301 records: (register, table byte offset) -> count.
    sampler_records: BTreeMap<(u32, u32), usize>,
    /// Fetch byte offset mod 32 on 0x301 SGPRs.
    sampler_fetch_mod32: BTreeMap<i32, usize>,
    /// Sampler-use table byte offsets (any table SGPR), mod 32.
    sampler_use_mod32: BTreeMap<i32, usize>,
    /// Sampler-use table byte offsets on 0x301 SGPRs (first few values).
    sampler_use_offsets: BTreeMap<i32, usize>,
}

fn bucket(b: u32) -> usize {
    BUCKETS.iter().position(|&m| b <= m).unwrap()
}

fn main() {
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let work: Vec<(usize, Vec<u8>)> = title::scan(&file)
        .iter()
        .filter_map(|rec| Some((rec.offset, rec.inflate()?)))
        .collect();
    let acc = Mutex::new(Acc::default());
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for chunk in work.chunks(work.len().div_ceil(threads).max(1)) {
            let acc = &acc;
            sc.spawn(move || {
                for (offset, dxbc) in chunk {
                    let Ok(c) = Container::parse(dxbc) else {
                        continue;
                    };
                    let kind = title::shader_kind(&c);
                    let stage = match kind {
                        Some(1) => 0,
                        Some(0) => 1,
                        Some(13) => 2,
                        Some(5) => 3,
                        _ => continue,
                    };
                    let raw;
                    let fssm;
                    let prog;
                    let fe = if stage == 3 {
                        let Ok(r) = title::fssm_bytes(&c) else {
                            continue;
                        };
                        raw = r;
                        let Ok(f) = Fssm::parse(&raw) else { continue };
                        fssm = f;
                        let Some(cs) = fssm.compute.as_ref() else {
                            continue;
                        };
                        title_compute_frontend(cs).ok()
                    } else {
                        match GraphicsProgram::from_container(&c) {
                            Ok(p) => {
                                prog = p;
                                graphics_frontend(&prog).ok()
                            }
                            Err(_) => None,
                        }
                    };
                    let mut a = acc.lock().unwrap();
                    let Some(fe) = fe else {
                        a.st[stage].failed += 1;
                        continue;
                    };
                    let hw: Vec<_> = fe.accc.bindings.hw().collect();
                    let heaps = fe.resources.sampler_tables();
                    let group = |sgpr: u8| {
                        let kinds: Vec<u32> = hw
                            .iter()
                            .filter(|b| b.user_sgpr == sgpr && b.kind != 0x401)
                            .map(|b| b.kind)
                            .collect();
                        if kinds.contains(&0x301) {
                            1
                        } else if kinds.is_empty() {
                            if heaps.as_ref().is_ok_and(|h| h.contains(&sgpr)) {
                                2
                            } else {
                                3
                            }
                        } else if kinds.iter().all(|k| matches!(k, 0x300 | 0x302 | 0x303)) {
                            0
                        } else {
                            4
                        }
                    };
                    let a = &mut *a;
                    let s = &mut a.st[stage];
                    s.programs += 1;
                    s.shared_sampler_table += heaps.is_err() as usize;
                    for b in hw.iter().filter(|b| b.kind != 0x401) {
                        *s.kinds.entry(b.kind).or_default() += 1;
                    }
                    let mut over = false;
                    let mut sum = 0u64;
                    for (sgpr, e) in fe.resources.table_extents() {
                        let g = group(sgpr);
                        if e.dynamic {
                            s.dynamic[g] += 1;
                        }
                        if g == 3 {
                            *s.other_sgprs.entry(sgpr).or_default() += 1;
                        }
                        if e.bytes == 0 {
                            continue;
                        }
                        s.hist[g][bucket(e.bytes)] += 1;
                        if e.bytes > s.max[g].0 {
                            s.max[g] = (e.bytes, *offset, sgpr);
                        }
                        over |= g == 0 && e.bytes > 256;
                        if g == 0 {
                            sum += e.bytes as u64;
                        }
                    }
                    s.over256 += over as usize;
                    if sum > 0 {
                        s.sum.0 += sum;
                        s.sum.1 += 1;
                    }
                    for b in hw.iter().filter(|b| b.kind == 0x301) {
                        *a.sampler_records
                            .entry((b.register, b.table_byte_offset()))
                            .or_default() += 1;
                    }
                    for f in &fe.resources.fetches {
                        if group(f.user_sgpr) == 1
                            && let Some(o) = f.byte_offset
                        {
                            *a.sampler_fetch_mod32.entry(o.rem_euclid(32)).or_default() += 1;
                        }
                    }
                    for u in fe.resources.uses.iter().filter(|u| u.role == Role::Sampler) {
                        if let Origin::Table {
                            user_sgpr,
                            byte_offset,
                        } = u.origin
                        {
                            *a.sampler_use_mod32
                                .entry(byte_offset.rem_euclid(32))
                                .or_default() += 1;
                            if group(user_sgpr) == 1 {
                                *a.sampler_use_offsets.entry(byte_offset).or_default() += 1;
                            }
                        }
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    for (k, s) in a.st.iter().enumerate() {
        println!(
            "{}: {} programs analysed ({} frontend failures), {} read a resource table past 256 B, \
             mean resource-table bytes per program {}, {} share an S# table with T#/V#",
            STAGES[k],
            s.programs,
            s.failed,
            s.over256,
            s.sum.0 / s.sum.1.max(1) as u64,
            s.shared_sampler_table
        );
        println!("  binding kinds: {:x?}", s.kinds);
        if !s.other_sgprs.is_empty() {
            println!("  unrecorded non-S# table SGPRs: {:?}", s.other_sgprs);
        }
        for (g, name) in GROUPS.iter().enumerate() {
            let n: usize = s.hist[g].iter().sum();
            if n == 0 && s.dynamic[g] == 0 {
                continue;
            }
            let h: Vec<String> = BUCKETS
                .iter()
                .zip(s.hist[g])
                .map(|(m, c)| {
                    if *m == u32::MAX {
                        format!(">4096:{c}")
                    } else {
                        format!("<={m}:{c}")
                    }
                })
                .collect();
            println!(
                "  {name:18} {n:6} tables, max {:#x} B (record {:#x} s{}), {} with dynamic offsets; {}",
                s.max[g].0,
                s.max[g].1,
                s.max[g].2,
                s.dynamic[g],
                h.join(" ")
            );
        }
    }
    println!("0x301 sampler records (register, table byte offset): count");
    for ((r, o), n) in a.sampler_records.iter().take(16) {
        println!("  s{r:<3} +{o:#05x}: {n}");
    }
    println!(
        "S# fetch offsets on 0x301 tables, mod 32: {:?}",
        a.sampler_fetch_mod32
    );
    println!(
        "sampler uses from tables (any), offset mod 32: {:?}",
        a.sampler_use_mod32
    );
    let offs: Vec<String> = a
        .sampler_use_offsets
        .iter()
        .take(16)
        .map(|(o, n)| format!("+{o:#x}:{n}"))
        .collect();
    println!(
        "sampler uses on 0x301 tables by byte offset: {}",
        offs.join(" ")
    );
}
