//! Emits SPIR-V for every FidelityFX ACCC shader and validates it with
//! `spirv-val --target-env vulkan1.3`. Skipped when the game files are absent;
//! spirv-val is skipped (emission still checked) when not installed.
//! Modules are written to `CARGO_TARGET_TMPDIR` only for validation and removed.

use std::process::Command;
use vispot_rdna2::corpus;
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::frontend;

#[test]
fn fidelityfx_emits_valid_spirv() {
    let Some(dll) = corpus::read_game_file(corpus::FIDELITYFX_DLL) else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let have_val = Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    let shaders = corpus::accc_shaders(&dll).unwrap();
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
    let (mut emitted, mut valid) = (0, 0);
    let mut failures = vec![];
    for s in &shaders {
        let fe = frontend(&s.located.container).unwrap();
        match emit(&fe, EmitOptions::default()) {
            Ok(m) => {
                emitted += 1;
                if !have_val {
                    continue;
                }
                let path = tmp.join(format!("rdna2-ffx-{}.spv", s.index));
                let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
                std::fs::write(&path, bytes).unwrap();
                let out = Command::new("spirv-val")
                    .args(["--target-env", "vulkan1.3"])
                    .arg(&path)
                    .output()
                    .unwrap();
                let _ = std::fs::remove_file(&path);
                if out.status.success() {
                    valid += 1;
                } else {
                    let msg = String::from_utf8_lossy(&out.stderr);
                    failures.push(format!(
                        "shader {}: {}",
                        s.index,
                        msg.lines().take(4).collect::<Vec<_>>().join(" | ")
                    ));
                }
            }
            Err(e) => failures.push(format!("shader {} ({}): {e}", s.index, s.entry())),
        }
    }
    println!("emitted {emitted}/{}  spirv-val ok {valid}", shaders.len());
    assert!(failures.is_empty(), "{}", failures.join("\n"));
}
