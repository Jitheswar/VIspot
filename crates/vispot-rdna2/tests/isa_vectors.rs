//! Synthetic decoder test vectors (committed; no game data).
//!
//! `tests/vectors/gfx1030_{w32,w64}.txt` hold `hex | expected text` pairs
//! generated offline by `tests/vectors/gen_vectors.py` (hand-written assembly
//! plus one canonical encoding per opcode in the crate tables, disassembled
//! once by `llvm-mc` as an oracle). These tests need no external tools.

use vispot_rdna2::isa::{Decoder, Encoding};

struct Vector {
    bytes: Vec<u8>,
    expected: Option<String>,
}

fn load(name: &str) -> Vec<Vector> {
    let path = format!("{}/tests/vectors/{name}", env!("CARGO_MANIFEST_DIR"));
    std::fs::read_to_string(&path)
        .unwrap_or_else(|e| panic!("{path}: {e}"))
        .lines()
        .filter(|l| !l.starts_with('#') && !l.trim().is_empty())
        .map(|l| {
            let (hex, text) = l.split_once(" | ").expect("vector line");
            let bytes = (0..hex.len())
                .step_by(2)
                .map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap())
                .collect();
            Vector {
                bytes,
                expected: (text != "<invalid>").then(|| text.to_string()),
            }
        })
        .collect()
}

fn run(name: &str, wave64: bool) {
    let vectors = load(name);
    let dec = Decoder { wave64 };
    let mut failures = Vec::new();
    let mut checked = 0;
    let mut encodings = std::collections::BTreeSet::new();
    for v in &vectors {
        let Some(expected) = &v.expected else {
            continue;
        };
        checked += 1;
        match dec.decode(&v.bytes, 0) {
            Ok(i) => {
                encodings.insert(i.enc);
                let got = i.to_llvm();
                let expected = &strip_comments(expected);
                if i.size as usize != v.bytes.len() || got != *expected {
                    failures.push(format!(
                        "{}: size {} want {}\n   got:  {got}\n   want: {expected}",
                        hex(&v.bytes),
                        i.size,
                        v.bytes.len()
                    ));
                }
            }
            Err(e) => failures.push(format!(
                "{}: decode error {e}\n   want: {expected}",
                hex(&v.bytes)
            )),
        }
    }
    assert!(checked > 1000, "too few vectors in {name}: {checked}");
    for e in [
        Encoding::Sop1,
        Encoding::Sop2,
        Encoding::Sopk,
        Encoding::Sopc,
        Encoding::Sopp,
        Encoding::Smem,
        Encoding::Vop1,
        Encoding::Vop2,
        Encoding::Vopc,
        Encoding::Vop3,
        Encoding::Vop3p,
        Encoding::Vintrp,
        Encoding::Ds,
        Encoding::Mubuf,
        Encoding::Mtbuf,
        Encoding::Mimg,
        Encoding::Flat,
        Encoding::Exp,
    ] {
        assert!(encodings.contains(&e), "{name}: no vector exercised {e:?}");
    }
    if !failures.is_empty() {
        panic!(
            "{name}: {}/{checked} vectors differ:\n{}",
            failures.len(),
            failures.join("\n")
        );
    }
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

#[test]
fn gfx1030_wave32_vectors() {
    run("gfx1030_w32.txt", false);
}

#[test]
fn gfx1030_wave64_vectors() {
    run("gfx1030_w64.txt", true);
}

/// Opcodes the oracle rejects must not decode to a *known opcode* in our
/// tables unless the rejection is operand-related. This lists them for review
/// (non-fatal) so table typos show up in test output.
#[test]
fn oracle_rejected_vectors_report() {
    let dec = Decoder { wave64: false };
    let accepted: Vec<String> = load("gfx1030_w32.txt")
        .iter()
        .filter(|v| v.expected.is_none())
        .filter_map(|v| {
            dec.decode(&v.bytes, 0)
                .ok()
                .map(|i| format!("{} {}", hex(&v.bytes), i.to_llvm()))
        })
        .collect();
    println!(
        "{} oracle-rejected vectors decode here:\n{}",
        accepted.len(),
        accepted.join("\n")
    );
}

/// Drops `/* ... */` oracle annotations (e.g. "Invalid register" notes on
/// canonical encodings that put VGPRs where SGPRs are required).
fn strip_comments(s: &str) -> String {
    let mut out = String::new();
    let mut rest = s;
    while let Some(a) = rest.find("/*") {
        out.push_str(&rest[..a]);
        rest = rest[a..].find("*/").map_or("", |b| &rest[a + b + 2..]);
    }
    out.push_str(rest);
    out
}
