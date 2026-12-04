//! `image_bvh_intersect_ray` / `image_bvh64_intersect_ray` three ways: the
//! reference semantics (`vispot_rdna2::bvh`), the CPU interpreter and the
//! translated SPIR-V on the GPU, bit for bit, over generated fp32/fp16 box
//! and triangle nodes, both descriptor triangle modes, sorted and unsorted
//! children, box growth, reserved node types, nodes past `last_node`, and a
//! partial EXEC. GPU checks are skipped without a Vulkan device (and every
//! check without llvm-mc).

mod ops_harness;

use ops_harness::*;
use vispot_rdna2::bvh;
use vispot_rdna2::spirv::{EmitOptions, emit};

/// Node area, after the lane blocks and the scalars.
const NODES_AT: usize = 0x1200;
const TITLE_INPUT: u64 = 0x10_0000_0000;
const NODES: usize = 32;
/// fp32 box nodes (112 bytes: even slots), fp16 box nodes, triangle nodes.
const FP32_SLOTS: std::ops::Range<usize> = 0..16;
const FP16_SLOTS: std::ops::Range<usize> = 16..24;
const TRI_SLOTS: std::ops::Range<usize> = 24..32;

/// Lane block (16 dwords): [selector, extent, origin, dir, inv_dir, pad].
/// The selector is `slot << 3 | type`. The frame loads dwords 0..7 into
/// v1..v8; the body loads 8..15 into v20..v27.
///
/// Node pointer (v[30:31]): relative (`slot << 3 | type`, T# base = the node
/// area) for `image_bvh_intersect_ray`, or absolute (`addr >> 3 | type`,
/// T# base 0, as the title builds them) for the 64-bit form. s[16:19] is the
/// T# with its base replaced; s20/s21 the EXEC mask.
const BODY_COMMON: &str = "
  global_load_dwordx4 v[20:23], v100, s[0:1] offset:32
  global_load_dwordx4 v[24:27], v100, s[0:1] offset:48
  s_waitcnt vmcnt(0)
  s_mov_b32 s24, 0x1200
  s_mov_b32 s25, 0x10
  v_mov_b32 v32, v2
  v_mov_b32 v33, v3
  v_mov_b32 v34, v4
  v_mov_b32 v35, v5
  v_mov_b32 v36, v6
  v_mov_b32 v37, v7
  v_mov_b32 v38, v8
  v_mov_b32 v39, v20
  v_mov_b32 v40, v21
  v_mov_b32 v41, v22
";

const BODY32: &str = "
  s_lshr_b64 s[26:27], s[24:25], 8
  s_mov_b32 s16, s26
  s_and_b32 s27, s27, 0xff
  s_and_b32 s17, s17, 0xffffff00
  s_or_b32 s17, s17, s27
  v_mov_b32 v42, v1
  v_mov_b32 v43, v32
  v_mov_b32 v44, v33
  v_mov_b32 v45, v34
  v_mov_b32 v46, v35
  v_mov_b32 v47, v36
  v_mov_b32 v48, v37
  v_mov_b32 v49, v38
  v_mov_b32 v50, v39
  v_mov_b32 v51, v40
  v_mov_b32 v52, v41
  s_mov_bM EXEC, SM20
  image_bvh_intersect_ray v[10:13], v[42:52], s[16:19]
  s_waitcnt vmcnt(0)
";

const BODY64: &str = "
  s_mov_b32 s16, 0
  s_and_b32 s17, s17, 0xffffff00
  v_and_b32 v30, -8, v1
  v_lshlrev_b32 v30, 3, v30
  v_mov_b32 v31, s25
  v_add_co_u32 v30, VCC, s24, v30
  v_add_co_ci_u32 v31, VCC, 0, v31, VCC
  v_lshrrev_b64 v[30:31], 3, v[30:31]
  v_and_b32 v28, 7, v1
  v_or_b32 v30, v30, v28
  s_mov_bM EXEC, SM20
  image_bvh64_intersect_ray v[10:13], v[30:41], s[16:19]
  s_waitcnt vmcnt(0)
";

struct Rng2(u64);
impl Rng2 {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
    fn f(&mut self, lo: f32, hi: f32) -> f32 {
        lo + (hi - lo) * (self.next() as f32 / u32::MAX as f32)
    }
}

fn f16(x: f32) -> u32 {
    // Round to nearest even through the bits (x in a normal f16 range).
    let b = x.to_bits();
    let sign = (b >> 16) & 0x8000;
    let e = ((b >> 23) & 0xff) as i32 - 127 + 15;
    if e < 1 {
        return sign; // below the normal f16 range: zero
    }
    assert!((1..31).contains(&e), "{x}");
    let m = b & 0x7f_ffff;
    let mut h = ((e as u32) << 10) | (m >> 13);
    let rest = m & 0x1fff;
    if rest > 0x1000 || (rest == 0x1000 && h & 1 == 1) {
        h += 1;
    }
    sign | h
}

/// Generated nodes (dwords) for the node area.
fn nodes(r: &mut Rng2) -> Vec<u32> {
    let mut n = vec![0u32; NODES * 16 + 16];
    let bx = |r: &mut Rng2| {
        let lo = [r.f(-2.0, 1.0), r.f(-2.0, 1.0), r.f(-2.0, 1.0)];
        let hi = [
            lo[0] + r.f(0.1, 2.0),
            lo[1] + r.f(0.1, 2.0),
            lo[2] + r.f(0.1, 2.0),
        ];
        [lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]]
    };
    for s in FP32_SLOTS.step_by(2) {
        let d = &mut n[s * 16..s * 16 + 28];
        for c in 0..4 {
            d[c] = r.next();
            let b = bx(r);
            for k in 0..6 {
                d[4 + 6 * c + k] = b[k].to_bits();
            }
        }
    }
    for s in FP16_SLOTS {
        let d = &mut n[s * 16..s * 16 + 16];
        for c in 0..4 {
            d[c] = r.next();
            let b = bx(r);
            for (k, x) in b.iter().enumerate() {
                let h = 6 * c + k;
                d[4 + h / 2] |= f16(*x) << (16 * (h % 2));
            }
        }
    }
    for s in TRI_SLOTS {
        let d = &mut n[s * 16..s * 16 + 16];
        for x in d.iter_mut().take(15) {
            *x = r.f(-2.0, 2.0).to_bits();
        }
        d[15] = r.next();
    }
    n
}

/// One lane block.
fn lane(r: &mut Rng2, nodes: &[u32]) -> [u32; 16] {
    let kind = r.next() % 8;
    let (slot, ty) = match kind {
        0 | 1 => (FP32_SLOTS.start + 2 * (r.next() as usize % 8), 5),
        2 | 3 => (FP16_SLOTS.start + r.next() as usize % 8, 4),
        4..=6 => (TRI_SLOTS.start + r.next() as usize % 8, r.next() % 4),
        // Reserved types.
        _ => (TRI_SLOTS.start + r.next() as usize % 8, 6 + r.next() % 2),
    };
    let o = [r.f(-1.0, 1.0), r.f(-1.0, 1.0), r.f(-1.0, 1.0)];
    let mut d = [r.f(-1.0, 1.0), r.f(-1.0, 1.0), r.f(-1.0, 1.0)];
    if ty < 4 && r.next().is_multiple_of(2) {
        // Aim at the centroid of the selected triangle.
        let node = &nodes[slot * 16..slot * 16 + 16];
        let vs = bvh::TRI_VERTS[ty as usize];
        for (a, x) in d.iter_mut().enumerate() {
            let c: f32 = vs
                .iter()
                .map(|&v| f32::from_bits(node[3 * v + a]))
                .sum::<f32>()
                / 3.0;
            *x = c - o[a];
        }
    }
    for x in d.iter_mut() {
        if x.abs() < 0.05 {
            *x = 0.05f32.copysign(*x);
        }
    }
    let extent = if r.next().is_multiple_of(4) {
        r.f(0.1, 1.0)
    } else {
        r.f(1.0, 10.0)
    };
    let mut b = [0u32; 16];
    b[0] = (slot as u32) << 3 | ty;
    b[1] = extent.to_bits();
    for a in 0..3 {
        b[2 + a] = o[a].to_bits();
        b[5 + a] = d[a].to_bits();
        b[8 + a] = (1.0 / d[a]).to_bits();
    }
    b
}

#[test]
fn bvh_intersect_ray_three_ways() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not available");
        return;
    };
    let gpu = if std::env::var_os("VISPOT_OPS_CPU_ONLY").is_some() {
        None
    } else {
        Gpu::new()
    };
    eprintln!("GPU: {}", gpu.as_ref().map_or("none", |g| g.name.as_str()));
    // T# word1: grow ULPs 62:55, sort 63; word3: mode bit 120, type 8.
    let descs: [(&str, [u32; 4]); 5] = [
        (
            "title (sort, mode 1)",
            [0, 0x8000_0000, 0xffff_ffff, 0x8900_03ff],
        ),
        ("unsorted, mode 0", [0, 0, 0xffff_ffff, 0x8800_03ff]),
        (
            "grow 8 ulps, sort, mode 0",
            [0, 0x8400_0000, 0xffff_ffff, 0x8800_03ff],
        ),
        (
            "grow 255 ulps, unsorted, mode 1",
            [0, 0x7f80_0000, 0xffff_ffff, 0x8900_03ff],
        ),
        // last_node = 20: the triangle slots (24..32) of the relative form
        // miss; every absolute index is past it.
        ("last node 20", [0, 0x8000_0000, 20, 0x8900_0000]),
    ];
    let (mut runs, mut hits, mut fails) = (0usize, 0usize, vec![]);
    for wide in [false, true] {
        for wave64 in [false, true] {
            let ws = if wave64 { 64 } else { 32 };
            let body = format!("{BODY_COMMON}{}", if wide { BODY64 } else { BODY32 });
            let code = assemble(&mc, &objcopy, &body, wave64);
            let cp = program(&code, wave64, false);
            let fe = vispot_rdna2::translator::title_compute_frontend(&cp).expect("frontend");
            let m = emit(&fe, EmitOptions::default()).expect("emit");
            spirv_val(&m.words).expect("spirv-val");
            for (dname, desc) in descs {
                for seed in SEEDS {
                    let tag = format!(
                        "bvh{} wave{ws} {dname} seed {seed:x}",
                        if wide { "64" } else { "" }
                    );
                    let mut r = Rng2(seed | 1);
                    let nd = nodes(&mut r);
                    let lanes: Vec<[u32; 16]> = (0..ws).map(|_| lane(&mut r, &nd)).collect();
                    let exec = (r.next() as u64 | (r.next() as u64) << 32) | 1;
                    let exec = if seed == SEEDS[0] { u64::MAX } else { exec };
                    let mut input = vec![0u8; NODES_AT + 4 * nd.len()];
                    let mut put =
                        |at: usize, x: u32| input[at..at + 4].copy_from_slice(&x.to_le_bytes());
                    for (l, b) in lanes.iter().enumerate() {
                        for (k, x) in b.iter().enumerate() {
                            put(l * LANE_BYTES + 4 * k, *x);
                        }
                    }
                    for (k, x) in desc.iter().enumerate() {
                        put(SCALAR_AT + 4 * k, *x);
                    }
                    put(SCALAR_AT + 16, exec as u32);
                    put(SCALAR_AT + 20, (exec >> 32) as u32);
                    for (k, x) in nd.iter().enumerate() {
                        put(NODES_AT + 4 * k, *x);
                    }
                    // Reference, with the node area as its own address space:
                    // relative pointers through a base of the area, absolute
                    // ones through a fake area address.
                    const AREA: u64 = 0x40_0000;
                    let mut dw = desc;
                    dw[0] = (AREA >> 8) as u32 * u32::from(!wide);
                    dw[1] &= 0xffff_ff00;
                    let d = bvh::Desc::decode(dw);
                    let read = |a: u64| {
                        let k = a.checked_sub(AREA)? / 4;
                        nd.get(k as usize).copied()
                    };
                    let expect: Vec<[u32; 8]> = lanes
                        .iter()
                        .enumerate()
                        .map(|(l, b)| {
                            let mut o = [0u32; 8];
                            o.copy_from_slice(&b[..8]);
                            if exec >> l & 1 == 1 {
                                let slot = (b[0] >> 3) as u64;
                                let ty = (b[0] & 7) as u64;
                                let ptr = if wide {
                                    (AREA + 64 * slot) >> 3 | ty
                                } else {
                                    slot << 3 | ty
                                };
                                let f = |k: usize| f32::from_bits(b[k]);
                                let ray = bvh::Ray {
                                    extent: f(1),
                                    origin: [f(2), f(3), f(4)],
                                    dir: [f(5), f(6), f(7)],
                                    inv_dir: [f(8), f(9), f(10)],
                                };
                                o[..4].copy_from_slice(&bvh::intersect(&d, ptr, &ray, read));
                            }
                            o
                        })
                        .collect();
                    hits += expect
                        .iter()
                        .filter(|o| o[0] != u32::MAX && o[0] != bvh::MISS_T)
                        .count();
                    let check = |who: &str, got: Vec<[u32; 8]>, fails: &mut Vec<String>| {
                        for (l, (g, e)) in got.iter().zip(&expect).enumerate() {
                            if g != e && fails.len() < 40 {
                                fails.push(format!(
                                    "{tag} {who} lane {l} sel {:#x}: got {g:08x?} want {e:08x?}",
                                    lanes[l][0]
                                ));
                            }
                        }
                    };
                    match run_cpu(&fe, &input, false) {
                        Ok(b) => check("cpu", out_words(&b, ws), &mut fails),
                        Err(e) => fails.push(format!("{tag} cpu: {e}")),
                    }
                    if let Some(g) = &gpu {
                        let area = TITLE_INPUT + NODES_AT as u64;
                        let end = TITLE_INPUT + input.len() as u64;
                        let ranges = [
                            (4, 8, 0),
                            (area, end, NODES_AT as u64),
                            (end + 64, end + 68, 0),
                        ];
                        match g.run_with_va_map(&m, &input, [1; 3], [0; 3], &ranges) {
                            Ok(b) => check("gpu", out_words(&b, ws), &mut fails),
                            Err(e) => fails.push(format!("{tag} gpu: {e}")),
                        }
                    }
                    runs += 1;
                }
            }
        }
    }
    eprintln!("{runs} runs, {hits} lane hits, {} failures", fails.len());
    assert!(fails.is_empty(), "{}", fails.join("\n"));
    assert!(hits > runs, "too few hits to exercise the test: {hits}");
}

#[test]
fn mapped_raw_accesses_cover_the_whole_span() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not available");
        return;
    };
    let code = assemble(
        &mc,
        &objcopy,
        "
  s_mov_b32 exec_lo, 1
  s_mov_b32 s24, 0x1200
  s_mov_b32 s25, 0x10
  s_mov_b32 s26, -1
  s_mov_b32 s27, 0x31016fac
  s_load_dword s28, s[24:25], 0
  s_waitcnt lgkmcnt(0)
  v_mov_b32 v10, s28
  v_mov_b32 v20, 0
  global_load_dwordx2 v[11:12], v20, s[24:25] offset:4
  global_load_dwordx2 v[13:14], v20, s[24:25] offset:12
  buffer_load_ubyte v15, v20, s[24:27], 0 offen offset:1
  v_mov_b32 v21, 7
  image_bvh_intersect_ray v[40:43], v[21:31], s[16:19]
  s_waitcnt vmcnt(0)
  v_mov_b32 v22, 5
  global_atomic_add v16, v20, v22, s[24:25] offset:8 glc
  buffer_store_byte v22, v20, s[24:27], 0 offen offset:13
  s_waitcnt vmcnt(0)
  global_load_dword v17, v20, s[24:25] offset:12
  s_waitcnt vmcnt(0)
",
        false,
    );
    let p = program(&code, false, false);
    let fe = vispot_rdna2::translator::title_compute_frontend(&p).expect("frontend");
    let m = emit(&fe, EmitOptions::default()).expect("emit");
    spirv_val(&m.words).expect("spirv-val");
    if std::env::var_os("VISPOT_OPS_CPU_ONLY").is_some() {
        return;
    }
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan device");
        return;
    };
    let mut input = vec![0u8; NODES_AT + 20];
    for (i, word) in [0x1255_ff01u32, 21, 32, 43, 99].into_iter().enumerate() {
        let at = NODES_AT + i * 4;
        input[at..at + 4].copy_from_slice(&word.to_le_bytes());
    }
    let area = TITLE_INPUT + NODES_AT as u64;
    // The x2 load at +4 needs the later overlapping range. The load at
    // +12 reaches outside both ranges despite another real BDA word there.
    let ranges = [
        (4, 8, 0),
        (area, area + 8, NODES_AT as u64),
        (area + 4, area + 16, NODES_AT as u64 + 4),
        (area + 32, area + 36, NODES_AT as u64 + 16),
    ];
    let out = gpu
        .run_with_va_map(&m, &input, [1; 3], [0; 3], &ranges)
        .unwrap();
    assert_eq!(
        out_words(&out, 1)[0],
        [0x1255_ff01, 21, 32, 0, 0, 0xff, 32, 0x052b]
    );

    let out = gpu.run(&m, &input).unwrap();
    assert_eq!(out_words(&out, 1)[0], [0; 8], "null VA map");
}
