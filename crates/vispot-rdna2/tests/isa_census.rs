//! Acceptance census: which decoded gfx10.3 instructions the SPIR-V emitter
//! and the CPU interpreter accept.
//!
//! Every opcode in the decoder tables (plus every VOPC compare) is taken from
//! the committed synthetic vectors (`tests/vectors/gfx1030_w*.txt`, first
//! oracle-valid encoding per mnemonic). Each one is placed alone in a
//! compute program ending in `s_endpgm` and fed to `spirv::emit` and to
//! `interp::run`. The census classifies it as accepted or rejected by each
//! side, and the test fails on any *asymmetry*: an instruction the emitter
//! translates but the interpreter rejects as unsupported (or the reverse)
//! cannot be checked three ways, so it is a coverage hole. Known,
//! documented asymmetries are listed in `ASYMMETRIC_OK`.
//!
//! `VISPOT_CENSUS_OUT=<file>` writes the full table (one line per mnemonic).
//! No external tools or game data are needed.

use std::collections::BTreeMap;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp::{self, Dispatch, Images, InterpError, Memory};
use vispot_rdna2::isa::{Decoder, Encoding, Instruction};
use vispot_rdna2::spirv::{EmitError, EmitOptions, emit};

#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord)]
pub enum Verdict {
    Accepted,
    /// Rejected by the side under test, with the reason.
    Rejected(String),
    /// The front end (CFG / resources) refused the one-instruction program,
    /// so neither side was asked (branches, PC writes, unresolved V#s).
    Frontend(String),
    /// Panicked instead of returning an error (always a bug).
    Panic,
}

fn vectors(wave64: bool) -> Vec<(String, Vec<u8>)> {
    let name = if wave64 {
        "gfx1030_w64.txt"
    } else {
        "gfx1030_w32.txt"
    };
    let path = format!("{}/tests/vectors/{name}", env!("CARGO_MANIFEST_DIR"));
    std::fs::read_to_string(&path)
        .unwrap()
        .lines()
        .filter(|l| !l.starts_with('#') && !l.trim().is_empty())
        .filter_map(|l| {
            let (hex, text) = l.split_once(" | ")?;
            if text == "<invalid>" {
                return None;
            }
            let bytes = (0..hex.len())
                .step_by(2)
                .map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap())
                .collect();
            Some((text.to_string(), bytes))
        })
        .collect()
}

const S_ENDPGM: [u8; 4] = [0x00, 0x00, 0x81, 0xbf];

fn program(inst: &[u8]) -> Vec<u8> {
    let mut v = inst.to_vec();
    v.extend_from_slice(&S_ENDPGM);
    v
}

fn short(s: &str) -> String {
    // Strip the instruction text and offsets so reasons group by cause.
    let s = s.split(": ").next().unwrap_or(s);
    s.chars().take(60).collect()
}

/// Classifies one instruction on both sides.
fn classify(code: &[u8], wave64: bool) -> (Verdict, Verdict) {
    let ws = if wave64 { 64 } else { 32 };
    let cp = ComputeProgram {
        record: 0,
        code,
        wave32: !wave64,
        user_sgprs: 16,
        rsrc2: 16 << 1 | 64 << 15,
        threads: [ws, 1, 1],
        bindings: vec![],
    };
    let fe = match vispot_rdna2::translator::title_compute_frontend(&cp) {
        Ok(fe) => fe,
        Err(e) => {
            let r = Verdict::Frontend(short(&e.to_string()));
            return (r.clone(), r);
        }
    };
    let em = match std::panic::catch_unwind(|| emit(&fe, EmitOptions::default())) {
        Ok(Ok(_)) => Verdict::Accepted,
        Ok(Err(EmitError::Unsupported { what, .. })) => Verdict::Rejected(short(&what)),
        Ok(Err(e)) => Verdict::Rejected(short(&e.to_string())),
        Err(_) => Verdict::Panic,
    };
    let mut mem = Memory::default();
    // Generous zeroed memory at the addresses the canonical operands (small
    // SGPR/VGPR values) can reach.
    mem.regions.push((0, vec![0; 1 << 20]));
    mem.regions.push((0x7f_0000_0000, vec![0; 4096]));
    let d = Dispatch {
        user_sgprs: [0; 16],
        root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
        table_window: 0x7f_0000_0000,
        table_bytes: 0,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: vec![],
        groups: [1, 1, 1],
        budget: 10_000,
        ftz32: true,
    };
    let ip = match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        interp::run(&fe, &mut mem, &mut Images::default(), &d)
    })) {
        Ok(Ok(_)) => Verdict::Accepted,
        Ok(Err(InterpError::Unsupported { what, .. })) => Verdict::Rejected(short(&what)),
        // Faults, missing images, budget: the instruction itself was executed.
        Ok(Err(_)) => Verdict::Accepted,
        Err(_) => Verdict::Panic,
    };
    (em, ip)
}

pub struct Row {
    pub name: &'static str,
    pub enc: Encoding,
    pub emit: Verdict,
    pub interp: Verdict,
}

fn census(wave64: bool) -> Vec<Row> {
    let dec = Decoder { wave64 };
    // All oracle-valid encodings per mnemonic, in file order.
    let mut by_name: BTreeMap<&'static str, (Encoding, Vec<Vec<u8>>)> = BTreeMap::new();
    for (_, bytes) in vectors(wave64) {
        let Ok(i): Result<Instruction, _> = dec.decode(&bytes, 0) else {
            continue;
        };
        if i.size as usize != bytes.len() {
            continue;
        }
        by_name
            .entry(i.name)
            .or_insert((i.enc, vec![]))
            .1
            .push(bytes);
    }
    // DS opcodes the vector generator does not cover: a canonical encoding
    // (addr v1, data0 v2, data1 v3, vdst v[4:7], offset 4) built here.
    for &(op, _) in vispot_rdna2::isa::opcodes::DS {
        let w0 = 0xd800_0000u32 | (op as u32) << 18 | 4;
        let w1 = 4u32 << 24 | 3 << 16 | 2 << 8 | 1;
        let bytes: Vec<u8> = [w0, w1].iter().flat_map(|w| w.to_le_bytes()).collect();
        if let Ok(i) = dec.decode(&bytes, 0) {
            by_name.entry(i.name).or_insert((i.enc, vec![bytes]));
        }
    }
    // Per mnemonic, the first variant both sides accept, else the first one
    // either side accepts, else the first: operand forms (LDS_DIRECT, odd
    // registers) do not hide opcode support.
    let mut rows: Vec<Row> = by_name
        .into_iter()
        .map(|(name, (enc, variants))| {
            let all: Vec<(Verdict, Verdict)> = variants
                .iter()
                .map(|b| classify(&program(b), wave64))
                .collect();
            let ok = |v: &Verdict| *v == Verdict::Accepted;
            let pick = all
                .iter()
                .position(|(e, i)| ok(e) && ok(i))
                .or_else(|| all.iter().position(|(e, i)| ok(e) || ok(i)))
                .unwrap_or(0);
            let (emit, interp) = all[pick].clone();
            Row {
                name,
                enc,
                emit,
                interp,
            }
        })
        .collect();
    rows.sort_by(|a, b| (format!("{:?}", a.enc), a.name).cmp(&(format!("{:?}", b.enc), b.name)));
    rows
}

/// Instructions whose emitter/interpreter acceptance differs on purpose.
/// The interpreter models 2D images resolved from a descriptor table only;
/// the emitter's other dimensions and run-time T#s are checked on the GPU by
/// `tests/gpu.rs` and `tests/gpu_graphics.rs`.
const ASYMMETRIC_OK: &[(&str, &str)] = &[
    (
        "image_get_resinfo",
        "interpreter: table-resolved 2D images only",
    ),
    ("image_load", "interpreter: table-resolved 2D images only"),
    (
        "image_load_mip",
        "interpreter: table-resolved 2D images only",
    ),
    ("image_store", "interpreter: table-resolved 2D images only"),
    (
        "image_store_mip",
        "interpreter: table-resolved 2D images only",
    ),
    (
        "image_atomic_add",
        "interpreter: table-resolved 2D images only",
    ),
    (
        "image_atomic_cmpswap",
        "interpreter: table-resolved 2D images only",
    ),
];

#[test]
fn emitter_and_interpreter_accept_the_same_instructions() {
    let mut problems = vec![];
    let mut out = String::new();
    for wave64 in [false, true] {
        let rows = census(wave64);
        let count = |f: &dyn Fn(&Row) -> bool| rows.iter().filter(|r| f(r)).count();
        let both = count(&|r| r.emit == Verdict::Accepted && r.interp == Verdict::Accepted);
        let fe = count(&|r| matches!(r.emit, Verdict::Frontend(_)));
        eprintln!(
            "wave{}: {} mnemonics, {both} accepted by both, {fe} refused by the front end",
            if wave64 { 64 } else { 32 },
            rows.len()
        );
        for r in &rows {
            if wave64 {
                out.push_str(&format!(
                    "{:?}\t{}\temit={:?}\tinterp={:?}\n",
                    r.enc, r.name, r.emit, r.interp
                ));
            }
            let em = r.emit == Verdict::Accepted;
            let ip = r.interp == Verdict::Accepted;
            if em != ip
                && !matches!(r.emit, Verdict::Frontend(_))
                && !ASYMMETRIC_OK.iter().any(|(n, _)| *n == r.name)
            {
                problems.push(format!(
                    "wave{}: {} emit={:?} interp={:?}",
                    if wave64 { 64 } else { 32 },
                    r.name,
                    r.emit,
                    r.interp
                ));
            }
        }
    }
    // Table mnemonics without an oracle-valid synthetic vector are not
    // censused here (listed so the gap is visible).
    let censused: std::collections::HashSet<&str> = census(true).iter().map(|r| r.name).collect();
    let mut table: Vec<String> = vispot_rdna2::isa::opcodes::all_static()
        .iter()
        .map(|e| e.2.to_string())
        .chain((0..256).filter_map(vispot_rdna2::isa::opcodes::vopc_name))
        .collect();
    table.sort();
    table.dedup();
    // FLAT tables hold bare names (`load_dword`); decoded names carry the
    // flat_/global_/scratch_ segment prefix.
    let missing: Vec<&String> = table
        .iter()
        .filter(|n| {
            !["", "flat_", "global_", "scratch_"]
                .iter()
                .any(|p| censused.contains(format!("{p}{n}").as_str()))
        })
        .collect();
    eprintln!(
        "{} table mnemonics without a synthetic vector (not censused)",
        missing.len()
    );
    for n in &missing {
        out.push_str(&format!("-\t{n}\tnot censused (no oracle-valid vector)\n"));
    }
    if let Ok(p) = std::env::var("VISPOT_CENSUS_OUT") {
        std::fs::write(p, &out).unwrap();
    }
    assert!(
        problems.is_empty(),
        "{} asymmetries:\n{}",
        problems.len(),
        problems.join("\n")
    );
}
