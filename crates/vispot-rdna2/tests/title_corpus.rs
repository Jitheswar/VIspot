//! Title shader corpus (`shaders.rpf`, read in memory, never extracted):
//! FSSM layout checks over every container, then VS/PS translation +
//! `spirv-val --target-env vulkan1.3` over a sample (`VISPOT_TITLE_ALL=1`
//! for all). Skipped when the game files are absent. Modules are validated
//! from a scratch file in `CARGO_TARGET_TMPDIR`, deleted immediately.

use std::collections::{BTreeMap, BTreeSet};
use std::sync::Mutex;
use vispot_rdna2::dxbc::{Container, FourCC};
use vispot_rdna2::fssm::{Fssm, HwStage};
use vispot_rdna2::isa::{Decoder, Extra};
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::title;
use vispot_rdna2::translator::{GraphicsProgram, graphics_frontend};

/// Exports and v_interp attribute slots of a stage program (reachable code).
fn code_facts(code: &[u8], wave64: bool) -> (BTreeSet<u8>, BTreeSet<u8>) {
    let d = Decoder { wave64 };
    let (mut params, mut slots) = (BTreeSet::new(), BTreeSet::new());
    let start = vispot_rdna2::fssm::prologue_len(code);
    let end = vispot_rdna2::fssm::reachable_end(code, start, wave64).unwrap_or(start);
    let mut at = start;
    while at < end {
        let Ok(i) = d.decode(code, at) else { break };
        at += i.size as usize;
        match i.extra {
            Extra::Exp { target, .. } if (32..64).contains(&target) => {
                params.insert(target - 32);
            }
            Extra::Vintrp { attr, .. } => {
                slots.insert(attr);
            }
            _ => {}
        }
    }
    (params, slots)
}

#[test]
fn fssm_layout_holds_for_every_title_container() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let recs = title::scan(&file);
    let (mut n, mut vs, mut ps) = (0, 0, 0);
    let mut problems: BTreeMap<String, usize> = BTreeMap::new();
    let mut bad = |what: &str| *problems.entry(what.to_string()).or_default() += 1;
    for rec in &recs {
        let dxbc = rec.inflate().expect("packed record inflates to DXBC");
        let c = Container::parse(&dxbc).expect("DXBC");
        let raw = title::fssm_bytes(&c).expect("XBCH -> FSSM");
        let f = Fssm::parse(&raw).expect("FSSM");
        n += 1;
        let sig = |cc| vispot_rdna2::sig::parse(c.chunk(cc).unwrap().data).unwrap();
        if let Some(s) = f.stage(HwStage::Vs) {
            vs += 1;
            let v = s.vs.as_ref().unwrap();
            let isg = sig(FourCC::ISG1);
            let used: BTreeSet<u32> = isg
                .iter()
                .filter(|e| e.system_value == 0 && e.rw_mask != 0)
                .map(|e| e.register)
                .collect();
            let fetched: BTreeSet<u32> = v.fetch.iter().map(|r| r.reg as u32).collect();
            if v.fetch_shader && used != fetched {
                bad("VS fetch records != used ISG1 attributes");
            }
            if !v.fetch_shader && !v.fetch.is_empty() {
                bad("VS fetch records without a fetch shader");
            }
            let (params, _) = code_facts(s.code, !s.wave32);
            let recorded: BTreeSet<u8> = v.params.iter().map(|p| p.param).collect();
            // A VS with no parameter outputs still exports a dummy param0.
            if params
                .iter()
                .any(|p| !recorded.contains(p) && (*p as usize) < v.params.len())
            {
                bad("VS param export without a param record");
            }
            let osg: BTreeSet<u32> = sig(FourCC::OSG1).iter().map(|e| e.register).collect();
            if v.params.iter().any(|p| !osg.contains(&(p.reg as u32))) {
                bad("VS param record register not in OSG1");
            }
        }
        if let Some(s) = f.stage(HwStage::Ps) {
            ps += 1;
            let p = s.ps.as_ref().unwrap();
            let (_, slots) = code_facts(s.code, !s.wave32);
            let recorded: BTreeSet<u8> = p.interps.iter().map(|r| r.slot).collect();
            if !slots.is_subset(&recorded) {
                bad("PS v_interp slot without an interpolant record");
            }
            let isg: BTreeSet<u32> = sig(FourCC::ISG1).iter().map(|e| e.register).collect();
            if p.interps.iter().any(|r| !isg.contains(&(r.reg as u32))) {
                bad("PS interpolant register not in ISG1");
            }
            if !s.export_sites_consistent() {
                bad("PS export site holds no listed variant");
            }
            if p.input_ena & 0x7f == 0 {
                bad("PS without barycentric input");
            }
        }
    }
    println!("{n} containers: {vs} with a VS stage, {ps} with a PS stage; problems {problems:?}");
    assert_eq!(n, recs.len());
    assert!(n > 20_000 && vs > 1_000 && ps > 10_000);
    // Known exceptions are listed explicitly so new ones fail the test.
    let allowed: BTreeMap<&str, usize> = BTreeMap::new();
    for (k, v) in &problems {
        assert!(allowed.get(k.as_str()).is_some_and(|a| v <= a), "{k}: {v}");
    }
}

#[test]
fn title_vs_ps_translate_and_validate() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let every = if std::env::var("VISPOT_TITLE_ALL").is_ok() {
        1
    } else {
        9
    };
    let have_val = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    let mut work = vec![];
    for (k, rec) in title::scan(&file).iter().enumerate() {
        if k % every != 0 {
            continue;
        }
        let dxbc = rec.inflate().unwrap();
        let c = Container::parse(&dxbc).unwrap();
        if matches!(title::shader_kind(&c), Some(0 | 1)) {
            work.push(dxbc);
        }
    }
    #[derive(Default)]
    struct Acc {
        total: [usize; 2],
        ok: [usize; 2],
        valid: usize,
        invalid: Vec<String>,
        fail: BTreeMap<String, usize>,
    }
    let acc = Mutex::new(Acc::default());
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for (t, chunk) in work.chunks(work.len().div_ceil(threads).max(1)).enumerate() {
            let (acc, tmp) = (&acc, &tmp);
            sc.spawn(move || {
                for (j, dxbc) in chunk.iter().enumerate() {
                    let c = Container::parse(dxbc).unwrap();
                    let s = (title::shader_kind(&c) == Some(1)) as usize;
                    let r = GraphicsProgram::from_container(&c)
                        .map_err(|e| e.to_string())
                        .and_then(|p| {
                            let fe = graphics_frontend(&p).map_err(|e| e.to_string())?;
                            emit(
                                &fe,
                                EmitOptions {
                                    ftz32: false,
                                    ..Default::default()
                                },
                            )
                            .map_err(|e| e.to_string())
                        });
                    let r = r.map(|m| {
                        if !have_val {
                            return None;
                        }
                        let path = tmp.join(format!("title-{}-{t}-{j}.spv", std::process::id()));
                        let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
                        std::fs::write(&path, bytes).unwrap();
                        let out = std::process::Command::new("spirv-val")
                            .args(["--target-env", "vulkan1.3"])
                            .arg(&path)
                            .output()
                            .unwrap();
                        let _ = std::fs::remove_file(&path);
                        Some(out.status.success().then_some(()).ok_or_else(|| {
                            String::from_utf8_lossy(&out.stderr)
                                .lines()
                                .next()
                                .unwrap_or("")
                                .to_string()
                        }))
                    });
                    let mut a = acc.lock().unwrap();
                    a.total[s] += 1;
                    match r {
                        Ok(v) => {
                            a.ok[s] += 1;
                            match v {
                                Some(Ok(())) => a.valid += 1,
                                Some(Err(e)) => a.invalid.push(e),
                                None => {}
                            }
                        }
                        Err(e) => {
                            let tail = e.split(": ").skip(1).collect::<Vec<_>>();
                            let key: String = if e.starts_with("emit") && tail.len() >= 2 {
                                format!(
                                    "{} {}",
                                    tail[1],
                                    tail.get(2)
                                        .and_then(|x| x.split_whitespace().next())
                                        .unwrap_or("")
                                )
                            } else {
                                e.clone()
                            }
                            .chars()
                            .take(70)
                            .collect();
                            *a.fail.entry(key).or_default() += 1;
                        }
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    let pct = |s: usize| 100.0 * a.ok[s] as f64 / a.total[s].max(1) as f64;
    println!(
        "PS {}/{} ({:.1}%), VS {}/{} ({:.1}%) translated; spirv-val ok {} invalid {}",
        a.ok[0],
        a.total[0],
        pct(0),
        a.ok[1],
        a.total[1],
        pct(1),
        a.valid,
        a.invalid.len()
    );
    let mut f: Vec<_> = a.fail.iter().collect();
    f.sort_by_key(|x| std::cmp::Reverse(*x.1));
    for (k, v) in f.iter().take(12) {
        println!("  {v:6} {k}");
    }
    assert!(
        a.invalid.is_empty(),
        "spirv-val failures: {:?}",
        &a.invalid[..a.invalid.len().min(5)]
    );
    // Coverage floors (raise as coverage grows; regressions fail).
    assert!(pct(0) >= 99.0 && pct(1) >= 90.0, "coverage regression");
}

/// Title compute shaders (DXIL kind 5, FSSM CS record): the same programs the
/// title hands to the native compute PSO method (device `+0x218`). All are
/// translated; modules are checked with `spirv-val` when available.
#[test]
fn title_cs_translate_and_validate() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let have_val = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    let work: Vec<Vec<u8>> = title::scan(&file)
        .iter()
        .filter_map(|rec| rec.inflate())
        .filter(|d| Container::parse(d).is_ok_and(|c| title::shader_kind(&c) == Some(5)))
        .collect();
    #[derive(Default)]
    struct Acc {
        total: usize,
        ok: usize,
        invalid: Vec<String>,
        fail: BTreeMap<String, usize>,
    }
    let acc = Mutex::new(Acc::default());
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for (t, chunk) in work.chunks(work.len().div_ceil(threads).max(1)).enumerate() {
            let (acc, tmp) = (&acc, &tmp);
            sc.spawn(move || {
                for (j, dxbc) in chunk.iter().enumerate() {
                    let c = Container::parse(dxbc).unwrap();
                    let raw = title::fssm_bytes(&c).expect("XBCH -> FSSM");
                    let f = Fssm::parse(&raw).expect("FSSM");
                    let r = f
                        .compute
                        .as_ref()
                        .ok_or_else(|| "no CS record".to_string())
                        .and_then(|cs| {
                            let fe = vispot_rdna2::translator::title_compute_frontend(cs)
                                .map_err(|e| e.to_string())?;
                            emit(&fe, EmitOptions::default()).map_err(|e| e.to_string())
                        });
                    let invalid = match (&r, have_val) {
                        (Ok(m), true) => {
                            let path =
                                tmp.join(format!("title-cs-{}-{t}-{j}.spv", std::process::id()));
                            let bytes: Vec<u8> =
                                m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
                            std::fs::write(&path, bytes).unwrap();
                            let out = std::process::Command::new("spirv-val")
                                .args(["--target-env", "vulkan1.3"])
                                .arg(&path)
                                .output()
                                .unwrap();
                            let _ = std::fs::remove_file(&path);
                            (!out.status.success()).then(|| {
                                String::from_utf8_lossy(&out.stderr)
                                    .lines()
                                    .take(2)
                                    .collect::<Vec<_>>()
                                    .join(" ")
                            })
                        }
                        _ => None,
                    };
                    let mut a = acc.lock().unwrap();
                    a.total += 1;
                    match r {
                        Ok(_) => {
                            a.ok += 1;
                            a.invalid.extend(invalid);
                        }
                        Err(e) => {
                            // Error text without offsets, registers and operands.
                            let mut key = String::new();
                            let mut last_digit = false;
                            for ch in e.trim_start_matches("emit: ").chars() {
                                if ch.is_ascii_hexdigit() && (last_digit || ch.is_ascii_digit()) {
                                    if !last_digit {
                                        key.push('N');
                                    }
                                    last_digit = true;
                                } else {
                                    last_digit = false;
                                    key.push(ch);
                                }
                            }
                            let key: String = key
                                .split(" dmask")
                                .next()
                                .unwrap_or("")
                                .chars()
                                .take(110)
                                .collect();
                            *a.fail.entry(key).or_default() += 1;
                        }
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    let pct = 100.0 * a.ok as f64 / a.total.max(1) as f64;
    println!(
        "CS {}/{} ({pct:.1}%) translated; spirv-val invalid {}",
        a.ok,
        a.total,
        a.invalid.len()
    );
    let mut f: Vec<_> = a.fail.iter().collect();
    f.sort_by_key(|x| std::cmp::Reverse(*x.1));
    for (k, v) in f.iter().take(16) {
        println!("  {v:6} {k}");
    }
    assert!(a.total > 2_000);
    assert!(
        a.invalid.is_empty(),
        "spirv-val failures: {:?}",
        &a.invalid[..a.invalid.len().min(5)]
    );
    // Coverage floor (raise as coverage grows; regressions fail).
    assert!(pct >= 96.0, "coverage regression");
}

/// The digest index (`title::build_index`) covers the archive and every
/// sampled entry reads back to a container whose stage carries that digest.
#[test]
fn title_digest_index_resolves() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let t = std::time::Instant::now();
    let idx = title::build_index(&file);
    println!("{} digests indexed in {:.1?}", idx.len(), t.elapsed());
    assert!(idx.len() > 15_000);
    let path = vispot_rdna2::corpus::game_dir()
        .unwrap()
        .join(title::SHADERS_RPF);
    for e in idx.iter().step_by(idx.len() / 64) {
        let dxbc = title::read_record(&path, e).expect("record reads back");
        let c = Container::parse(&dxbc).unwrap();
        let raw = title::fssm_bytes(&c).unwrap();
        let f = Fssm::parse(&raw).unwrap();
        let found = f
            .stages
            .iter()
            .map(|s| s.code)
            .chain(f.compute.as_ref().map(|c| c.code))
            .chain(f.mesh.as_ref().map(|m| m.code))
            .any(|code| vispot_rdna2::fssm::code_digest(code) == Some(e.digest));
        assert!(found, "entry at {:#x} does not carry its digest", e.offset);
    }
}

/// Title mesh shaders (DXIL kind 13, FSSM mesh record at stage-table entry 8):
/// translated to `MeshEXT` modules and checked with `spirv-val` when
/// available. Every third container by default, all with `VISPOT_TITLE_ALL=1`.
#[test]
fn title_ms_translate_and_validate() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let every = if std::env::var("VISPOT_TITLE_ALL").is_ok() {
        1
    } else {
        3
    };
    let have_val = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    let mut work = vec![];
    let mut seen = 0usize;
    for rec in title::scan(&file).iter() {
        let dxbc = rec.inflate().unwrap();
        let c = Container::parse(&dxbc).unwrap();
        if title::shader_kind(&c) == Some(13) {
            if seen.is_multiple_of(every) {
                work.push(dxbc);
            }
            seen += 1;
        }
    }
    #[derive(Default)]
    struct Acc {
        total: usize,
        ok: usize,
        valid: usize,
        invalid: Vec<String>,
        fail: BTreeMap<String, usize>,
    }
    let acc = Mutex::new(Acc::default());
    // SPIR-V size: backend compile time grows with it (story loading had
    // ~3 MB mesh modules that took the driver a minute each).
    let words_total = std::sync::atomic::AtomicUsize::new(0);
    let words_max = std::sync::atomic::AtomicUsize::new(0);
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    std::thread::scope(|sc| {
        for (t, chunk) in work.chunks(work.len().div_ceil(threads).max(1)).enumerate() {
            let (acc, tmp, words_total, words_max) = (&acc, &tmp, &words_total, &words_max);
            sc.spawn(move || {
                for (j, dxbc) in chunk.iter().enumerate() {
                    let c = Container::parse(dxbc).unwrap();
                    let r = GraphicsProgram::from_container(&c)
                        .map_err(|e| e.to_string())
                        .and_then(|p| {
                            assert_eq!(p.interface.stage, vispot_rdna2::translator::Stage::Mesh);
                            let fe = graphics_frontend(&p).map_err(|e| e.to_string())?;
                            emit(
                                &fe,
                                EmitOptions {
                                    ftz32: false,
                                    ..Default::default()
                                },
                            )
                            .map_err(|e| e.to_string())
                        });
                    let r = r.map(|m| {
                        assert_eq!(m.stage, vispot_rdna2::spirv::ModuleStage::Mesh);
                        words_total.fetch_add(m.words.len(), std::sync::atomic::Ordering::Relaxed);
                        words_max.fetch_max(m.words.len(), std::sync::atomic::Ordering::Relaxed);
                        if !have_val {
                            return None;
                        }
                        let path = tmp.join(format!("title-ms-{}-{t}-{j}.spv", std::process::id()));
                        let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
                        std::fs::write(&path, bytes).unwrap();
                        let out = std::process::Command::new("spirv-val")
                            .args(["--target-env", "vulkan1.3"])
                            .arg(&path)
                            .output()
                            .unwrap();
                        let _ = std::fs::remove_file(&path);
                        Some(out.status.success().then_some(()).ok_or_else(|| {
                            String::from_utf8_lossy(&out.stderr)
                                .lines()
                                .next()
                                .unwrap_or("")
                                .to_string()
                        }))
                    });
                    let mut a = acc.lock().unwrap();
                    a.total += 1;
                    match r {
                        Ok(v) => {
                            a.ok += 1;
                            match v {
                                Some(Ok(())) => a.valid += 1,
                                Some(Err(e)) => a.invalid.push(e),
                                None => {}
                            }
                        }
                        Err(e) => {
                            let tail = e.split(": ").skip(1).collect::<Vec<_>>();
                            let key: String = if e.starts_with("emit") && tail.len() >= 2 {
                                format!(
                                    "{} {}",
                                    tail[1],
                                    tail.get(2)
                                        .and_then(|x| x.split_whitespace().next())
                                        .unwrap_or("")
                                )
                            } else {
                                e.clone()
                            }
                            .chars()
                            .take(70)
                            .collect();
                            *a.fail.entry(key).or_default() += 1;
                        }
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    let pct = 100.0 * a.ok as f64 / a.total.max(1) as f64;
    println!(
        "MS {}/{} ({pct:.1}%) translated; spirv-val ok {} invalid {}; SPIR-V {} words total, {} max",
        a.ok,
        a.total,
        a.valid,
        a.invalid.len(),
        words_total.into_inner(),
        words_max.into_inner()
    );
    let mut f: Vec<_> = a.fail.iter().collect();
    f.sort_by_key(|x| std::cmp::Reverse(*x.1));
    for (k, v) in f.iter().take(12) {
        println!("  {v:6} {k}");
    }
    for e in a.invalid.iter().take(5) {
        println!("  invalid: {e}");
    }
    assert!(
        a.invalid.is_empty(),
        "spirv-val failures: {:?}",
        &a.invalid[..a.invalid.len().min(5)]
    );
    assert!(pct >= 99.0, "coverage regression");
}

/// Graphics S# (abi.rs ABI 5): the title steps S# by 16 bytes in VS, PS and
/// MS too, and reads them from a bindless sampler heap with no binding
/// record. Hybrid translations of a sample of such programs report that
/// SGPR (`sampler_heaps`, host numbering) and table extents covering every
/// table descriptor they consume, and pass `spirv-val`.
#[test]
fn title_graphics_sampler_heaps_and_table_extents() {
    use vispot_rdna2::resources::{Origin, Role};
    use vispot_rdna2::translator::{MESH_USER_SGPR_BASE, Stage, translate_graphics_hybrid};
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let have_val = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
    let per_stage = 24;
    let mut done: BTreeMap<u16, usize> = BTreeMap::new();
    let (mut s16, mut s32) = (0usize, 0usize);
    for rec in title::scan(&file).iter() {
        let dxbc = rec.inflate().unwrap();
        let c = Container::parse(&dxbc).unwrap();
        let Some(kind @ (0 | 1 | 13)) = title::shader_kind(&c) else {
            continue;
        };
        if done.get(&kind).copied().unwrap_or(0) >= per_stage {
            if done.len() == 3 && done.values().all(|&n| n >= per_stage) {
                break;
            }
            continue;
        }
        let Ok(p) = GraphicsProgram::from_container(&c) else {
            continue;
        };
        let Ok(fe) = graphics_frontend(&p) else {
            continue;
        };
        let heaps: BTreeSet<u8> = fe
            .resources
            .uses
            .iter()
            .filter(|u| u.role == Role::Sampler)
            .filter_map(|u| match u.origin {
                Origin::Table {
                    user_sgpr,
                    byte_offset,
                } => {
                    assert_eq!(byte_offset % 16, 0, "S# offsets are 16-byte aligned");
                    if byte_offset % 32 == 16 {
                        s16 += 1;
                    } else {
                        s32 += 1;
                    }
                    Some(user_sgpr)
                }
                Origin::DynamicTable { user_sgpr } => Some(user_sgpr),
                _ => None,
            })
            .filter(|s| {
                !p.bindings
                    .iter()
                    .any(|b| b.kind == 0x301 && b.user_sgpr == *s)
            })
            .collect();
        if heaps.is_empty() {
            continue;
        }
        let Ok((t, _)) = translate_graphics_hybrid(&dxbc, None, EmitOptions::default()) else {
            continue;
        };
        let base = if t.stage == Stage::Mesh {
            MESH_USER_SGPR_BASE
        } else {
            0
        };
        let want: Vec<u8> = heaps.iter().map(|s| s - base).collect();
        assert_eq!(t.sampler_heaps, want, "record {:#x}", rec.offset);
        for u in &fe.resources.uses {
            if let Origin::Table {
                user_sgpr,
                byte_offset,
            } = u.origin
            {
                let e = t.table_extents[&(user_sgpr - base)];
                assert!(
                    e.dynamic || e.bytes as i32 >= byte_offset + 16,
                    "record {:#x}: s{user_sgpr} +{byte_offset:#x} outside extent {e:?}",
                    rec.offset
                );
            }
        }
        if have_val {
            let path = tmp.join(format!("title-smp-{}-{kind}.spv", std::process::id()));
            let bytes: Vec<u8> = t
                .emitted
                .words
                .iter()
                .flat_map(|w| w.to_le_bytes())
                .collect();
            std::fs::write(&path, bytes).unwrap();
            let out = std::process::Command::new("spirv-val")
                .args(["--target-env", "vulkan1.3"])
                .arg(&path)
                .output()
                .unwrap();
            let _ = std::fs::remove_file(&path);
            assert!(
                out.status.success(),
                "record {:#x}: {}",
                rec.offset,
                String::from_utf8_lossy(&out.stderr)
            );
        }
        *done.entry(kind).or_default() += 1;
    }
    println!(
        "sampler-heap programs checked per kind: {done:?}; S# at 16 mod 32: {s16}, at 0 mod 32: {s32}"
    );
    assert!(done.len() == 3, "VS, PS and MS with a sampler heap");
    assert!(s16 > 0, "S# stride 16");
}
