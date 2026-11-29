//! Title mesh-program audit (`shaders.rpf`, read-only, in memory): groups the
//! NGG mesh containers by program code and reports, per distinct program,
//! the launch shape, how the emitter places each `s_barrier` (phase /
//! dropped / residual), LDS use, early exits and the translation result.
//! Prints counts and offsets only; nothing is written.
//!
//! `cargo run --release -p vispot-rdna2 --example mesh_audit [-- -v]`

use std::collections::BTreeMap;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::spirv::{EmitOptions, emit, mesh_barrier_plan};
use vispot_rdna2::title;
use vispot_rdna2::translator::{GraphicsProgram, graphics_frontend};

#[derive(Default)]
struct Prog {
    containers: usize,
    shape: String,
    barriers: (usize, usize, usize),
    residual: Vec<u32>,
    ds: usize,
    ds_ops: String,
    endpgm: usize,
    loops: usize,
    over_lanes: bool,
    result: String,
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let verbose = args.iter().any(|a| a == "-v");
    // `--dump <hash>`: disassembly (with blocks) of that program.
    let dump = args
        .iter()
        .position(|a| a == "--dump")
        .and_then(|k| args.get(k + 1))
        .and_then(|h| u64::from_str_radix(h, 16).ok());
    let Some(file) = title::read_archive() else {
        eprintln!("game files not available");
        return;
    };
    let mut progs: BTreeMap<u64, Prog> = BTreeMap::new();
    let mut total = 0;
    for rec in title::scan(&file) {
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        if title::shader_kind(&c) != Some(13) {
            continue;
        }
        total += 1;
        let p = match GraphicsProgram::from_container(&c) {
            Ok(p) => p,
            Err(e) => {
                *progs.entry(0).or_default() = Prog {
                    result: format!("program: {e}"),
                    ..Default::default()
                };
                continue;
            }
        };
        let mut h = 0xcbf2_9ce4_8422_2325u64;
        for &b in &p.code {
            h = (h ^ b as u64).wrapping_mul(0x0100_0000_01b3);
        }
        let e = progs.entry(h).or_default();
        e.containers += 1;
        if e.containers > 1 {
            continue;
        }
        let m = p.interface.mesh.unwrap();
        e.shape = format!(
            "{} lanes w{} {}v/{}p lds {}",
            m.lanes,
            if p.interface.wave32 { 32 } else { 64 },
            m.max_vertices,
            m.max_primitives,
            m.lds_bytes
        );
        e.over_lanes = m.max_vertices > m.lanes || m.max_primitives > m.lanes;
        let fe = match graphics_frontend(&p) {
            Ok(fe) => fe,
            Err(err) => {
                e.result = format!("frontend: {err}");
                continue;
            }
        };
        if dump == Some(h) {
            for (k, b) in fe.cfg.blocks.iter().enumerate() {
                println!("-- block {k} succs {:?} cond {:?}", b.succs, b.cond);
                for i in &fe.insts[b.first..=b.last] {
                    println!("  {:5x}: {}", i.offset, i.to_llvm());
                }
            }
        }
        let ops: std::collections::BTreeSet<&str> = fe
            .insts
            .iter()
            .filter(|i| i.name.starts_with("ds_"))
            .map(|i| i.name)
            .collect();
        e.ds_ops = ops.into_iter().collect::<Vec<_>>().join(",");
        let plan = mesh_barrier_plan(&fe);
        e.barriers = (plan.phase.len(), plan.dropped.len(), plan.residual.len());
        e.residual = plan.residual;
        e.ds = fe
            .insts
            .iter()
            .filter(|i| i.name.starts_with("ds_"))
            .count();
        e.endpgm = fe
            .insts
            .iter()
            .filter(|i| i.name.starts_with("s_endpgm"))
            .count();
        e.loops = fe.cfg.natural_loops().len();
        e.result = match emit(&fe, EmitOptions::default()) {
            Ok(_) => "ok".into(),
            Err(err) => {
                // "unsupported at +0x..: <what>: <mnemonic> ..." -> "<what>: <mnemonic>"
                let m = err.to_string();
                let parts: Vec<&str> = m.split(": ").collect();
                let mn = parts.get(2).and_then(|x| x.split_whitespace().next());
                format!("{}: {}", parts.get(1).unwrap_or(&""), mn.unwrap_or(""))
            }
        };
    }
    let mut res: BTreeMap<String, (usize, usize)> = BTreeMap::new();
    let mut residual = 0;
    for (h, p) in &progs {
        let r = res.entry(p.result.clone()).or_default();
        r.0 += 1;
        r.1 += p.containers;
        if p.barriers.2 > 0 {
            residual += 1;
        }
        if verbose || p.barriers.2 > 0 || p.over_lanes {
            println!(
                "{h:016x} x{:<4} {:<30} barriers phase {} dropped {} residual {} {:x?} ds {} [{}] endpgm {} loops {}{} -> {}",
                p.containers,
                p.shape,
                p.barriers.0,
                p.barriers.1,
                p.barriers.2,
                p.residual,
                p.ds,
                p.ds_ops,
                p.endpgm,
                p.loops,
                if p.over_lanes { " MAX>LANES" } else { "" },
                p.result
            );
        }
    }
    println!(
        "{total} mesh containers, {} distinct programs, {residual} with residual barriers",
        progs.len()
    );
    for (k, (n, c)) in &res {
        println!("  {n:5} programs ({c} containers): {k}");
    }
}
