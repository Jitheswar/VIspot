use std::collections::{BTreeMap, BTreeSet};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process;
use vispot::pe::{self, ImportSym};
use vispot::{resolve_game_dir, verify_pe32plus_x64};

const USAGE: &str =
    "usage: vispot [check | imports [--missing] | iat [HEXVA...] | precompile [THREADS]]
  check             verify the game executable (default)
  precompile        warm the recorded RDNA2 compute and mesh PSO corpus in .cache/pipelines
                    (scripts/precompile.sh; THREADS defaults to the logical CPUs)
  imports           list every DLL import of the exe and shipped DLLs
  imports --missing only DLLs provided neither by the game dir nor by Wine
  iat [HEXVA...]    map IAT slot addresses of the exe to dll!symbol";

fn die(msg: impl std::fmt::Display) -> ! {
    eprintln!("vispot: {msg}");
    process::exit(1);
}

fn game_dir() -> PathBuf {
    let cwd = env::current_dir().unwrap_or_else(|e| die(format!("cwd: {e}")));
    resolve_game_dir(&cwd).unwrap_or_else(|e| die(e))
}

/// Locates Wine's PE DLL directory: `VISPOT_WINE_DLLDIR` or `<wine>/../lib/wine/x86_64-windows`.
fn wine_dll_dir() -> Option<PathBuf> {
    if let Some(d) = env::var_os("VISPOT_WINE_DLLDIR") {
        return Some(PathBuf::from(d));
    }
    let path = env::var_os("PATH")?;
    env::split_paths(&path)
        .map(|p| p.join("wine"))
        .find(|p| p.is_file())
        .and_then(|w| fs::canonicalize(w).ok())
        .and_then(|w| {
            w.parent()?
                .parent()
                .map(|p| p.join("lib/wine/x86_64-windows"))
        })
        .filter(|p| p.is_dir())
}

fn lower_names(dir: &Path) -> BTreeSet<String> {
    fs::read_dir(dir)
        .map(|rd| {
            rd.filter_map(|e| e.ok())
                .map(|e| e.file_name().to_string_lossy().to_ascii_lowercase())
                .collect()
        })
        .unwrap_or_default()
}

fn cmd_imports(missing_only: bool) {
    let dir = game_dir();
    let mut images: Vec<PathBuf> = vec![dir.join("game_scarlett_master.exe")];
    let mut entries: Vec<PathBuf> = fs::read_dir(&dir)
        .unwrap_or_else(|e| die(e))
        .filter_map(|e| e.ok().map(|e| e.path()))
        .filter(|p| p.extension().is_some_and(|x| x.eq_ignore_ascii_case("dll")))
        .collect();
    entries.sort();
    images.extend(entries);

    let shipped = lower_names(&dir);
    let wine = wine_dll_dir().map(|d| lower_names(&d)).unwrap_or_default();
    // dll -> symbol -> importers
    let mut all: BTreeMap<String, BTreeMap<ImportSym, BTreeSet<String>>> = BTreeMap::new();
    for img in &images {
        let data = fs::read(img).unwrap_or_else(|e| die(format!("{}: {e}", img.display())));
        let who = img.file_name().unwrap().to_string_lossy().into_owned();
        let map = pe::imports(&data).unwrap_or_else(|e| die(format!("{who}: {e}")));
        for (dll, syms) in map {
            let e = all.entry(dll).or_default();
            for s in syms {
                e.entry(s).or_default().insert(who.clone());
            }
        }
    }
    for (dll, syms) in &all {
        let provider = if shipped.contains(dll) {
            "game"
        } else if wine.contains(dll) {
            "wine"
        } else if dll.starts_with("api-ms-") || dll.starts_with("ext-ms-") {
            "wine-apiset"
        } else {
            "MISSING"
        };
        if missing_only && provider != "MISSING" {
            continue;
        }
        println!("[{dll}] provider={provider} symbols={}", syms.len());
        for (s, who) in syms {
            println!(
                "  {s}\t<- {}",
                who.iter().cloned().collect::<Vec<_>>().join(",")
            );
        }
    }
}

fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        None | Some("check") => {
            let dir = game_dir();
            let exe = dir.join("game_scarlett_master.exe");
            verify_pe32plus_x64(&exe).unwrap_or_else(|e| die(format!("verification failed: {e}")));
            println!(
                "VIspot ready: game_dir={} exe={}",
                dir.display(),
                exe.display()
            );
        }
        Some("iat") => {
            let exe = game_dir().join("game_scarlett_master.exe");
            let data = fs::read(&exe).unwrap_or_else(|e| die(e));
            let slots = pe::iat_slots(&data).unwrap_or_else(|e| die(e));
            let want: Vec<u64> = args[1..]
                .iter()
                .map(|a| {
                    u64::from_str_radix(a.trim_start_matches("0x"), 16)
                        .unwrap_or_else(|_| die(format!("bad hex address {a}")))
                })
                .collect();
            for s in slots
                .iter()
                .filter(|s| want.is_empty() || want.contains(&s.va))
            {
                println!("{:#x}\t{}!{}", s.va, s.dll, s.sym);
            }
        }
        Some("imports") => cmd_imports(args.iter().any(|a| a == "--missing")),
        Some("precompile") => {
            let script = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../scripts/precompile.sh");
            let status = process::Command::new(script)
                .args(&args[1..])
                .status()
                .unwrap_or_else(|e| die(format!("scripts/precompile.sh: {e}")));
            process::exit(status.code().unwrap_or(1));
        }
        _ => die(USAGE),
    }
}
