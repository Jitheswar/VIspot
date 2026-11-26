//! Local differential test: decode every instruction of every `ACCC` shader
//! in the FidelityFX DLL and compare the rendering with LLVM `llvm-mc`
//! (offline oracle only). Requires the game files *and* `llvm-mc`; skipped
//! (not failed) when either is missing. Run with:
//!
//! ```text
//! cargo test -p vispot-rdna2 --test differential -- --ignored --nocapture
//! ```
//!
//! Nothing derived from game data is written to disk; the oracle receives the
//! bytes on stdin.

use std::io::Write;
use std::process::{Command, Stdio};
use vispot_rdna2::corpus;
use vispot_rdna2::isa::{Instruction, decode_all};

/// `s_nop 0x3ff` — separator between instructions so each oracle chunk maps
/// to exactly one of our instructions.
const SEP: [u8; 4] = [0xff, 0x03, 0x80, 0xbf];
const SEP_TEXT: &str = "s_nop 0x3ff";

fn llvm_mc() -> Option<String> {
    let exe = std::env::var("LLVM_MC").unwrap_or_else(|_| "llvm-mc".into());
    Command::new(&exe)
        .arg("--version")
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|_| exe)
}

fn normalize(s: &str) -> String {
    let mut out = String::new();
    let mut rest = s;
    while let Some(a) = rest.find("/*") {
        out.push_str(&rest[..a]);
        rest = rest[a..].find("*/").map_or("", |b| &rest[a + b + 2..]);
    }
    out.push_str(rest);
    let out = out.split(';').next().unwrap_or("");
    out.split_whitespace().collect::<Vec<_>>().join(" ")
}

struct Outcome {
    agree: usize,
    /// Encodings the oracle rejects but which are architecturally defined:
    /// VOP3P integer dot products with `op_sel` on a constant operand.
    unrepresentable: usize,
    mismatches: Vec<String>,
}

/// LLVM's gfx10 integer dot-product definitions have no op_sel operands, so
/// its decoder rejects encodings with op_sel != 0 even though the field is
/// architecturally defined for VOP3P (the shader compiler uses it to move a
/// 16-bit inline constant into the high half).
fn oracle_cannot_encode(i: &Instruction) -> bool {
    use vispot_rdna2::isa::Extra;
    matches!(
        i.name,
        "v_dot2_i32_i16"
            | "v_dot2_u32_u16"
            | "v_dot4_i32_i8"
            | "v_dot4_u32_u8"
            | "v_dot8_i32_i4"
            | "v_dot8_u32_u4"
    ) && matches!(i.extra, Extra::Vop3p { op_sel, .. } if op_sel != 0)
}

fn compare(exe: &str, insts: &[Instruction], code: &[u8], wave64: bool) -> Outcome {
    let mut bytes = Vec::new();
    let mut starts = Vec::new();
    for i in insts {
        starts.push(bytes.len());
        bytes.extend_from_slice(&code[i.offset as usize..i.offset as usize + i.size as usize]);
        bytes.extend_from_slice(&SEP);
    }
    let input: String = bytes
        .iter()
        .map(|b| format!("0x{b:02x} "))
        .collect::<String>()
        + "\n";
    let mut cmd = Command::new(exe);
    cmd.args(["-triple=amdgcn", "-mcpu=gfx1030", "--disassemble"]);
    if wave64 {
        cmd.arg("-mattr=+wavefrontsize64");
    }
    let mut child = cmd
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    child
        .stdin
        .take()
        .unwrap()
        .write_all(input.as_bytes())
        .unwrap();
    let out = child.wait_with_output().unwrap();
    let stdout = String::from_utf8_lossy(&out.stdout);
    let stderr = String::from_utf8_lossy(&out.stderr);

    // Oracle warnings carry the column of the rejected byte (5 chars/byte).
    let mut rejected = vec![false; insts.len()];
    for line in stderr.lines().filter(|l| l.contains("warning")) {
        let col: usize = line
            .split(':')
            .nth(2)
            .and_then(|c| c.parse().ok())
            .unwrap_or(1);
        let byte = (col - 1) / 5;
        let k = starts.partition_point(|&s| s <= byte).saturating_sub(1);
        rejected[k] = true;
    }
    let mut chunks: Vec<Vec<String>> = vec![vec![]];
    for l in stdout
        .lines()
        .map(normalize)
        .filter(|l| !l.is_empty() && !l.starts_with('.'))
    {
        if l == SEP_TEXT {
            chunks.push(vec![]);
        } else {
            chunks.last_mut().unwrap().push(l);
        }
    }
    let mut agree = 0;
    let mut unrepresentable = 0;
    let mut mismatches = Vec::new();
    for (k, i) in insts.iter().enumerate() {
        let ours = i.to_llvm();
        let theirs = chunks.get(k).cloned().unwrap_or_default();
        if !rejected[k] && theirs.len() == 1 && theirs[0] == ours {
            agree += 1;
        } else if rejected[k] && oracle_cannot_encode(i) {
            unrepresentable += 1;
        } else {
            let raw: String = code[i.offset as usize..i.offset as usize + i.size as usize]
                .iter()
                .map(|b| format!("{b:02x}"))
                .collect();
            mismatches.push(format!(
                "  +{:#06x} [{raw}]\n    ours:   {ours}\n    oracle: {}{}",
                i.offset,
                theirs.join(" || "),
                if rejected[k] { " (oracle warning)" } else { "" }
            ));
        }
    }
    Outcome {
        agree,
        unrepresentable,
        mismatches,
    }
}

#[test]
#[ignore = "local: needs game files and llvm-mc"]
fn fidelityfx_shaders_match_llvm_mc() {
    let Some(exe) = llvm_mc() else {
        eprintln!("SKIP: llvm-mc not available");
        return;
    };
    let Some(dll) = corpus::read_game_file(corpus::FIDELITYFX_DLL) else {
        eprintln!(
            "SKIP: game directory / {} not available",
            corpus::FIDELITYFX_DLL
        );
        return;
    };
    let shaders = corpus::accc_shaders(&dll).expect("parse FidelityFX containers");
    assert_eq!(shaders.len(), 29);
    let (mut total, mut agree, mut unrep) = (0, 0, 0);
    let mut report = Vec::new();
    for s in &shaders {
        let program = s.accc.program();
        let wave64 = !s.accc.hw.wave32();
        let insts =
            decode_all(program, wave64).unwrap_or_else(|e| panic!("shader {}: {e}", s.index));
        let o = compare(&exe, &insts, program, wave64);
        total += insts.len();
        agree += o.agree;
        unrep += o.unrepresentable;
        println!(
            "shader {:2} {:<44} wave{} {:5} insts  {:5} agree  {:3} oracle-unrepresentable",
            s.index,
            s.entry(),
            if wave64 { 64 } else { 32 },
            insts.len(),
            o.agree,
            o.unrepresentable
        );
        if !o.mismatches.is_empty() {
            report.push(format!(
                "shader {}:\n{}",
                s.index,
                o.mismatches
                    .iter()
                    .take(20)
                    .cloned()
                    .collect::<Vec<_>>()
                    .join("\n")
            ));
        }
    }
    println!(
        "TOTAL {total} instructions: {agree} agree with llvm-mc, {unrep} oracle-unrepresentable \
         (VOP3P integer dot with op_sel), {} disagree",
        total - agree - unrep
    );
    assert!(report.is_empty(), "disagreements:\n{}", report.join("\n"));
}
