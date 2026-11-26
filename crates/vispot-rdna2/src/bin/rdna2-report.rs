//! `rdna2-report`: summarises the local FidelityFX ACCC corpus (read-only,
//! in memory). Prints counts and structural facts only — never shader bytes
//! or disassembly.
//!
//! Usage: `cargo run -p vispot-rdna2 --bin rdna2-report [-- --per-shader]`

use std::collections::{BTreeMap, BTreeSet};
use vispot_rdna2::accc::BindingClass;
use vispot_rdna2::cfg::exec_summary;
use vispot_rdna2::corpus;
use vispot_rdna2::ir::{lane_class, liveness, ssa_plan};
use vispot_rdna2::resources::Origin;
use vispot_rdna2::translator::frontend;

fn main() {
    let per_shader = std::env::args().any(|a| a == "--per-shader");
    // `--unresolved` lists unresolved descriptor uses with the last writers of
    // their SGPRs (local debugging aid; prints to the terminal only).
    let unresolved = std::env::args().any(|a| a == "--unresolved");
    let Some(dll) = corpus::read_game_file(corpus::FIDELITYFX_DLL) else {
        eprintln!(
            "game directory or {} not available (set VISPOT_GAME_DIR / .vispot.local)",
            corpus::FIDELITYFX_DLL
        );
        std::process::exit(2);
    };
    let shaders = corpus::accc_shaders(&dll).expect("parse containers");
    let mut hist: BTreeMap<&'static str, usize> = BTreeMap::new();
    let mut enc_hist: BTreeMap<String, usize> = BTreeMap::new();
    let mut lane_hist: BTreeMap<String, usize> = BTreeMap::new();
    let mut patterns: BTreeMap<String, usize> = BTreeMap::new();
    let (mut total, mut uses, mut resolved, mut modified, mut blocks, mut loops, mut sels) =
        (0, 0, 0, 0, 0, 0, 0);
    let mut problems = BTreeSet::new();
    let mut phi_total: BTreeMap<String, usize> = BTreeMap::new();
    let mut exec_total: BTreeMap<String, usize> = BTreeMap::new();
    let mut skips = 0;
    println!(
        "{} ACCC shaders in {}",
        shaders.len(),
        corpus::FIDELITYFX_DLL
    );
    for s in &shaders {
        let fe = frontend(&s.located.container).expect("front end");
        let wave64 = !fe.accc.hw.wave32();
        total += fe.insts.len();
        for i in &fe.insts {
            *hist.entry(i.name).or_default() += 1;
            *enc_hist.entry(format!("{:?}", i.enc)).or_default() += 1;
            *lane_hist.entry(format!("{:?}", lane_class(i))).or_default() += 1;
        }
        let live = liveness(&fe.cfg, &fe.insts, wave64);
        let plan = ssa_plan(&fe.cfg, &live);
        for (c, n) in plan.count_by_class() {
            *phi_total.entry(format!("{c:?}")).or_default() += n;
        }
        let ex = exec_summary(&fe.insts);
        for (k, v) in ex.counts {
            *exec_total.entry(k).or_default() += v;
        }
        skips += ex.skip_branches;
        blocks += fe.cfg.blocks.len();
        loops += fe.structure.loops.len();
        sels += fe.structure.selections.len();
        problems.extend(fe.structure.problems.iter().cloned());
        uses += fe.resources.uses.len();
        resolved += fe.resources.resolved();
        modified += fe.resources.uses.iter().filter(|u| u.modified).count();
        for u in &fe.resources.uses {
            let origin = match &u.origin {
                Origin::Table { .. } => "table".to_string(),
                Origin::DynamicTable { .. } => "dynamic-table".into(),
                Origin::RootVa { .. } => "root-va".into(),
                Origin::Immediate(_) => "immediate".into(),
                Origin::Unknown => "unknown".into(),
            };
            let class = u
                .binding
                .map_or("unresolved".to_string(), |b| match b.class() {
                    BindingClass::SrvInTable => format!("SRV dim{}", b.dimension),
                    BindingClass::UavInTable => format!("UAV dim{}", b.dimension),
                    BindingClass::RootCbv => "CBV".into(),
                    BindingClass::StaticSampler => "static-sampler".into(),
                    BindingClass::Unknown => "?".into(),
                });
            let key = format!(
                "{:<12} {:<9} {:<14} {:<16}{}",
                format!("{:?}", u.access),
                format!("{:?}", u.role),
                origin,
                class,
                if u.modified { " (patched)" } else { "" }
            );
            *patterns.entry(key).or_default() += 1;
        }
        if unresolved
            && let Some(u) = fe
                .resources
                .uses
                .iter()
                .find(|u| u.binding.is_none() && !matches!(u.origin, Origin::Immediate(_)))
        {
            {
                println!(
                    "#{} +{:#x} {} {:?} {:?}",
                    s.index,
                    u.offset,
                    fe.insts[u.inst].to_llvm(),
                    u.role,
                    u.origin
                );
                for i in fe.insts[..u.inst].iter().rev().take(40) {
                    if i.enc != vispot_rdna2::isa::Encoding::Vop2
                        && i.enc != vispot_rdna2::isa::Encoding::Vop3p
                    {
                        println!("      +{:#x} {}", i.offset, i.to_llvm());
                    }
                }
            }
        }
        if per_shader {
            let hw = &fe.accc.hw;
            let binds: Vec<String> = fe
                .accc
                .bindings
                .hw()
                .map(|b| {
                    format!(
                        "{:?}:r{}@s{}+{:#x}",
                        b.class(),
                        b.register,
                        b.user_sgpr,
                        b.table_byte_offset()
                    )
                })
                .collect();
            println!(
                "#{:<2} {:<40} wave{} tg={:?} vgpr={} usgpr={} lds={}B insts={} blocks={} loops={} sel={} uses={} resolved={} phis={:?}\n     bindings: {}",
                s.index,
                s.entry(),
                hw.wave_size(),
                hw.threads,
                hw.rsrc1.vgpr_count(hw.wave32()),
                hw.rsrc2.user_sgpr,
                hw.rsrc2.lds_bytes(),
                fe.insts.len(),
                fe.cfg.blocks.len(),
                fe.structure.loops.len(),
                fe.structure.selections.len(),
                fe.resources.uses.len(),
                fe.resources.resolved(),
                plan.count_by_class(),
                binds.join(" ")
            );
        }
    }
    println!(
        "\ninstructions: {total}  basic blocks: {blocks}  loops: {loops}  selections: {sels}  exec-skip branches: {skips}"
    );
    println!("structuring problems: {:?}", problems);
    println!("EXEC events: {exec_total:?}");
    println!("SSA phis by class: {phi_total:?}");
    println!(
        "descriptor uses: {uses}  resolved to bindings: {resolved}  patched descriptors: {modified}"
    );
    println!("\nencodings: {enc_hist:?}");
    println!("lane classes: {lane_hist:?}");
    println!("\nresource-access patterns (count):");
    for (k, v) in &patterns {
        println!("  {v:6}  {k}");
    }
    let mut ops: Vec<_> = hist.into_iter().collect();
    ops.sort_by(|a, b| b.1.cmp(&a.1).then(a.0.cmp(b.0)));
    println!("\nopcode histogram ({} distinct):", ops.len());
    for (n, c) in &ops {
        println!("  {c:6}  {n}");
    }
}
