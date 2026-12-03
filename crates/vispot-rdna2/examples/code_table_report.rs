//! Local measurement aid: for d3d12_xs compute corpus records (`.cjob`,
//! native 4-part only), prints the code image size the emitter embeds as a
//! per-invocation table when the program has `s_getpc_b64`, the number of
//! `s_getpc_b64` / `s_setpc_b64`, and the device accesses classified as
//! code-image reads (story-loading 12.24). Never commit output.
//!
//! `cargo run --release -p vispot-rdna2 --example code_table_report -- <cjob>...`

use std::path::Path;
use vispot_rdna2::accc::Accc;
use vispot_rdna2::access::{BoundReason, BoundStatus, unbounded_accesses};
use vispot_rdna2::translator::frontend_from_accc;

fn main() {
    for f in std::env::args().skip(1) {
        let key = Path::new(&f)
            .file_stem()
            .map(|s| s.to_string_lossy().into_owned())
            .unwrap_or_default();
        let Ok(buf) = std::fs::read(&f) else { continue };
        let rd = |o: usize| u32::from_le_bytes(buf[o..o + 4].try_into().unwrap()) as usize;
        if buf.len() < 28 || rd(0) != 0x4a435356 || rd(4) != 1 || rd(8) != 1 {
            println!("{key} skipped (not a native 4-part cjob)");
            continue;
        }
        let (hw, id, code) = (rd(12), rd(16), rd(20));
        let p = &buf[28..];
        let Ok(accc) = Accc::from_parts(
            &p[..hw],
            &p[hw..hw + id],
            &p[hw + id..hw + id + code],
            &p[hw + id + code..],
        ) else {
            println!("{key} parts rejected");
            continue;
        };
        let Ok(fe) = frontend_from_accc(accc) else {
            println!("{key} frontend failed");
            continue;
        };
        let getpc = fe.insts.iter().filter(|i| i.name == "s_getpc_b64").count();
        let ends = fe
            .insts
            .iter()
            .map(|i| fe.accc.program_start as usize + i.offset as usize)
            .max()
            .unwrap_or(0);
        let pcs: Vec<String> = fe
            .insts
            .iter()
            .enumerate()
            .filter(|(_, i)| i.name == "s_getpc_b64")
            .map(|(k, i)| {
                let next: Vec<String> = fe.insts[k + 1..(k + 12).min(fe.insts.len())]
                    .iter()
                    .map(|n| format!("{} {:?} <- {:?}", n.name, n.dst, n.src))
                    .collect();
                format!(
                    "@{:#x} -> {}",
                    fe.accc.program_start as usize + i.offset as usize + 4,
                    next.join("; ")
                )
            })
            .collect();
        if std::env::var_os("CODE_TABLE_SITES").is_some() {
            println!(
                "{key} program_start {:#x}, last instruction at {ends:#x}",
                fe.accc.program_start
            );
            for l in pcs {
                println!("  {l}");
            }
        }
        let setpc = fe.insts.iter().filter(|i| i.name == "s_setpc_b64").count();
        let rep = unbounded_accesses(&fe);
        let code_reads: Vec<_> = rep
            .accesses
            .iter()
            .filter(|a| matches!(a.status, BoundStatus::Bounded(BoundReason::CodeImage)))
            .collect();
        let floor = vispot_rdna2::spirv::code_table_floor(&fe);
        let embedded = if getpc > 0 {
            fe.accc.code_section.len() as u64 - floor
        } else {
            0
        };
        println!(
            "{key} code image {} B, embedded {embedded} B, s_getpc {getpc}, s_setpc {setpc}, code-image reads {}{}",
            fe.accc.code_section.len(),
            code_reads.len(),
            code_reads
                .iter()
                .take(4)
                .map(|a| format!(" [{}]", a.detail))
                .collect::<String>()
        );
    }
}
