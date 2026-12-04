//! Reference tests for the Xbox GDK `xbox.*` DXIL intrinsics lowered by
//! `third_party/vkd3d-proton/dxil-spirv-xbox.patch` (the XboxBvhBuilder SM 6.5
//! path). The kernels in `tests/dxil_xbox/` are compiled with the GDKX dxc
//! under Wine, converted by the patched dxil-spirv CLI, validated with
//! spirv-val and run on the GPU, every lane checked against a CPU reference
//! of the GDKX / RDNA2 ISA semantics (one case per intrinsic family).
//!
//! Tools: `wine`, the GDKX `dxc.exe` (`VISPOT_XDXC`, default
//! `target/gdkx/tools/xdxc/dxc.exe`) and the patched native dxil-spirv
//! (`DXIL_SPIRV`, default `target/dxil-spirv-build/dxil-spirv`). The test
//! skips without them or without a Vulkan device. Compiled DXIL is cached in
//! `target/dxil-xbox/` by source hash.
//!
//! Title virtual addresses are device addresses here: the converted shaders
//! route every raw address through `vispot_title_va_to_device`, still the
//! identity until the va_map translation lands.

mod ops_harness;

use ops_harness::*;
use std::path::{Path, PathBuf};
use vispot_rdna2::spirv::{Emitted, ModuleStage};

const LANES: usize = 32;
const LANES_AT: usize = 64;
const ATOMICS: usize = 0x400;
const IN_BYTES: usize = 0x600;

fn root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../..")
}

struct Tools {
    wine: String,
    dxc: PathBuf,
    dxil_spirv: PathBuf,
}

fn tools() -> Option<Tools> {
    let wine = tool("wine")?;
    let dxc = std::env::var_os("VISPOT_XDXC")
        .map(PathBuf::from)
        .unwrap_or_else(|| root().join("target/gdkx/tools/xdxc/dxc.exe"));
    let dxil_spirv = std::env::var_os("DXIL_SPIRV")
        .map(PathBuf::from)
        .unwrap_or_else(|| root().join("target/dxil-spirv-build/dxil-spirv"));
    (dxc.is_file() && dxil_spirv.is_file()).then_some(Tools {
        wine,
        dxc,
        dxil_spirv,
    })
}

fn fnv(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf2_9ce4_8422_2325u64, |h, &b| {
        (h ^ b as u64).wrapping_mul(0x100_0000_01b3)
    })
}

/// GDKX dxc (cached) + patched dxil-spirv + spirv-val.
fn build(
    t: &Tools,
    hlsl: &str,
    dxc_args: &[&str],
    convert_args: &[&str],
) -> Result<Emitted, String> {
    let src = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("tests/dxil_xbox")
        .join(hlsl);
    let text = std::fs::read(&src).map_err(|e| format!("{src:?}: {e}"))?;
    let cache = root().join("target/dxil-xbox");
    std::fs::create_dir_all(&cache).unwrap();
    let key = fnv(&[text.as_slice(), dxc_args.join(" ").as_bytes()].concat());
    let dxil = cache.join(format!("{hlsl}-{key:016x}.dxil"));
    if !dxil.is_file() {
        let tmp = cache.join(format!("{hlsl}-{key:016x}.{}.tmp", std::process::id()));
        let out = std::process::Command::new(&t.wine)
            .arg(&t.dxc)
            .args([
                "-T",
                "cs_6_5",
                "-E",
                "main",
                "-D__XBOX_DISABLE_PRECOMPILE=1",
            ])
            .args(dxc_args)
            .arg("-Fo")
            .arg(&tmp)
            .arg(&src)
            .env("WINEPREFIX", root().join(".cache/wine-dxc"))
            .env("WINEDEBUG", "-all")
            .env("WINEDLLOVERRIDES", "mscoree,mshtml=")
            .env("DISPLAY", "")
            .env("WAYLAND_DISPLAY", "")
            .output()
            .map_err(|e| format!("wine: {e}"))?;
        if !out.status.success() || !tmp.is_file() {
            return Err(format!(
                "dxc {hlsl}: {}",
                String::from_utf8_lossy(&out.stderr)
                    .lines()
                    .filter(|l| l.contains("error"))
                    .collect::<Vec<_>>()
                    .join("\n")
            ));
        }
        std::fs::rename(&tmp, &dxil).unwrap();
    }
    let spv = tmp_dir().join("x.spv");
    let out = std::process::Command::new(&t.dxil_spirv)
        .arg(&dxil)
        .args(convert_args)
        .arg("--output")
        .arg(&spv)
        .output()
        .map_err(|e| format!("dxil-spirv: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "dxil-spirv {hlsl}: {}",
            String::from_utf8_lossy(&out.stderr)
        ));
    }
    let bytes = std::fs::read(&spv).unwrap();
    let _ = std::fs::remove_file(&spv);
    let words: Vec<u32> = bytes
        .as_chunks::<4>()
        .0
        .iter()
        .map(|c| u32::from_le_bytes(*c))
        .collect();
    spirv_val(&words).map_err(|e| format!("spirv-val {hlsl}: {e}"))?;
    Ok(Emitted {
        words,
        local_size: [32, 1, 1],
        group_size: [32, 1, 1],
        subgroup_size: 32,
        wave_size: 32,
        lanes_per_invocation: 1,
        lds_bytes: 0,
        samplers: Vec::new(),
        stage: ModuleStage::Compute,
        io: Vec::new(),
    })
}

// ------------------------------------------------------------ references

fn is_nan(x: u32) -> bool {
    x & 0x7fff_ffff > 0x7f80_0000
}

/// RDNA2 v_min_f32 / v_max_f32: a NaN operand yields the other; -0 < +0.
fn fminmax(a: u32, b: u32, max: bool) -> u32 {
    if is_nan(a) {
        return b;
    }
    if is_nan(b) {
        return a;
    }
    let key = |x: u32| if x >> 31 != 0 { !x } else { x | 0x8000_0000 };
    let a_first = if max {
        key(a) >= key(b)
    } else {
        key(a) <= key(b)
    };
    if a_first { a } else { b }
}

fn min3(a: u32, b: u32, c: u32) -> u32 {
    fminmax(fminmax(a, b, false), c, false)
}
fn max3(a: u32, b: u32, c: u32) -> u32 {
    fminmax(fminmax(a, b, true), c, true)
}

/// v_med3_f32 (RDNA2 ISA).
fn med3(a: u32, b: u32, c: u32) -> u32 {
    if is_nan(a) || is_nan(b) || is_nan(c) {
        return min3(a, b, c);
    }
    let m = f32::from_bits(max3(a, b, c));
    if m == f32::from_bits(a) {
        fminmax(b, c, true)
    } else if m == f32::from_bits(b) {
        fminmax(a, c, true)
    } else {
        fminmax(a, b, true)
    }
}

/// Exact ordered `a < b` (NaN false, -0 == +0, denormals exact).
fn flt(a: u32, b: u32) -> bool {
    let key = |x: u32| if x >> 31 != 0 { !x } else { x | 0x8000_0000 };
    !is_nan(a) && !is_nan(b) && (a | b) & 0x7fff_ffff != 0 && key(a) < key(b)
}

fn alignbyte(s0: u32, s1: u32, s2: u32) -> u32 {
    ((((s0 as u64) << 32) | s1 as u64) >> (8 * (s2 & 3))) as u32
}

fn f16_bits_to_f32(h: u16) -> u32 {
    let s = (h as u32 & 0x8000) << 16;
    let e = (h >> 10) & 0x1f;
    let m = (h & 0x3ff) as u32;
    if e == 0x1f {
        return s | 0x7f80_0000 | (m << 13);
    }
    if e == 0 {
        // Exact: m * 2^-24.
        return s | (m as f32 * f32::powi(2.0, -24)).to_bits();
    }
    s | ((e as u32 + 112) << 23) | (m << 13)
}

fn fminmax16(a: u16, b: u16, max: bool) -> u16 {
    let fa = f16_bits_to_f32(a);
    if fminmax(fa, f16_bits_to_f32(b), max) == fa {
        a
    } else {
        b
    }
}

const F32_SPECIALS: [u32; 16] = [
    0x0000_0000,
    0x8000_0000,
    0x3f80_0000,
    0xbf80_0000,
    0x7f80_0000,
    0xff80_0000,
    0x7fc0_0000,
    0xffc0_0001,
    0x7f80_0001,
    0x0000_0001,
    0x807f_ffff,
    0x7f7f_ffff,
    0xff7f_ffff,
    0x4049_0fdb,
    0x3f80_0000,
    0x0080_0000,
];
const F16_SPECIALS: [u16; 12] = [
    0x0000, 0x8000, 0x3c00, 0xbc00, 0x7c00, 0xfc00, 0x7e00, 0xfe01, 0x0001, 0x83ff, 0x7bff, 0x4248,
];

fn f32_value(rng: &mut Rng) -> u32 {
    if rng.next() & 1 == 0 {
        F32_SPECIALS[rng.next() as usize % F32_SPECIALS.len()]
    } else {
        // Random sign, exponent near 1.0, so comparisons often tie or straddle.
        (rng.next() & 0x8000_0000) | ((124 + rng.next() % 6) << 23) | (rng.next() & 0x7f_ffff)
    }
}

fn f16x2_value(rng: &mut Rng) -> u32 {
    let mut h = || {
        if rng.next() & 1 == 0 {
            F16_SPECIALS[rng.next() as usize % F16_SPECIALS.len()] as u32
        } else {
            rng.f16()
        }
    };
    h() | (h() << 16)
}

/// Same bits, or both NaN.
fn same_bits(a: u32, b: u32) -> bool {
    a == b || (is_nan(a) && is_nan(b))
}

struct Run {
    input: Vec<u8>,
    lanes: Vec<[u32; 4]>,
    params: [u32; 8],
    atomics: [u32; 4],
}

fn setup(
    test: u32,
    seed: u64,
    lane: impl Fn(&mut Rng) -> [u32; 4],
    params: [u32; 8],
    atomics: [u32; 4],
) -> Run {
    let mut rng = Rng(seed);
    let lanes: Vec<[u32; 4]> = (0..LANES).map(|_| lane(&mut rng)).collect();
    let mut input = vec![0u8; IN_BYTES];
    let mut put = |at: usize, v: u32| input[at..at + 4].copy_from_slice(&v.to_le_bytes());
    put(0, test);
    for (k, &p) in params.iter().enumerate().skip(1) {
        put(4 * k, p);
    }
    for (l, v) in lanes.iter().enumerate() {
        for (k, &w) in v.iter().enumerate() {
            put(LANES_AT + 16 * l + 4 * k, w);
        }
    }
    for (k, &a) in atomics.iter().enumerate() {
        put(ATOMICS + 4 * k, a);
    }
    Run {
        input,
        lanes,
        params,
        atomics,
    }
}

fn word(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}

/// Checks that the returned pre-op values admit a serialization of the
/// atomic ops on each slot that ends at the final value.
fn check_atomic(
    r: &Run,
    out: &[u8],
    slots: usize,
    op: impl Fn(u32, u32) -> u32,
) -> Result<(), String> {
    for slot in 0..slots {
        let mut left: Vec<(u32, u32)> = (0..LANES)
            .filter(|l| l % slots == slot)
            .map(|l| (word(out, 16 * l), r.lanes[l][0]))
            .collect();
        let mut cur = r.atomics[slot];
        while !left.is_empty() {
            let pick = left
                .iter()
                .position(|&(old, src)| old == cur && op(cur, src) == cur)
                .or_else(|| left.iter().position(|&(old, _)| old == cur))
                .ok_or_else(|| format!("slot {slot}: no lane saw {cur:#010x}; left {left:x?}"))?;
            let (_, src) = left.remove(pick);
            cur = op(cur, src);
        }
        let fin = word(out, ATOMICS + 4 * slot);
        if fin != cur {
            return Err(format!(
                "slot {slot}: final {fin:#010x}, serialized {cur:#010x}"
            ));
        }
    }
    Ok(())
}

type LaneRef = fn(&Run, usize) -> [Option<u32>; 4];

struct Case {
    name: &'static str,
    test: u32,
    lane: fn(&mut Rng) -> [u32; 4],
    params: [u32; 8],
    atomics: [u32; 4],
    check: Check2,
}

enum Check2 {
    Lanes(LaneRef),
    /// Word 0 = f(lane words 0..3), other words 0. DXIL's default fp32
    /// denormal mode is "any": the result with denormal inputs flushed to a
    /// signed zero is accepted too.
    F32x3(fn(u32, u32, u32) -> u32),
    Atomic(usize, fn(u32, u32) -> u32),
}

fn rnd4(r: &mut Rng) -> [u32; 4] {
    [r.next(), r.next(), r.next(), r.next()]
}
fn f32x4(r: &mut Rng) -> [u32; 4] {
    [f32_value(r), f32_value(r), f32_value(r), f32_value(r)]
}
fn small4(r: &mut Rng) -> [u32; 4] {
    // Small ranges so min/med/max ties and BFI/alignbyte selectors vary.
    [r.next() % 8, r.next() % 8, r.next() % 8, r.next()]
}

fn all4(v: [u32; 4]) -> [Option<u32>; 4] {
    v.map(Some)
}

fn intrinsic_cases() -> Vec<Case> {
    let none = [0u32; 8];
    let params = [0, 0x1111_1111, 0xdead_beef, 0x0bad_f00d, 1, 2, 3, 4];
    let mask = [0, 0, 0xa5a5_f00f, 0x8000_0001, 0, 0, 0, 0];
    vec![
        Case {
            name: "global_load_dword/dwordx3",
            test: 0,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[1], v[0], v[1], v[2]])
            }),
        },
        Case {
            name: "global_load_dwordx2 + s_load_dwordx2",
            test: 1,
            lane: rnd4,
            params,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[2], v[3], r.params[2], r.params[3]])
            }),
        },
        Case {
            name: "s_load_dwordx4",
            test: 2,
            lane: rnd4,
            params,
            atomics: [0; 4],
            check: Check2::Lanes(|r, _| all4([r.params[4], r.params[5], r.params[6], r.params[7]])),
        },
        Case {
            name: "global_store_dword/dwordx3",
            test: 3,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[3], v[0], v[1], v[2]])
            }),
        },
        Case {
            name: "global_store_dwordx4/dwordx2",
            test: 4,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[3], v[2], v[0] ^ 1, v[1] ^ 1])
            }),
        },
        Case {
            name: "global_atomic_add",
            test: 5,
            lane: |r| [r.next() % 5, 0, 0, 0],
            params: none,
            atomics: [0xffff_ff00, 0, 0, 0],
            check: Check2::Atomic(1, |m, s| m.wrapping_add(s)),
        },
        Case {
            name: "global_atomic_sub",
            test: 6,
            lane: |r| [r.next() % 5, 0, 0, 0],
            params: none,
            atomics: [0x10, 0, 0, 0],
            check: Check2::Atomic(1, |m, s| m.wrapping_sub(s)),
        },
        Case {
            name: "global_atomic_fmin",
            test: 7,
            lane: f32x4,
            params: none,
            atomics: [0x7f7f_ffff, 0x7fc0_0000, 0x0000_0000, 0x8000_0000],
            check: Check2::Atomic(4, |m, s| if flt(s, m) { s } else { m }),
        },
        Case {
            name: "global_atomic_fmax",
            test: 8,
            lane: f32x4,
            params: none,
            atomics: [0xff7f_ffff, 0x7fc0_0000, 0x8000_0000, 0x0000_0000],
            check: Check2::Atomic(4, |m, s| if flt(m, s) { s } else { m }),
        },
        Case {
            name: "Min3_F32",
            test: 9,
            lane: f32x4,
            params: none,
            atomics: [0; 4],
            check: Check2::F32x3(min3),
        },
        Case {
            name: "Max3_F32",
            test: 10,
            lane: f32x4,
            params: none,
            atomics: [0; 4],
            check: Check2::F32x3(max3),
        },
        Case {
            name: "Med3_F32",
            test: 11,
            lane: f32x4,
            params: none,
            atomics: [0; 4],
            check: Check2::F32x3(med3),
        },
        Case {
            name: "Min3_U32",
            test: 12,
            lane: small4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[0].min(v[1]).min(v[2]), 0, 0, 0])
            }),
        },
        Case {
            name: "Max3_U32",
            test: 13,
            lane: small4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[0].max(v[1]).max(v[2]), 0, 0, 0])
            }),
        },
        Case {
            name: "Med3_U32",
            test: 14,
            lane: small4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[0].min(v[1]).max(v[0].max(v[1]).min(v[2])), 0, 0, 0])
            }),
        },
        Case {
            name: "BFI",
            test: 15,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([(v[0] & v[1]) | (!v[0] & v[2]), 0, 0, 0])
            }),
        },
        Case {
            name: "V_ALIGNBYTE_B32",
            test: 16,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([alignbyte(v[0], v[1], v[2]), 0, 0, 0])
            }),
        },
        Case {
            name: "V_CNDMASK_B32",
            test: 17,
            lane: rnd4,
            params: mask,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([
                    if r.params[2] >> l & 1 != 0 {
                        v[1]
                    } else {
                        v[0]
                    },
                    0,
                    0,
                    0,
                ])
            }),
        },
        Case {
            name: "Ballot64",
            test: 18,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, _| {
                let lo = (0..LANES)
                    .filter(|&k| r.lanes[k][0] & 1 != 0)
                    .fold(0u32, |m, k| m | 1 << k);
                all4([lo, 0, 0, 0])
            }),
        },
        Case {
            name: "MBCNT64",
            test: 19,
            lane: rnd4,
            params: mask,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                all4([
                    (r.params[2] & ((1u64 << l) - 1) as u32).count_ones(),
                    0,
                    0,
                    0,
                ])
            }),
        },
        Case {
            name: "S_BCNT1_U64",
            test: 20,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                all4([v[0].count_ones() + v[1].count_ones(), 0, 0, 0])
            }),
        },
        Case {
            name: "LaneSwizzle (bit modes, quad permute)",
            test: 21,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let bit =
                    |off: usize| r.lanes[((l & off & 31) | (off >> 5 & 31)) ^ (off >> 10 & 31)][0];
                let quad = |off: usize| r.lanes[(l & !3) + (off >> (2 * (l & 3)) & 3)][0];
                all4([bit(30), bit(480), bit(0x41f), quad(0x801b)])
            }),
        },
        Case {
            name: "ReadLane (constant, uniform)",
            test: 22,
            lane: rnd4,
            params: [0, 0, 7, 0, 0, 0, 0, 0],
            atomics: [0; 4],
            check: Check2::Lanes(|r, _| all4([r.lanes[31][0], r.lanes[7][1], 0, 0])),
        },
        Case {
            name: "MakeUniform (all lanes, lanes 5..)",
            test: 23,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                all4([r.lanes[0][0], if l >= 5 { r.lanes[5][1] } else { 0 }, 0, 0])
            }),
        },
        Case {
            name: "GetLaneID",
            test: 24,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|_, l| all4([l as u32, 0, 0, 0])),
        },
        Case {
            name: "WaveMin_U32 (all lanes, odd lanes)",
            test: 25,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let all = r.lanes.iter().map(|v| v[0]).min().unwrap();
                let odd = r
                    .lanes
                    .iter()
                    .skip(1)
                    .step_by(2)
                    .map(|v| v[1])
                    .min()
                    .unwrap();
                all4([all, if l & 1 != 0 { odd } else { 0 }, 0, 0])
            }),
        },
        Case {
            name: "llvm.copysign (sign())",
            test: 26,
            lane: f32x4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let x = r.lanes[l][0];
                let s = if x & 0x7fff_ffff == 0 {
                    0.0f32
                } else if x >> 31 != 0 {
                    -1.0
                } else {
                    1.0
                };
                // sign(NaN): the title's pattern takes copysign(1, x) when x != 0.
                all4([s.to_bits(), 0, 0, 0])
            }),
        },
    ]
}

fn typed_cases() -> Vec<Case> {
    let none = [0u32; 8];
    vec![
        Case {
            name: "TypedLoad 8-bit uint/sint",
            test: 0,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                let b = (v[1] >> (8 * ((l >> 2) & 3))) as u8 as i8 as i32 as u32;
                all4([v[0] >> (8 * (l & 3)) & 0xff, b, 0, 0])
            }),
        },
        Case {
            name: "TypedLoad 16-bit uint/sint, 32-bit",
            test: 1,
            lane: rnd4,
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                let h = (v[1] >> (16 * ((l >> 1) & 1))) as u16 as i16 as i32 as u32;
                all4([v[0] >> (16 * (l & 1)) & 0xffff, h, v[2], 0])
            }),
        },
        Case {
            name: "V_PK_MIN_F16 / V_PK_MAX_F16",
            test: 2,
            lane: |r| [f16x2_value(r), f16x2_value(r), 0, 0],
            params: none,
            atomics: [0; 4],
            check: Check2::Lanes(|r, l| {
                let v = r.lanes[l];
                let pk = |max: bool| {
                    (0..2).fold(0u32, |acc, k| {
                        let a = (v[0] >> (16 * k)) as u16;
                        let b = (v[1] >> (16 * k)) as u16;
                        acc | (fminmax16(a, b, max) as u32) << (16 * k)
                    })
                };
                all4([pk(false), pk(true), 0, 0])
            }),
        },
    ]
}

fn f16_same(a: u32, b: u32) -> bool {
    (0..2).all(|k| {
        let (x, y) = ((a >> (16 * k)) as u16, (b >> (16 * k)) as u16);
        let nan = |h: u16| h & 0x7fff > 0x7c00;
        x == y || (nan(x) && nan(y))
    })
}

fn run_cases(gpu: &Gpu, m: &Emitted, cases: Vec<Case>, f16: &[&str]) -> Vec<String> {
    let mut fails = Vec::new();
    for c in cases {
        for seed in SEEDS {
            let r = setup(c.test, seed, c.lane, c.params, c.atomics);
            let out = match gpu.run(m, &r.input) {
                Ok(o) => o,
                Err(e) => {
                    fails.push(format!("{}: GPU: {e}", c.name));
                    break;
                }
            };
            let res = match &c.check {
                Check2::Atomic(slots, op) => check_atomic(&r, &out, *slots, op),
                Check2::F32x3(f) => (0..LANES).try_for_each(|l| {
                    let v = r.lanes[l];
                    let ftz = |x: u32| if x & 0x7f80_0000 == 0 { x & 0x8000_0000 } else { x };
                    let (exact, flushed) = (f(v[0], v[1], v[2]), ftz(f(ftz(v[0]), ftz(v[1]), ftz(v[2]))));
                    let got: [u32; 4] = std::array::from_fn(|k| word(&out, 16 * l + 4 * k));
                    if (same_bits(got[0], exact) || same_bits(got[0], flushed)) && got[1..] == [0; 3] {
                        Ok(())
                    } else {
                        Err(format!("lane {l}: got {got:x?}, want {exact:#010x} or {flushed:#010x} (in {v:x?})"))
                    }
                }),
                Check2::Lanes(f) => (0..LANES).try_for_each(|l| {
                    let want = f(&r, l);
                    for (k, want) in want.into_iter().enumerate() {
                        let got = word(&out, 16 * l + 4 * k);
                        let Some(w) = want else { continue };
                        let ok = if f16.contains(&c.name) { f16_same(got, w) } else { same_bits(got, w) };
                        if !ok {
                            return Err(format!(
                                "lane {l} word {k}: got {got:#010x}, want {w:#010x} (in {:x?})",
                                r.lanes[l]
                            ));
                        }
                    }
                    Ok(())
                }),
            };
            if let Err(e) = res {
                fails.push(format!("{} (seed {seed:#x}): {e}", c.name));
                break;
            }
        }
    }
    fails
}

#[test]
fn xbox_intrinsics_reference() {
    let Some(t) = tools() else {
        eprintln!("SKIP: wine, the GDKX dxc or the patched dxil-spirv is not available");
        return;
    };
    let intrinsics = build(
        &t,
        "intrinsics.hlsl",
        &[],
        &["--root-constant", "0", "0", "0", "4"],
    )
    .unwrap_or_else(|e| panic!("{e}"));
    let typed = build(
        &t,
        "typed16.hlsl",
        &["-enable-16bit-types"],
        &[
            "--ssbo-uav",
            "--root-descriptor",
            "uav",
            "0",
            "0",
            "--root-descriptor",
            "uav",
            "0",
            "1",
        ],
    )
    .unwrap_or_else(|e| panic!("{e}"));
    if std::env::var_os("VISPOT_OPS_CPU_ONLY").is_some() {
        eprintln!("SKIP GPU: VISPOT_OPS_CPU_ONLY");
        return;
    }
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP GPU: no Vulkan device");
        return;
    };
    eprintln!("GPU: {}", gpu.name);
    let n = intrinsic_cases().len() + typed_cases().len();
    let mut fails = run_cases(&gpu, &intrinsics, intrinsic_cases(), &[]);
    fails.extend(run_cases(
        &gpu,
        &typed,
        typed_cases(),
        &["V_PK_MIN_F16 / V_PK_MAX_F16"],
    ));
    eprintln!(
        "{} cases x {} seeds, {} failing",
        n,
        SEEDS.len(),
        fails.len()
    );
    assert!(fails.is_empty(), "{}", fails.join("\n"));
}

/// Thread-dimension dispatches: `ceil(n / group)` groups, and the guard keeps
/// threads at or past the limit from running (0 = unbounded). The limit is
/// the harness's `PC_THREAD_LIMIT` (push word 32), mapped to the reserved
/// root-constant register (space 0x56495350, b0).
#[test]
fn xbox_thread_limit_guard() {
    let Some(t) = tools() else {
        eprintln!("SKIP: wine, the GDKX dxc or the patched dxil-spirv is not available");
        return;
    };
    let limit_word = (vispot_rdna2::abi::PC_THREAD_LIMIT / 4).to_string();
    let m = build(
        &t,
        "guard.hlsl",
        &[],
        &[
            "--root-constant",
            "0",
            "0",
            "0",
            "4",
            "--root-constant",
            "1447646032",
            "0",
            &limit_word,
            "3",
        ],
    )
    .unwrap_or_else(|e| panic!("{e}"));
    let m = Emitted {
        local_size: [32, 2, 1],
        group_size: [32, 2, 1],
        ..m
    };
    if std::env::var_os("VISPOT_OPS_CPU_ONLY").is_some() {
        return;
    }
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP GPU: no Vulkan device");
        return;
    };
    // (thread counts; [0; 3] = unbounded over the groups' full extent).
    let shapes: [([u32; 3], [u32; 3]); 6] = [
        ([64, 4, 1], [64, 4, 1]),
        ([70, 3, 1], [70, 3, 1]),
        ([1, 1, 1], [1, 1, 1]),
        ([33, 1, 1], [33, 1, 1]),
        ([96, 2, 1], [0, 0, 0]),
        ([31, 5, 1], [31, 5, 1]),
    ];
    let mut fails = Vec::new();
    for test in 0..2u32 {
        for (threads, limit) in shapes {
            let groups = [threads[0].div_ceil(32), threads[1].div_ceil(2), 1];
            let width = groups[0] * 32;
            let mut input = vec![0u8; 64];
            input[0..4].copy_from_slice(&test.to_le_bytes());
            input[4..8].copy_from_slice(&width.to_le_bytes());
            let out = match gpu.run_dispatch(&m, &input, groups, limit) {
                Ok(o) => o,
                Err(e) => {
                    fails.push(format!("test {test} {threads:?}: {e}"));
                    continue;
                }
            };
            let lim = |k: usize| if limit[k] == 0 { u32::MAX } else { limit[k] };
            for y in 0..groups[1] * 2 {
                for x in 0..width {
                    let idx = (y * width + x) as usize;
                    let alive = x < lim(0) && y < lim(1);
                    let want = if !alive {
                        0
                    } else if test == 0 {
                        idx as u32 + 1
                    } else {
                        // Live threads in this thread's group.
                        let (gx, gy) = (x / 32 * 32, y / 2 * 2);
                        let cx = (gx..gx + 32).filter(|&v| v < lim(0)).count() as u32;
                        let cy = (gy..gy + 2).filter(|&v| v < lim(1)).count() as u32;
                        cx * cy
                    };
                    let got = word(&out, 4 * idx);
                    if got != want {
                        fails.push(format!(
                            "test {test} {threads:?} thread ({x}, {y}): got {got}, want {want}"
                        ));
                        break;
                    }
                }
            }
        }
    }
    assert!(fails.is_empty(), "{}", fails.join("\n"));
}

/// Raw-address intrinsics through the title VA map (translator ABI 11,
/// "Builder VA-map interface"): the control cell is the hidden root SRV
/// (t0, space 0x56535054), the third root descriptor here (push byte 16).
/// See `vamap.hlsl`.
#[test]
fn xbox_title_va_map() {
    let Some(t) = tools() else {
        eprintln!("SKIP: wine, the GDKX dxc or the patched dxil-spirv is not available");
        return;
    };
    let m = build(
        &t,
        "vamap.hlsl",
        &[],
        &[
            "--ssbo-uav",
            "--root-descriptor",
            "uav",
            "0",
            "0",
            "--root-descriptor",
            "uav",
            "0",
            "1",
            "--root-descriptor",
            "srv",
            "1448300628",
            "0",
        ],
    )
    .unwrap_or_else(|e| panic!("{e}"));
    if std::env::var_os("VISPOT_OPS_CPU_ONLY").is_some() {
        return;
    }
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP GPU: no Vulkan device");
        return;
    };
    const T0: u64 = 0x7f00_0000_0000;
    let ranges = [
        (T0, T0 + 0x200, 0),
        (T0 + 0x1000, T0 + 0x1200, 0x200),
        (T0 + 0x3000, T0 + 0x3100, 0x400),
    ];
    let a = |k: u32| 0xa000_0000 + k; // R0 word k
    let b = |k: u32| 0xb000_0000 + k; // R1 word k
    const INIT: u32 = 0x7000;
    const MISS: usize = 0x800; // miss record in the output buffer
    let mut fails = Vec::new();
    for test in 0..2u32 {
        let mut input = vec![0u8; 0x600];
        for k in 1..0x80u32 {
            input[4 * k as usize..][..4].copy_from_slice(&a(k).to_le_bytes());
        }
        for k in 0..0x80u32 {
            input[0x200 + 4 * k as usize..][..4].copy_from_slice(&b(k).to_le_bytes());
        }
        input[0..4].copy_from_slice(&test.to_le_bytes());
        input[0x400..0x404].copy_from_slice(&INIT.to_le_bytes());
        let out = match gpu.run_with_va_map_at(
            &m,
            &input,
            [1, 1, 1],
            [0; 3],
            &ranges,
            16,
            Some(MISS as u64),
        ) {
            Ok(o) => o,
            Err(e) => {
                fails.push(format!("test {test}: GPU: {e}"));
                continue;
            }
        };
        let mut olds = Vec::new();
        for l in 0..LANES as u32 {
            let got: [u32; 4] = std::array::from_fn(|k| word(&out, 16 * l as usize + 4 * k));
            let want: [Option<u32>; 4] = if test == 0 {
                let even = l & 1 == 0;
                [
                    Some(a(1 + l)),
                    Some(b(2 * l + 1)),
                    Some(if even { a(126) } else { 0 }),
                    Some(if even { a(127) } else { 0 }),
                ]
            } else {
                olds.push(got[2]);
                let y = [0xeeee_0000, 0xffff_0000, a(126), a(127)][(l & 3) as usize];
                [Some(l + 0x100), Some(y), None, Some(INIT + LANES as u32)]
            };
            for k in 0..4 {
                if let Some(w) = want[k]
                    && got[k] != w
                {
                    fails.push(format!(
                        "test {test} lane {l} word {k}: got {:#010x}, want {w:#010x}",
                        got[k]
                    ));
                }
            }
        }
        // Misses per invocation: test 0 = 4 (odd lanes' straddling x2 load, the
        // gap load, two scalar loads), even lanes 3; test 1 = 2 (gap store,
        // gap atomic) + lane 1's straddling store.
        let misses = if test == 0 {
            16 * 4 + 16 * 3
        } else {
            2 * LANES as u32 + 1
        };
        let rec = (word(&out, MISS), word(&out, MISS + 4));
        let va = word(&out, MISS + 8) as u64 | (word(&out, MISS + 12) as u64) << 32;
        let gap = |va: u64| {
            !ranges.iter().any(|&(lo, hi, _)| va >= lo && va < hi) || va + rec.1 as u64 > T0 + 0x200
        };
        if rec.0 != misses || rec.1 == 0 || rec.1 > 8 || !gap(va) {
            fails.push(format!(
                "test {test}: miss record {rec:x?} va {va:#x}, want {misses} misses"
            ));
        }
        if test == 1 {
            olds.sort_unstable();
            if olds != (INIT..INIT + LANES as u32).collect::<Vec<_>>() {
                fails.push(format!("atomic pre-values {olds:x?}"));
            }
        }
    }
    assert!(fails.is_empty(), "{}", fails.join("\n"));
}
