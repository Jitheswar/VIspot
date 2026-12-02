//! Local measurement aid: translates d3d12_xs compute corpus records
//! (`.cache/pipelines/corpus/<xx>/<key>.cjob`, see vkexec.c `cjob_record`)
//! with the current emitter and prints one line per record: key, SPIR-V
//! words, blocks in the machine CFG. With `--out DIR`, writes
//! `DIR/<key>.spv` for records over `--min-words` (default 0), for timing with
//! `vispot-rdna2`'s `pipeline_time` example. No translation cache is used.
//! Never commit output.
//!
//! `cargo run --release -p vispot-rdna2-capi --example cjob_spv -- [--out DIR] [--min-words N] <cjob>...`

use std::path::Path;

fn main() {
    let mut out: Option<String> = None;
    let mut min_words = 0usize;
    let mut files = Vec::new();
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--out" => out = args.next(),
            "--min-words" => min_words = args.next().and_then(|v| v.parse().ok()).unwrap_or(0),
            _ => files.push(a),
        }
    }
    for f in files {
        let key = Path::new(&f)
            .file_stem()
            .map(|s| s.to_string_lossy().into_owned())
            .unwrap_or_default();
        let Ok(buf) = std::fs::read(&f) else {
            println!("{key} unreadable");
            continue;
        };
        let rd = |o: usize| u32::from_le_bytes(buf[o..o + 4].try_into().unwrap()) as usize;
        if buf.len() < 28 || rd(0) != 0x4a435356 || rd(4) != 1 {
            println!("{key} not a cjob record");
            continue;
        }
        let (parts, hw, id, code, bind) = (rd(8), rd(12), rd(16), rd(20), rd(24));
        let p = &buf[28..];
        let total = if parts == 1 { hw + id + code + bind } else { code };
        if p.len() != total {
            println!("{key} truncated");
            continue;
        }
        let r = if parts == 1 {
            vispot_rdna2_capi::translate_parts(
                &p[..hw],
                &p[hw..hw + id],
                &p[hw + id..hw + id + code],
                &p[hw + id + code..],
                true,
                None,
            )
        } else {
            vispot_rdna2_capi::translate(&p[..code], true, None)
        };
        let m = match r {
            Ok(m) => m,
            Err((rc, e)) => {
                println!("{key} untranslated ({rc}): {e}");
                continue;
            }
        };
        let mut n = 0usize;
        let w = unsafe { vispot_rdna2_capi::vr2_words(&*m, &mut n) };
        let words = unsafe { std::slice::from_raw_parts(w, n) };
        println!("{key} {n} words");
        if let Some(dir) = &out
            && n >= min_words
        {
            let bytes: Vec<u8> = words.iter().flat_map(|x| x.to_le_bytes()).collect();
            std::fs::write(format!("{dir}/{key}.spv"), bytes).expect("write spv");
        }
    }
}
