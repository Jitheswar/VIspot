//! Local RE aid: disassembles a native compute PSO dumped by d3d12_xs
//! `VISPOT_PSO_DUMP=<id>` (`.cache/pso-dump/<id>-cs-{hw,id,code,bind}.bin`),
//! prints its block graph and writes the translated SPIR-V next to it
//! (`<prefix>.spv`). Small samples only; never commit output.
//!
//! `cargo run --release -p vispot-rdna2 --example cs_dump -- .cache/pso-dump/<id>-cs`

use vispot_rdna2::accc::Accc;
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::frontend_from_accc;

fn main() {
    let prefix = std::env::args()
        .nth(1)
        .expect("usage: cs_dump <dump prefix>");
    let rd = |p: &str| std::fs::read(format!("{prefix}-{p}.bin")).expect("read part");
    let (hw, id, code, bind) = (rd("hw"), rd("id"), rd("code"), rd("bind"));
    let accc = Accc::from_parts(&hw, &id, &code, &bind).expect("parts");
    println!(
        "wave32 {} local {:?} lds {}",
        accc.hw.wave32(),
        accc.hw.threads,
        accc.hw.rsrc2.lds_bytes()
    );
    let fe = frontend_from_accc(accc).expect("frontend");
    for f in &fe.resources.fetches {
        println!("fetch {f:?}");
    }
    for u in &fe.resources.uses {
        println!("use {u:?}");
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
    match emit(&fe, EmitOptions::default()) {
        Ok(m) => {
            let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
            std::fs::write(format!("{prefix}.spv"), bytes).expect("write spv");
            println!("wrote {prefix}.spv ({} words)", m.words.len());
        }
        Err(e) => println!("emit failed: {e}"),
    }
}
