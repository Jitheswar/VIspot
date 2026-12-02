//! Linux half of the in-title executor end-to-end test
//! (`shims/d3d12_xs/tests/run.sh`). Reads the FidelityFX DLL read-only from
//! the game directory at test time and works on one buffer-only ACCC shader:
//!
//! * `list` - buffer-only, sampler-free candidates.
//! * `prepare <dir> <index>` - writes a text spec (container offset/length in
//!   the DLL, root signature, resources), synthetic inputs, and the RDNA2 CPU
//!   interpreter's expected outputs into `<dir>` (a scratch dir under
//!   `target/tmp`; the caller deletes it). No shader bytes are written: the
//!   Windows side reads the container from the DLL itself.
//! * `compare <dir>` - compares the Windows side's `out_<k>.bin` readbacks.

use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use vispot_rdna2::abi;
use vispot_rdna2::accc::{BindingClass, HwBinding};
use vispot_rdna2::corpus::{self, AcccShader};
use vispot_rdna2::interp::{self, Dispatch, Images, Memory};
use vispot_rdna2::rts0::{APPEND, ParameterKind, RangeType};

/// Output buffers are this large because the shaders address up to ~8 MiB.
const BUF_BYTES: usize = 32 << 20;
const CB_BYTES: usize = 4096;
/// Descriptor slots reserved per root descriptor table in the test heap.
const TABLE_SLOTS: u32 = 32;
const GROUPS: [u32; 3] = [2, 1, 1];

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
}

fn fnv(b: &[u8]) -> u64 {
    b.iter().fold(0xcbf2_9ce4_8422_2325u64, |h, &x| {
        (h ^ x as u64).wrapping_mul(0x0100_0000_01b3)
    })
}

/// Buffer-only shader without samplers whose root parameters are tables/CBVs.
fn candidate(s: &AcccShader<'_>) -> Result<(), String> {
    let rs = s.rts0.as_ref().ok_or("no RTS0")?;
    // RTS0 static samplers are irrelevant unless the code samples (the
    // executor rejects shaders whose code uses immediate samplers).
    let fe = vispot_rdna2::translator::frontend(&s.located.container).map_err(|e| e.to_string())?;
    let m = vispot_rdna2::spirv::emit(&fe, Default::default()).map_err(|e| e.to_string())?;
    if !m.samplers.is_empty() {
        return Err("uses static samplers".into());
    }
    for b in s.accc.bindings.hw() {
        match b.class() {
            BindingClass::SrvInTable | BindingClass::UavInTable if b.dimension == 1 => {}
            BindingClass::RootCbv => {}
            c => return Err(format!("binding {c:?} dim {}", b.dimension)),
        }
    }
    for p in &rs.parameters {
        if !matches!(p.kind, ParameterKind::Table(_) | ParameterKind::Cbv { .. }) {
            return Err("root parameter kind".into());
        }
    }
    Ok(())
}

/// Table slot of (`range type`, `register`) per the root signature.
fn rts0_slot(s: &AcccShader<'_>, b: &HwBinding) -> Option<u32> {
    let rs = s.rts0.as_ref()?;
    let ParameterKind::Table(ranges) = &rs.parameters.get(b.root_param as usize)?.kind else {
        return None;
    };
    let want = if b.class() == BindingClass::UavInTable {
        RangeType::Uav
    } else {
        RangeType::Srv
    };
    let mut next = 0u32;
    for r in ranges {
        let start = if r.offset_in_table == APPEND {
            next
        } else {
            r.offset_in_table
        };
        let n = if r.num_descriptors == u32::MAX {
            1 << 20
        } else {
            r.num_descriptors
        };
        if r.range_type == want && b.register >= r.base_register && b.register < r.base_register + n
        {
            return Some(start + b.register - r.base_register);
        }
        next = start.saturating_add(n);
    }
    None
}

struct Buf {
    binding: HwBinding,
    slot: Option<u32>,
    data: Vec<u8>,
}

fn prepare(dll: &[u8], dir: &Path, index: usize) -> Result<(), String> {
    let shaders = corpus::accc_shaders(dll).map_err(|e| e.to_string())?;
    let s = shaders
        .iter()
        .find(|s| s.index == index)
        .ok_or("no such shader index")?;
    candidate(s)?;
    let fe = vispot_rdna2::translator::frontend(&s.located.container).map_err(|e| e.to_string())?;
    let rs = s.rts0.as_ref().unwrap();
    let mut rng = Rng(0x5eed ^ index as u64);
    let mut spec = String::new();
    let c = &s.located.container.bytes;
    writeln!(
        spec,
        "container {} {} {:016x}",
        s.located.file_offset,
        c.len(),
        fnv(c)
    )
    .unwrap();
    writeln!(spec, "groups {} {} {}", GROUPS[0], GROUPS[1], GROUPS[2]).unwrap();
    writeln!(spec, "params {}", rs.parameters.len()).unwrap();
    let mut table_base = BTreeMap::new();
    for (i, p) in rs.parameters.iter().enumerate() {
        match &p.kind {
            ParameterKind::Table(ranges) => {
                table_base.insert(i as u8, TABLE_SLOTS * table_base.len() as u32);
                writeln!(
                    spec,
                    "table {i} {} {}",
                    ranges.len(),
                    table_base[&(i as u8)]
                )
                .unwrap();
                for r in ranges {
                    let t = match r.range_type {
                        RangeType::Srv => 0,
                        RangeType::Uav => 1,
                        RangeType::Cbv => 2,
                        RangeType::Sampler => 3,
                    };
                    writeln!(
                        spec,
                        "range {t} {} {} {} {}",
                        r.num_descriptors.min(TABLE_SLOTS),
                        r.base_register,
                        r.space,
                        r.offset_in_table
                    )
                    .unwrap();
                }
            }
            ParameterKind::Cbv {
                register, space, ..
            } => writeln!(spec, "cbv {i} {register} {space}").unwrap(),
            _ => unreachable!(),
        }
    }
    let mut user = [0u32; 16];
    let mut bufs: Vec<Buf> = vec![];
    for b in fe.accc.bindings.hw() {
        match b.class() {
            BindingClass::RootCbv => {
                let data = (0..CB_BYTES / 4)
                    .flat_map(|k| ((k % 5 + 1) as u32).to_le_bytes())
                    .collect();
                bufs.push(Buf {
                    binding: *b,
                    slot: None,
                    data,
                });
            }
            _ => {
                let base = *table_base
                    .get(&b.root_param)
                    .ok_or("binding outside a table")?;
                let in_table = b.table_dword_offset / 8;
                // The ACCC binding record and the root signature must agree.
                match rts0_slot(s, b) {
                    Some(t) if t == in_table => {}
                    other => {
                        return Err(format!(
                            "table slot mismatch: ACCC {in_table}, RTS0 {other:?}"
                        ));
                    }
                }
                if in_table >= TABLE_SLOTS {
                    return Err("table slot beyond the test layout".into());
                }
                user[b.user_sgpr as usize] = base * abi::SLOT_BYTES;
                let data = (0..BUF_BYTES).map(|_| rng.next() as u8).collect();
                bufs.push(Buf {
                    binding: *b,
                    slot: Some(base + in_table),
                    data,
                });
            }
        }
    }
    // CPU reference: buffers at synthetic addresses, V#s in a heap image.
    let mut mem = Memory::default();
    let heap_slots = TABLE_SLOTS * table_base.len().max(1) as u32;
    let mut heap = vec![0u8; (heap_slots * abi::SLOT_BYTES) as usize];
    for (k, b) in bufs.iter().enumerate() {
        let addr = 0x10_0000_0000 + k as u64 * 0x1_0000_0000;
        mem.regions.push((addr, b.data.clone()));
        if let Some(slot) = b.slot {
            let v = abi::raw_vsharp(addr, b.data.len() as u32);
            for (j, w) in v.iter().enumerate() {
                let at = (slot * abi::SLOT_BYTES) as usize + 4 * j;
                heap[at..at + 4].copy_from_slice(&w.to_le_bytes());
            }
        } else {
            user[b.binding.user_sgpr as usize] = addr as u32;
            user[b.binding.user_sgpr as usize + 1] = (addr >> 32) as u32;
        }
    }
    let heap_addr = 0x7f_0000_0000;
    mem.regions.push((heap_addr, heap));
    let d = Dispatch {
        user_sgprs: user,
        root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
        table_window: heap_addr,
        table_bytes: 0,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: vec![],
        groups: GROUPS,
        budget: 40_000_000,
        ftz32: false,
    };
    let st = interp::run(&fe, &mut mem, &mut Images::default(), &d)
        .map_err(|e| format!("CPU interpreter: {e}"))?;
    std::fs::create_dir_all(dir).map_err(|e| e.to_string())?;
    let mut written = 0;
    for (k, b) in bufs.iter().enumerate() {
        let out = &mem.regions[k].1;
        written += out
            .as_chunks::<4>()
            .0
            .iter()
            .zip(b.data.as_chunks::<4>().0)
            .filter(|(a, b)| a != b)
            .count();
        let kind = match b.binding.class() {
            BindingClass::RootCbv => "cbv",
            BindingClass::UavInTable => "uav",
            _ => "srv",
        };
        writeln!(
            spec,
            "buffer {k} {kind} {} {} {}",
            b.binding.root_param,
            b.slot.unwrap_or(0),
            b.data.len()
        )
        .unwrap();
        std::fs::write(dir.join(format!("in_{k}.bin")), &b.data).map_err(|e| e.to_string())?;
        std::fs::write(dir.join(format!("expect_{k}.bin")), out).map_err(|e| e.to_string())?;
    }
    std::fs::write(dir.join("spec.txt"), &spec).map_err(|e| e.to_string())?;
    println!(
        "prepared shader {} {} (wave{}): {} buffers, CPU executed {} insts, {} dwords written",
        s.index,
        s.entry(),
        fe.accc.hw.wave_size(),
        bufs.len(),
        st.executed,
        written
    );
    if written == 0 {
        return Err("shader wrote nothing on the CPU: inconclusive test".into());
    }
    Ok(())
}

/// Same tolerance as the GPU-vs-CPU harness (`tests/gpu.rs`).
fn close(a: u32, b: u32) -> bool {
    let (fa, fb) = (f32::from_bits(a), f32::from_bits(b));
    (fa.is_nan() && fb.is_nan())
        || (fa.is_normal() && fb.is_normal() && (fa - fb).abs() <= 2e-3 * fa.abs().max(fb.abs()))
}

fn compare(dir: &Path) -> Result<(), String> {
    let spec = std::fs::read_to_string(dir.join("spec.txt")).map_err(|e| e.to_string())?;
    let (mut exact, mut approx, mut bad, mut written) = (0usize, 0usize, 0usize, 0usize);
    for l in spec.lines().filter(|l| l.starts_with("buffer ")) {
        let k: usize = l.split(' ').nth(1).unwrap().parse().unwrap();
        let rd = |n: &str| {
            std::fs::read(dir.join(format!("{n}_{k}.bin"))).map_err(|e| format!("{n}_{k}: {e}"))
        };
        let (inp, exp, got) = (rd("in")?, rd("expect")?, rd("out")?);
        if got.len() != exp.len() {
            return Err(format!(
                "buffer {k}: {} bytes read back, expected {}",
                got.len(),
                exp.len()
            ));
        }
        let w = |b: &[u8]| {
            b.as_chunks::<4>()
                .0
                .iter()
                .map(|c| u32::from_le_bytes(*c))
                .collect::<Vec<u32>>()
        };
        let (inp, exp, got) = (w(&inp), w(&exp), w(&got));
        for i in 0..exp.len() {
            written += (exp[i] != inp[i]) as usize;
            if exp[i] == got[i] {
                exact += 1;
            } else if close(exp[i], got[i]) {
                approx += 1;
            } else {
                if bad < 5 {
                    eprintln!(
                        "  buffer {k} dword {i}: expected {:#010x} got {:#010x} (input {:#010x})",
                        exp[i], got[i], inp[i]
                    );
                }
                bad += 1;
            }
        }
    }
    println!(
        "in-title executor vs CPU interpreter: {written} dwords written; exact {exact} approx {approx} mismatch {bad}"
    );
    if bad == 0 && written > 0 {
        Ok(())
    } else {
        Err("mismatch".into())
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let Some(dll) = corpus::read_game_file(corpus::FIDELITYFX_DLL) else {
        println!("SKIP: game files not available");
        std::process::exit(77);
    };
    let r = match args.get(1).map(String::as_str) {
        Some("list") => {
            for s in corpus::accc_shaders(&dll).unwrap() {
                let why = candidate(&s).err().unwrap_or_else(|| "candidate".into());
                println!(
                    "{:2} {:<40} wave{} {why}",
                    s.index,
                    s.entry(),
                    s.accc.hw.wave_size()
                );
            }
            Ok(())
        }
        Some("prepare") if args.len() == 4 => prepare(
            &dll,
            &PathBuf::from(&args[2]),
            args[3].parse().expect("shader index"),
        ),
        Some("compare") if args.len() == 3 => compare(Path::new(&args[2])),
        _ => Err("usage: vkexec_e2e list | prepare <dir> <index> | compare <dir>".into()),
    };
    if let Err(e) = r {
        println!("FAIL {e}");
        std::process::exit(1);
    }
}
