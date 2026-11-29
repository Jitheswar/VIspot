//! Local RE aid: prints the block graph, loops and barriers of one FidelityFX
//! compute shader (read-only, in memory). Writes only the optional SPIR-V output path.
//!
//! `cargo run --release -p vispot-rdna2 --example ffx_cfg -- <index>`
use vispot_rdna2::corpus;

fn main() {
    let idx: usize = std::env::args()
        .nth(1)
        .and_then(|s| s.parse().ok())
        .unwrap_or(0);
    let Some(dll) = corpus::read_game_file(corpus::FIDELITYFX_DLL) else {
        println!("SKIP: game files not available");
        return;
    };
    let shaders = corpus::accc_shaders(&dll).unwrap();
    let s = &shaders[idx];
    let fe = vispot_rdna2::translator::frontend(&s.located.container).unwrap();
    let ipdom = fe.cfg.post_dominators();
    for l in fe.cfg.natural_loops() {
        println!(
            "loop header {} latch {} body {:?}",
            l.header, l.latch, l.body
        );
    }
    for (k, b) in fe.cfg.blocks.iter().enumerate() {
        let bars: Vec<String> = fe.insts[b.first..=b.last]
            .iter()
            .filter(|i| i.name == "s_barrier")
            .map(|i| format!("{:#x}", i.offset))
            .collect();
        println!(
            "block {k} [{:#x},{:#x}) succs {:?} ipdom {} barriers {:?}",
            b.start, b.end, b.succs, ipdom[k], bars
        );
    }
    if let Ok(b) = std::env::var("BLOCK") {
        let b = &fe.cfg.blocks[b.parse::<usize>().unwrap()];
        for i in &fe.insts[b.first..=b.last] {
            println!("  {:5x}: {}", i.offset, i.to_llvm());
        }
    }
    if let Some(out) = std::env::args().nth(2) {
        let m = vispot_rdna2::spirv::emit(&fe, Default::default()).unwrap();
        let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
        std::fs::write(out, bytes).unwrap();
    }
}
