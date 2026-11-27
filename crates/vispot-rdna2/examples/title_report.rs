//! Title shader corpus report (`shaders.rpf`, read-only, in memory): stage
//! mix, FSSM decode coverage, VS/PS translation coverage with the most
//! frequent unsupported features, and (with `--val`) `spirv-val` results.
//! Prints counts only; modules are validated from a scratch file under
//! `target/tmp` that is deleted immediately.
//!
//! `cargo run --release -p vispot-rdna2 --example title_report [-- --val] [--every N]`

use std::collections::BTreeMap;
use std::sync::Mutex;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::isa::Decoder;
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::title;
use vispot_rdna2::translator::{GraphicsProgram, graphics_frontend};

/// Normalises an error message into a histogram bucket.
fn bucket(msg: &str) -> String {
    let m = msg.split(": ").collect::<Vec<_>>();
    // "emit: unsupported at +0x..: <what>: <instruction>" -> "<what> <mnemonic>"
    if let Some(p) = m.iter().position(|s| s.starts_with("unsupported at")) {
        let what = m.get(p + 1).copied().unwrap_or("");
        let inst = m
            .get(p + 2)
            .map(|s| s.split_whitespace().next().unwrap_or(""))
            .unwrap_or("");
        return format!("{what} {inst}").trim().to_string();
    }
    msg.split(" at ")
        .next()
        .unwrap_or(msg)
        .chars()
        .take(90)
        .collect()
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let val = args.iter().any(|a| a == "--val");
    let every: usize = args
        .iter()
        .position(|a| a == "--every")
        .and_then(|i| args.get(i + 1)?.parse().ok())
        .unwrap_or(1);
    let Some(file) = title::read_archive() else {
        println!("SKIP: game files not available");
        return;
    };
    let recs = title::scan(&file);
    let mut kinds: BTreeMap<u16, [usize; 3]> = BTreeMap::new();
    let mut gaps: BTreeMap<String, usize> = BTreeMap::new();
    let mut work = vec![];
    for (n, rec) in recs.iter().enumerate() {
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        let kind = title::shader_kind(&c).unwrap_or(u16::MAX);
        let e = kinds.entry(kind).or_default();
        e[0] += 1;
        let Ok(raw) = title::fssm_bytes(&c) else {
            continue;
        };
        let Ok(f) = Fssm::parse(&raw) else { continue };
        e[1] += 1;
        let clean = f.stages.iter().all(|s| {
            let d = Decoder { wave64: !s.wave32 };
            let mut at = 0;
            while at < s.code.len() {
                match d.decode(s.code, at) {
                    Ok(i) if i.name == "s_code_end" => break,
                    Ok(i) => at += i.size as usize,
                    Err(err) => {
                        *gaps
                            .entry(
                                err.to_string()
                                    .split(" instruction ")
                                    .next()
                                    .unwrap_or("")
                                    .to_string(),
                            )
                            .or_default() += 1;
                        return false;
                    }
                }
            }
            true
        });
        if clean {
            e[2] += 1;
        }
        if (kind == 0 || kind == 1) && n % every == 0 {
            work.push((kind, dxbc));
        }
    }
    println!("{} packed records", recs.len());
    for (k, v) in &kinds {
        println!(
            "kind {k:3}: {:6} containers, {:6} FSSM parsed, {:6} fully decodable (linear)",
            v[0], v[1], v[2]
        );
    }
    // Translation (parallel).
    #[derive(Default)]
    struct Acc {
        ok: BTreeMap<u16, usize>,
        total: BTreeMap<u16, usize>,
        fail: BTreeMap<(u16, String), usize>,
        val_ok: usize,
        val_bad: Vec<String>,
    }
    let acc = Mutex::new(Acc::default());
    let tmp = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../target/tmp");
    std::fs::create_dir_all(&tmp).unwrap();
    let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
    let chunks: Vec<_> = work.chunks(work.len().div_ceil(threads).max(1)).collect();
    std::thread::scope(|sc| {
        for (t, chunk) in chunks.iter().enumerate() {
            let acc = &acc;
            let tmp = &tmp;
            sc.spawn(move || {
                for (j, (kind, dxbc)) in chunk.iter().enumerate() {
                    let c = Container::parse(dxbc).unwrap();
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
                            .map_err(|e| format!("emit: {e}"))
                        });
                    let mut a = acc.lock().unwrap();
                    *a.total.entry(*kind).or_default() += 1;
                    match r {
                        Ok(m) => {
                            *a.ok.entry(*kind).or_default() += 1;
                            drop(a);
                            if val {
                                let path =
                                    tmp.join(format!("title-{}-{t}-{j}.spv", std::process::id()));
                                let bytes: Vec<u8> =
                                    m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
                                std::fs::write(&path, bytes).unwrap();
                                let out = std::process::Command::new("spirv-val")
                                    .args(["--target-env", "vulkan1.3"])
                                    .arg(&path)
                                    .output();
                                let _ = std::fs::remove_file(&path);
                                let mut a = acc.lock().unwrap();
                                match out {
                                    Ok(o) if o.status.success() => a.val_ok += 1,
                                    Ok(o) => {
                                        let msg = String::from_utf8_lossy(&o.stderr)
                                            .lines()
                                            .next()
                                            .unwrap_or("")
                                            .to_string();
                                        a.val_bad.push(format!("kind {kind}: {msg}"));
                                    }
                                    Err(e) => a.val_bad.push(format!("spirv-val: {e}")),
                                }
                            }
                        }
                        Err(e) => *a.fail.entry((*kind, bucket(&e))).or_default() += 1,
                    }
                }
            });
        }
    });
    let a = acc.into_inner().unwrap();
    for (k, n) in &a.total {
        let ok = a.ok.get(k).copied().unwrap_or(0);
        println!(
            "translate {}: {ok}/{n} ({:.1}%)",
            if *k == 0 { "PS" } else { "VS" },
            100.0 * ok as f64 / *n as f64
        );
    }
    let mut f: Vec<_> = a.fail.into_iter().collect();
    f.sort_by_key(|x| std::cmp::Reverse(x.1));
    for ((k, why), n) in f.iter().take(40) {
        println!("  fail {n:6} {} {why}", if *k == 0 { "PS" } else { "VS" });
    }
    if val {
        println!(
            "spirv-val vulkan1.3: {} ok, {} failed",
            a.val_ok,
            a.val_bad.len()
        );
        let mut h: BTreeMap<String, usize> = BTreeMap::new();
        for b in &a.val_bad {
            *h.entry(b.chars().take(140).collect()).or_default() += 1;
        }
        let mut h: Vec<_> = h.into_iter().collect();
        h.sort_by_key(|x| std::cmp::Reverse(x.1));
        for (m, n) in h.iter().take(15) {
            println!("  val-fail {n:5} {m}");
        }
    }
}
