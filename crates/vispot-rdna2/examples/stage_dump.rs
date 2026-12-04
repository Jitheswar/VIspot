//! Local RE aid: disassembles a title graphics stage container (as dumped by
//! d3d12_xs `VISPOT_PSO_DUMP` into `.cache/pso-dump/`) and writes its hybrid
//! SPIR-V next to it (`<input>.spv`). Small samples only; never commit output.
//!
//! `cargo run --release -p vispot-rdna2 --example stage_dump -- [--no-spv] <stage.bin> [vs.bin]`

use vispot_rdna2::dxbc::Container;
use vispot_rdna2::spirv::EmitOptions;
use vispot_rdna2::translator::{GraphicsProgram, graphics_frontend, translate_graphics_hybrid};

fn main() {
    let mut args = std::env::args().skip(1).peekable();
    let report_only = args.peek().is_some_and(|arg| arg == "--no-spv");
    if report_only {
        args.next();
    }
    let path = args.next().expect("expected a graphics stage path");
    let blob = std::fs::read(&path).expect("read stage");
    let vs = args.next().map(|p| std::fs::read(p).expect("read vs"));
    let c = Container::parse(&blob).expect("container");
    let p = GraphicsProgram::from_container(&c).expect("program");
    println!(
        "stage {:?} wave32 {} user_sgprs {} mesh {:?}",
        p.interface.stage, p.interface.wave32, p.user_sgprs, p.interface.mesh
    );
    let fe = graphics_frontend(&p).expect("frontend");
    for r in &fe.accc.bindings.records {
        println!("record {:?}", r);
    }
    for f in &fe.resources.fetches {
        println!("fetch {:?}", f);
    }
    for u in &fe.resources.uses {
        println!("use {:?}", u);
    }
    for (k, b) in &fe.resources.root_bounds {
        println!("root_bound inst {k} {b:?}");
    }
    for (k, b) in fe.cfg.blocks.iter().enumerate() {
        println!(
            "-- block {k} [{:#x}, {:#x}) succs {:?} cond {:?}{}",
            b.start,
            b.end,
            b.succs,
            b.cond,
            if b.exits { " exit" } else { "" }
        );
        for i in &fe.insts[b.first..=b.last] {
            println!("  {:5x}: {}", i.offset, i.to_llvm());
        }
    }
    let mut f = 0xcbf2_9ce4_8422_2325u64;
    for &b in &blob {
        f = (f ^ b as u64).wrapping_mul(0x0100_0000_01b3);
    }
    println!("blob fnv1a64 {f:016x}");
    if report_only {
        return;
    }
    match translate_graphics_hybrid(&blob, vs.as_deref(), EmitOptions::default()) {
        Ok((t, _)) => {
            let out = format!("{path}.spv");
            let bytes: Vec<u8> = t
                .emitted
                .words
                .iter()
                .flat_map(|w| w.to_le_bytes())
                .collect();
            std::fs::write(&out, bytes).expect("write spv");
            println!("wrote {out} ({} words)", t.emitted.words.len());
        }
        Err(e) => println!("translate failed: {e}"),
    }
}
