//! Spec-driven conformance tests for the RDNA2 (gfx1030) translator.
//!
//! The per-opcode tests in `gpu_ops.rs` grew from instruction patterns seen
//! in title shaders. This suite instead walks the instruction classes the
//! translator accepts (see `tests/isa_census.rs`) and derives cases from the
//! documented GFX10 / RDNA2 semantics: edge values (signed/unsigned
//! overflow, shift amounts >= 32, NaN/Inf, denormals under the title's
//! FLOAT_MODE 0xc0 = fp32 flush), operand and output modifiers (abs, neg,
//! clamp, omod), SCC/VCC results, EXEC masks and inactive lanes in wave32
//! and wave64, DPP bound_ctrl/row_mask, out-of-range buffer and LDS
//! accesses (OOB_SELECT modes), typed buffer formats and scalar buffer
//! ranges.
//!
//! Every reference below is written from the ISA text in this file, not from
//! the crate's code. Each case runs through the shared harness
//! (`ops_harness`): reference vs CPU interpreter, and interpreter vs the
//! translated SPIR-V on the GPU. Where the documentation leaves a result
//! open (noted per case) the reference is `None` and only the interpreter
//! and the GPU are compared.
//!
//! Run (GPU legs need the run lock):
//! `flock -w 3600 .cache/run/run.lock cargo test -p vispot-rdna2 --test isa_conformance -- --nocapture`
//! `VISPOT_CONF_CASE=<substring>` selects cases; `VISPOT_OPS_CPU_ONLY=1`
//! skips the GPU.

// The unordered compares are written as the ISA states them (NGE = !(a >= b)).
#![allow(clippy::neg_cmp_op_on_partial_ord)]

mod ops_harness;

use ops_harness::*;
use std::rc::Rc;

fn leak(s: String) -> &'static str {
    Box::leak(s.into_boxed_str())
}

type Out = [Option<u32>; 8];
/// Reference of one VALU op: lane inputs v1..v8 -> result.
type OpRef = fn(&[u32; 8]) -> Option<u32>;
/// Reference of one scalar op: (inputs, SCC in) -> (s32, s33, SCC out).
type SOpRef = fn(&[u32; 8], bool) -> (Option<u32>, Option<u32>, Option<bool>);

// ------------------------------------------------------------ value pools
/// Integer edge values: zero, small, shift boundaries, sign boundaries.
const INT: &[u32] = &[
    0,
    1,
    2,
    3,
    31,
    32,
    33,
    63,
    64,
    0x7f,
    0x80,
    0xff,
    0x7fff,
    0x8000,
    0xffff,
    0x1_0000,
    0x7fff_ffff,
    0x8000_0000,
    0x8000_0001,
    0xffff_fffe,
    0xffff_ffff,
    0x1234_5678,
    0xdead_beef,
    0x00ff_ff00,
];

/// f32 edge values: signed zeros, denormals, min normal, max finite,
/// infinities, quiet/signalling NaNs, conversion boundaries, ties.
const F32: &[u32] = &[
    0x0000_0000, // +0
    0x8000_0000, // -0
    0x3f80_0000, // 1
    0xbf80_0000, // -1
    0x3f00_0000, // 0.5
    0xbf00_0000, // -0.5
    0x3fc0_0000, // 1.5
    0xc020_0000, // -2.5
    0x4040_0000, // 3
    0x0000_0001, // min denormal
    0x807f_ffff, // -max denormal
    0x0080_0000, // min normal
    0x8080_0000, // -min normal
    0x7f7f_ffff, // max
    0xff7f_ffff, // -max
    0x7f80_0000, // +inf
    0xff80_0000, // -inf
    0x7fc0_0000, // qNaN
    0xffc0_0001, // -qNaN
    0x7f80_0001, // sNaN
    0x4f00_0000, // 2^31
    0xcf00_0001, // -(2^31 + 256)
    0x4f80_0000, // 2^32
    0x3eff_ffff, // 0.49999997
    0x4b00_0001, // 2^23 + 1
    0x3e2a_aaab, // 1/6
    0xc2c8_0000, // -100
    0x42fe_0000, // 127
    0x3dcc_cccd, // 0.1
    0x4049_0fdb, // pi
];

/// f16 values, paired into dwords by `f16_pool`.
const F16: &[u16] = &[
    0x0000, 0x8000, 0x3c00, 0xbc00, 0x3800, 0x0001, 0x03ff, 0x8200, 0x0400, 0x7bff, 0x7c00, 0xfc00,
    0x7e00, 0x7c01, 0x4248, 0xc500, 0x5640, 0x3555,
];

fn f16_pool() -> &'static [u32] {
    let mut v = vec![];
    for (i, &a) in F16.iter().enumerate() {
        for (j, &b) in F16.iter().enumerate() {
            if (i * 7 + j * 3) % 4 == 0 {
                v.push(a as u32 | (b as u32) << 16);
            }
        }
    }
    Box::leak(v.into_boxed_slice())
}

// ------------------------------------------------------------ fp helpers
/// FLOAT_MODE 0xc0: fp32 denormals flushed on input and output (sign kept).
fn ftz(x: u32) -> u32 {
    if x & 0x7f80_0000 == 0 {
        x & 0x8000_0000
    } else {
        x
    }
}
fn fin(x: u32) -> f32 {
    f32::from_bits(ftz(x))
}
fn fout(y: f32) -> u32 {
    ftz(y.to_bits())
}
/// Canonical quiet NaN for results the ISA leaves as "a NaN" (the F32 check
/// accepts any NaN).
const QNAN: u32 = 0x7fc0_0000;

fn h2f(h: u16) -> f32 {
    let s = (h as u32 & 0x8000) << 16;
    let e = (h >> 10 & 0x1f) as i32;
    let m = (h & 0x3ff) as u32;
    let bits = match (e, m) {
        (0, 0) => s,
        (0, _) => {
            // Denormal: value m * 2^-24.
            return f32::from_bits(s)
                + (m as f32) * 2f32.powi(-24) * if s != 0 { -1.0 } else { 1.0 }
                - f32::from_bits(s);
        }
        (31, 0) => s | 0x7f80_0000,
        (31, _) => s | 0x7fc0_0000 | m << 13,
        _ => s | ((e - 15 + 127) as u32) << 23 | m << 13,
    };
    f32::from_bits(bits)
}

/// f32 -> f16, round to nearest even (rtz = round toward zero), f16
/// denormals kept (FLOAT_MODE f16 denormals enabled).
fn f2h(x: f32, rtz: bool) -> u16 {
    let b = x.to_bits();
    let s = (b >> 16 & 0x8000) as u16;
    if x.is_nan() {
        return s | 0x7e00 | ((b >> 13) & 0x1ff) as u16;
    }
    let a = x.abs();
    if a.is_infinite() {
        return s | 0x7c00;
    }
    // Scale to an integer number of f16 ulps at the value's exponent.
    let e = if a == 0.0 {
        -24
    } else {
        (a.log2().floor() as i32).max(-14)
    };
    let ulp = 2f64.powi(e - 10);
    let q = a as f64 / ulp;
    let mut n = if rtz {
        q.trunc()
    } else {
        let r = q.round();
        if (q - q.trunc() - 0.5).abs() < 1e-300 && r % 2.0 != 0.0 {
            r - 1.0
        } else {
            r
        }
    };
    let mut e = e;
    if n >= 2048.0 {
        n /= 2.0;
        e += 1;
    }
    if e > 15 {
        return s | if rtz { 0x7bff } else { 0x7c00 };
    }
    let n = n as u32;
    if n < 1024 {
        // Denormal (e == -14).
        return s | n as u16;
    }
    s | (((e + 15) as u32) << 10 | (n & 0x3ff)) as u16
}

// --------------------------------------------------------------- builders
/// One operation of a table-driven case: assembly with `{d}` = output VGPR,
/// and its reference on the lane inputs v1..v8 (`None` = not specified).
struct Op {
    asm: &'static str,
    f: OpRef,
    /// Inputs for which the GPU may differ from the ISA (driver-defined
    /// behaviour, see `FTZ_DRIVER`).
    known: fn(&[u32; 8]) -> bool,
}

/// Zero or denormal (flushes to a zero under FLOAT_MODE 0xc0).
fn zd(x: u32) -> bool {
    x & 0x7f80_0000 == 0
}
/// Denormal.
fn dn(x: u32) -> bool {
    zd(x) && x & 0x7fff_ffff != 0
}
/// `DenormFlushToZero` is applied by the driver only to arithmetic: floor,
/// ceil, trunc, rndne, fract, min/max/med3, float->int conversions and ldexp
/// see a denormal input unflushed on the GPU (RDNA2 flushes it). Known
/// divergence, inputs v1.
fn ftz_driver1(v: &[u32; 8]) -> bool {
    dn(v[0])
}
/// Min/max family: an unflushed denormal input, or two zero-class inputs
/// (the order of -0 and +0 is not specified), inputs v1..v3.
fn ftz_driver_minmax(v: &[u32; 8]) -> bool {
    v[..3].iter().any(|&x| dn(x)) || v[..3].iter().filter(|&&x| zd(x)).count() >= 2
}

/// Up to eight ops, one output VGPR each (v10..v17).
fn valu(name: &str, ops: Vec<Op>, pool: &'static [u32], check: Check, ftz32: bool) -> Vec<Case> {
    ops.chunks(8)
        .enumerate()
        .map(|(g, chunk)| {
            let mut body = String::new();
            for (k, op) in chunk.iter().enumerate() {
                body.push_str(&op.asm.replace("{d}", &format!("v{}", 10 + k)));
                body.push('\n');
            }
            let fs: Vec<OpRef> = chunk.iter().map(|o| o.f).collect();
            let ks: Vec<fn(&[u32; 8]) -> bool> = chunk.iter().map(|o| o.known).collect();
            Case {
                name: leak(format!("{name} #{g}")),
                body: leak(body),
                check,
                pool: Some(pool),
                ftz: ftz32,
                dynref: Some(Rc::new(move |lv, _, _| {
                    lv.iter()
                        .map(|v| {
                            let mut o: Out = v.map(Some);
                            for (k, f) in fs.iter().enumerate() {
                                o[k] = f(v);
                            }
                            o
                        })
                        .collect()
                })),
                gpu_known: Some(Rc::new(move |v, k| ks.get(k).is_some_and(|f| f(v)))),
                ..Default::default()
            }
        })
        .collect()
}

/// A scalar operation run once per lane: a scalar loop reads lane l's
/// v1..v5 into s30, s31, s34, s35, s38 (SCC in = v5 bit 0), runs the op, and
/// writes s32 / s33 / SCC back into lane l. 32-bit ops: a = s30, b = s31;
/// 64-bit ops: a = s[30:31], b = s[34:35]. s32/s33 start as 0x5a5a5a5a /
/// 0xa5a5a5a5.
struct SOp {
    asm: &'static str,
    /// (inputs v1..v8, SCC in) -> (s32, s33, SCC out).
    f: SOpRef,
}

const S32_INIT: u32 = 0x5a5a_5a5a;
const S33_INIT: u32 = 0xa5a5_a5a5;

/// `wide`: two ops per case with s32, s33 and SCC each; else four ops with
/// s32 and SCC.
fn salu(name: &str, ops: Vec<SOp>, pool: &'static [u32], wide: bool) -> Vec<Case> {
    let per = if wide { 2 } else { 4 };
    ops.chunks(per)
        .enumerate()
        .map(|(g, chunk)| {
            let mut body = String::from(
                "
  s_mov_b32 s60, 0
.Lloop:
  v_readlane_b32 s30, v1, s60
  v_readlane_b32 s31, v2, s60
  v_readlane_b32 s34, v3, s60
  v_readlane_b32 s35, v4, s60
  v_readlane_b32 s38, v5, s60
",
            );
            for (k, op) in chunk.iter().enumerate() {
                let (r0, r1, rs) = if wide {
                    (10 + 2 * k, Some(11 + 2 * k), 14 + k)
                } else {
                    (10 + k, None, 14 + k)
                };
                body.push_str(&format!(
                    "  s_mov_b32 s32, 0x{S32_INIT:x}\n  s_mov_b32 s33, 0x{S33_INIT:x}\n  s_bitcmp1_b32 s38, 0\n{}\n  s_cselect_b32 s36, 1, 0\n  v_writelane_b32 v{r0}, s32, s60\n",
                    op.asm
                ));
                if let Some(r1) = r1 {
                    body.push_str(&format!("  v_writelane_b32 v{r1}, s33, s60\n"));
                }
                body.push_str(&format!("  v_writelane_b32 v{rs}, s36, s60\n"));
            }
            body.push_str(
                "  s_add_u32 s60, s60, 1
  s_cmp_lg_u32 s60, WAVESIZE
  s_cbranch_scc1 .Lloop
",
            );
            let fs: Vec<_> = chunk.iter().map(|o| o.f).collect();
            Case {
                name: leak(format!("{name} #{g}")),
                body: leak(body),
                pool: Some(pool),
                dynref: Some(Rc::new(move |lv, _, _| {
                    lv.iter()
                        .map(|v| {
                            let mut o: Out = v.map(Some);
                            for (k, f) in fs.iter().enumerate() {
                                let (a, b, s) = f(v, v[4] & 1 != 0);
                                if wide {
                                    o[2 * k] = a;
                                    o[2 * k + 1] = b;
                                } else {
                                    o[k] = a;
                                }
                                o[4 + k] = s.map(|s| s as u32);
                            }
                            o
                        })
                        .collect()
                })),
                ..Default::default()
            }
        })
        .collect()
}

macro_rules! sop {
    ($asm:expr, |$v:ident, $c:ident| $body:expr) => {
        SOp {
            asm: $asm,
            f: |$v, $c| $body,
        }
    };
}
macro_rules! op {
    ($asm:expr, |$v:ident| $body:expr) => {
        Op {
            asm: $asm,
            f: |$v| $body,
            known: |_| false,
        }
    };
    ($asm:expr, known $k:expr, |$v:ident| $body:expr) => {
        Op {
            asm: $asm,
            f: |$v| $body,
            known: $k,
        }
    };
}

fn r32(r: u32, scc: bool) -> (Option<u32>, Option<u32>, Option<bool>) {
    (Some(r), None, Some(scc))
}
fn r32k(r: u32, c: bool) -> (Option<u32>, Option<u32>, Option<bool>) {
    // SCC unchanged: the SCC-in value.
    (Some(r), None, Some(c))
}
fn rscc(scc: bool) -> (Option<u32>, Option<u32>, Option<bool>) {
    (Some(S32_INIT), None, Some(scc))
}
fn r64(r: u64, scc: Option<bool>) -> (Option<u32>, Option<u32>, Option<bool>) {
    (Some(r as u32), Some((r >> 32) as u32), scc)
}
fn a64(v: &[u32; 8]) -> u64 {
    v[0] as u64 | (v[1] as u64) << 32
}
fn b64(v: &[u32; 8]) -> u64 {
    v[2] as u64 | (v[3] as u64) << 32
}
fn sovf_add(a: u32, b: u32) -> bool {
    (a as i32).checked_add(b as i32).is_none()
}
fn sovf_sub(a: u32, b: u32) -> bool {
    (a as i32).checked_sub(b as i32).is_none()
}
fn clz(x: u32) -> u32 {
    if x == 0 { u32::MAX } else { x.leading_zeros() }
}
fn ctz(x: u32) -> u32 {
    if x == 0 { u32::MAX } else { x.trailing_zeros() }
}
/// S_FLBIT_I32 / V_FFBH_I32: leading bits equal to the sign bit; -1 for 0/-1.
fn flbit_i(x: u32) -> u32 {
    clz(if (x as i32) < 0 { !x } else { x })
}
/// S_BFE: offset S1[4:0], width S1[22:16]. Widths >= 32 are not specified
/// (the pseudo-code shifts by the width).
fn s_bfe(a: u32, b: u32, signed: bool) -> Option<u32> {
    let (off, w) = (b & 31, b >> 16 & 0x7f);
    if w >= 32 {
        return None;
    }
    if w == 0 {
        return Some(0);
    }
    // Arithmetic shift for the signed form (S0.i >> offset), then the field
    // is sign-extended from bit w-1.
    let x = if signed {
        ((a as i32) >> off) as u32
    } else {
        a >> off
    };
    let x = x & ((1u32 << w) - 1);
    Some(if signed {
        (((x << (32 - w)) as i32) >> (32 - w)) as u32
    } else {
        x
    })
}

// ----------------------------------------------------------- SALU cases
fn salu_cases() -> Vec<Case> {
    let mut v = vec![];
    v.extend(salu(
        "SOP2 add/sub carry and overflow",
        vec![
            sop!("  s_add_u32 s32, s30, s31", |v, _c| {
                let (r, c) = v[0].overflowing_add(v[1]);
                r32(r, c)
            }),
            sop!("  s_sub_u32 s32, s30, s31", |v, _c| {
                let (r, c) = v[0].overflowing_sub(v[1]);
                r32(r, c)
            }),
            sop!("  s_add_i32 s32, s30, s31", |v, _c| r32(
                v[0].wrapping_add(v[1]),
                sovf_add(v[0], v[1])
            )),
            sop!("  s_sub_i32 s32, s30, s31", |v, _c| r32(
                v[0].wrapping_sub(v[1]),
                sovf_sub(v[0], v[1])
            )),
            sop!("  s_addc_u32 s32, s30, s31", |v, c| {
                let s = v[0] as u64 + v[1] as u64 + c as u64;
                r32(s as u32, s >> 32 != 0)
            }),
            sop!("  s_subb_u32 s32, s30, s31", |v, c| {
                let r = v[0].wrapping_sub(v[1]).wrapping_sub(c as u32);
                r32(r, (v[0] as u64) < v[1] as u64 + c as u64)
            }),
            sop!("  s_absdiff_i32 s32, s30, s31", |v, _c| {
                let r = (v[0] as i32).wrapping_sub(v[1] as i32).wrapping_abs() as u32;
                r32(r, r != 0)
            }),
            sop!("  s_mul_i32 s32, s30, s31", |v, c| r32k(
                v[0].wrapping_mul(v[1]),
                c
            )),
            sop!("  s_mul_hi_u32 s32, s30, s31", |v, c| r32k(
                ((v[0] as u64 * v[1] as u64) >> 32) as u32,
                c
            )),
            sop!("  s_cselect_b32 s32, s30, s31", |v, c| r32k(
                if c { v[0] } else { v[1] },
                c
            )),
            // SCC = 1 when S0 is the chosen value (ties choose S1).
            sop!("  s_min_i32 s32, s30, s31", |v, _c| {
                let s0 = (v[0] as i32) < v[1] as i32;
                r32(if s0 { v[0] } else { v[1] }, s0)
            }),
            sop!("  s_max_i32 s32, s30, s31", |v, _c| {
                let s0 = (v[0] as i32) > v[1] as i32;
                r32(if s0 { v[0] } else { v[1] }, s0)
            }),
            sop!("  s_min_u32 s32, s30, s31", |v, _c| {
                let s0 = v[0] < v[1];
                r32(if s0 { v[0] } else { v[1] }, s0)
            }),
            sop!("  s_max_u32 s32, s30, s31", |v, _c| {
                let s0 = v[0] > v[1];
                r32(if s0 { v[0] } else { v[1] }, s0)
            }),
            sop!("  s_lshl1_add_u32 s32, s30, s31", |v, _c| {
                let s = ((v[0] as u64) << 1) + v[1] as u64;
                // SCC from the 64-bit sum; only checked when no bits are
                // shifted out (the shifted-out bits' role is not specified).
                (
                    Some(s as u32),
                    None,
                    (v[0] >> 31 == 0).then_some(s >> 32 != 0),
                )
            }),
            sop!("  s_lshl4_add_u32 s32, s30, s31", |v, _c| {
                let s = ((v[0] as u64) << 4) + v[1] as u64;
                (
                    Some(s as u32),
                    None,
                    (v[0] >> 28 == 0).then_some(s >> 32 != 0),
                )
            }),
        ],
        INT,
        false,
    ));
    v.extend(salu(
        "SOP2 bitwise, shifts, fields, packs",
        vec![
            sop!("  s_and_b32 s32, s30, s31", |v, _c| {
                let r = v[0] & v[1];
                r32(r, r != 0)
            }),
            sop!("  s_or_b32 s32, s30, s31", |v, _c| {
                let r = v[0] | v[1];
                r32(r, r != 0)
            }),
            sop!("  s_xor_b32 s32, s30, s31", |v, _c| {
                let r = v[0] ^ v[1];
                r32(r, r != 0)
            }),
            sop!("  s_andn2_b32 s32, s30, s31", |v, _c| {
                let r = v[0] & !v[1];
                r32(r, r != 0)
            }),
            sop!("  s_orn2_b32 s32, s30, s31", |v, _c| {
                let r = v[0] | !v[1];
                r32(r, r != 0)
            }),
            sop!("  s_nand_b32 s32, s30, s31", |v, _c| {
                let r = !(v[0] & v[1]);
                r32(r, r != 0)
            }),
            sop!("  s_nor_b32 s32, s30, s31", |v, _c| {
                let r = !(v[0] | v[1]);
                r32(r, r != 0)
            }),
            sop!("  s_xnor_b32 s32, s30, s31", |v, _c| {
                let r = !(v[0] ^ v[1]);
                r32(r, r != 0)
            }),
            // Shift amounts use S1[4:0] only.
            sop!("  s_lshl_b32 s32, s30, s31", |v, _c| {
                let r = v[0] << (v[1] & 31);
                r32(r, r != 0)
            }),
            sop!("  s_lshr_b32 s32, s30, s31", |v, _c| {
                let r = v[0] >> (v[1] & 31);
                r32(r, r != 0)
            }),
            sop!("  s_ashr_i32 s32, s30, s31", |v, _c| {
                let r = ((v[0] as i32) >> (v[1] & 31)) as u32;
                r32(r, r != 0)
            }),
            sop!("  s_bfm_b32 s32, s30, s31", |v, c| r32k(
                ((1u64 << (v[0] & 31)) as u32).wrapping_sub(1) << (v[1] & 31),
                c
            )),
            sop!("  s_bfe_u32 s32, s30, s31", |v, _c| {
                let r = s_bfe(v[0], v[1], false);
                (r, None, r.map(|r| r != 0))
            }),
            sop!("  s_bfe_i32 s32, s30, s31", |v, _c| {
                let r = s_bfe(v[0], v[1], true);
                (r, None, r.map(|r| r != 0))
            }),
            sop!("  s_pack_ll_b32_b16 s32, s30, s31", |v, c| r32k(
                v[0] & 0xffff | v[1] << 16,
                c
            )),
            sop!("  s_pack_lh_b32_b16 s32, s30, s31", |v, c| r32k(
                v[0] & 0xffff | v[1] & 0xffff_0000,
                c
            )),
            sop!("  s_pack_hh_b32_b16 s32, s30, s31", |v, c| r32k(
                v[0] >> 16 | v[1] & 0xffff_0000,
                c
            )),
            sop!("  s_mov_b32 s32, s31\n  s_bitset1_b32 s32, s30", |v, c| {
                r32k(v[1] | 1 << (v[0] & 31), c)
            }),
            sop!("  s_mov_b32 s32, s31\n  s_bitset0_b32 s32, s30", |v, c| {
                r32k(v[1] & !(1 << (v[0] & 31)), c)
            }),
            sop!("  s_mov_b32 s32, s31\n  s_cmovk_i32 s32, 0x8001", |v, c| {
                r32k(if c { 0xffff_8001 } else { v[1] }, c)
            }),
        ],
        INT,
        false,
    ));
    v.extend(salu(
        "SOP1 unary",
        vec![
            sop!("  s_not_b32 s32, s30", |v, _c| r32(!v[0], !v[0] != 0)),
            sop!("  s_brev_b32 s32, s30", |v, c| r32k(v[0].reverse_bits(), c)),
            sop!("  s_bcnt1_i32_b32 s32, s30", |v, _c| r32(
                v[0].count_ones(),
                v[0] != 0
            )),
            sop!("  s_ff1_i32_b32 s32, s30", |v, c| r32k(ctz(v[0]), c)),
            sop!("  s_flbit_i32_b32 s32, s30", |v, c| r32k(clz(v[0]), c)),
            sop!("  s_flbit_i32 s32, s30", |v, c| r32k(flbit_i(v[0]), c)),
            sop!("  s_sext_i32_i8 s32, s30", |v, c| r32k(
                v[0] as u8 as i8 as i32 as u32,
                c
            )),
            sop!("  s_sext_i32_i16 s32, s30", |v, c| r32k(
                v[0] as u16 as i16 as i32 as u32,
                c
            )),
            sop!("  s_abs_i32 s32, s30", |v, _c| {
                let r = (v[0] as i32).wrapping_abs() as u32;
                r32(r, r != 0)
            }),
            sop!("  s_wqm_b32 s32, s30", |v, _c| {
                let r = (0..8).fold(0u32, |r, q| {
                    r | if v[0] >> (4 * q) & 0xf != 0 {
                        0xf << (4 * q)
                    } else {
                        0
                    }
                });
                r32(r, r != 0)
            }),
            sop!("  s_movk_i32 s32, 0x8000", |_v, c| r32k(0xffff_8000, c)),
            sop!("  s_mov_b32 s32, s30\n  s_addk_i32 s32, 0x8000", |v, _c| {
                r32(v[0].wrapping_add(0xffff_8000), sovf_add(v[0], 0xffff_8000))
            }),
            sop!("  s_mov_b32 s32, s30\n  s_addk_i32 s32, 0x7fff", |v, _c| {
                r32(v[0].wrapping_add(0x7fff), sovf_add(v[0], 0x7fff))
            }),
            sop!("  s_mov_b32 s32, s30\n  s_mulk_i32 s32, 0xfffd", |v, c| {
                r32k(v[0].wrapping_mul(0xffff_fffd), c)
            }),
        ],
        INT,
        false,
    ));
    // SOPC / SOPK compares: SCC only.
    v.extend(salu(
        "SOPC compares",
        vec![
            sop!("  s_cmp_eq_i32 s30, s31", |v, _c| rscc(v[0] == v[1])),
            sop!("  s_cmp_lg_u32 s30, s31", |v, _c| rscc(v[0] != v[1])),
            sop!("  s_cmp_gt_i32 s30, s31", |v, _c| rscc(
                (v[0] as i32) > v[1] as i32
            )),
            sop!("  s_cmp_ge_u32 s30, s31", |v, _c| rscc(v[0] >= v[1])),
            sop!("  s_cmp_lt_i32 s30, s31", |v, _c| rscc(
                (v[0] as i32) < (v[1] as i32)
            )),
            sop!("  s_cmp_le_u32 s30, s31", |v, _c| rscc(v[0] <= v[1])),
            sop!("  s_cmp_gt_u32 s30, s31", |v, _c| rscc(v[0] > v[1])),
            sop!("  s_cmp_le_i32 s30, s31", |v, _c| rscc(
                v[0] as i32 <= v[1] as i32
            )),
            sop!("  s_bitcmp1_b32 s30, s31", |v, _c| rscc(
                v[0] >> (v[1] & 31) & 1 == 1
            )),
            sop!("  s_bitcmp0_b32 s30, s31", |v, _c| rscc(
                v[0] >> (v[1] & 31) & 1 == 0
            )),
            // SOPK: the u32 forms zero-extend SIMM16, the i32 forms sign-extend.
            sop!("  s_cmpk_eq_u32 s30, 0x8000", |v, _c| rscc(v[0] == 0x8000)),
            sop!("  s_cmpk_eq_i32 s30, 0x8000", |v, _c| rscc(
                v[0] == 0xffff_8000
            )),
            sop!("  s_cmpk_lt_u32 s30, 0xffff", |v, _c| rscc(v[0] < 0xffff)),
            sop!("  s_cmpk_lt_i32 s30, 0xffff", |v, _c| rscc(
                (v[0] as i32) < -1
            )),
            sop!("  s_cmpk_gt_i32 s30, 0x7fff", |v, _c| rscc(
                (v[0] as i32) > 0x7fff
            )),
            sop!("  s_cmpk_ge_u32 s30, 0x8000", |v, _c| rscc(v[0] >= 0x8000)),
        ],
        INT,
        false,
    ));
    v.extend(salu(
        "SOP 64-bit",
        vec![
            sop!("  s_and_b64 s[32:33], s[30:31], s[34:35]", |v, _c| {
                let r = a64(v) & b64(v);
                r64(r, Some(r != 0))
            }),
            sop!("  s_xnor_b64 s[32:33], s[30:31], s[34:35]", |v, _c| {
                let r = !(a64(v) ^ b64(v));
                r64(r, Some(r != 0))
            }),
            sop!("  s_orn2_b64 s[32:33], s[30:31], s[34:35]", |v, _c| {
                let r = a64(v) | !b64(v);
                r64(r, Some(r != 0))
            }),
            sop!("  s_nor_b64 s[32:33], s[30:31], s[34:35]", |v, _c| {
                let r = !(a64(v) | b64(v));
                r64(r, Some(r != 0))
            }),
            // 64-bit shifts use S1[5:0].
            sop!("  s_lshl_b64 s[32:33], s[30:31], s34", |v, _c| {
                let r = a64(v) << (v[2] & 63);
                r64(r, Some(r != 0))
            }),
            sop!("  s_lshr_b64 s[32:33], s[30:31], s34", |v, _c| {
                let r = a64(v) >> (v[2] & 63);
                r64(r, Some(r != 0))
            }),
            sop!("  s_ashr_i64 s[32:33], s[30:31], s34", |v, _c| {
                let r = ((a64(v) as i64) >> (v[2] & 63)) as u64;
                r64(r, Some(r != 0))
            }),
            sop!("  s_bfm_b64 s[32:33], s30, s34", |v, c| r64(
                (1u64 << (v[0] & 63)).wrapping_sub(1) << (v[2] & 63),
                Some(c)
            )),
            sop!("  s_not_b64 s[32:33], s[30:31]", |v, _c| r64(
                !a64(v),
                Some(!a64(v) != 0)
            )),
            sop!("  s_cselect_b64 s[32:33], s[30:31], s[34:35]", |v, c| r64(
                if c { a64(v) } else { b64(v) },
                Some(c)
            )),
            sop!("  s_bitcmp1_b64 s[30:31], s34", |v, _c| (
                Some(S32_INIT),
                Some(S33_INIT),
                Some(a64(v) >> (v[2] & 63) & 1 == 1)
            )),
            sop!("  s_bitcmp0_b64 s[30:31], s34", |v, _c| (
                Some(S32_INIT),
                Some(S33_INIT),
                Some(a64(v) >> (v[2] & 63) & 1 == 0)
            )),
            sop!("  s_cmp_eq_u64 s[30:31], s[34:35]", |v, _c| (
                Some(S32_INIT),
                Some(S33_INIT),
                Some(a64(v) == b64(v))
            )),
            sop!("  s_cmp_lg_u64 s[30:31], s[34:35]", |v, _c| (
                Some(S32_INIT),
                Some(S33_INIT),
                Some(a64(v) != b64(v))
            )),
            // The title's form (wave64 "lane mask empty" tests).
            sop!("  s_cmp_eq_u64 s[30:31], 0", |v, _c| (
                Some(S32_INIT),
                Some(S33_INIT),
                Some(a64(v) == 0)
            )),
            sop!("  s_cmp_lg_u64 s[30:31], 0", |v, _c| (
                Some(S32_INIT),
                Some(S33_INIT),
                Some(a64(v) != 0)
            )),
            sop!("  s_bcnt1_i32_b64 s32, s[30:31]", |v, _c| (
                Some(a64(v).count_ones()),
                Some(S33_INIT),
                Some(a64(v) != 0)
            )),
            sop!("  s_ff1_i32_b64 s32, s[30:31]", |v, c| (
                Some(if a64(v) == 0 {
                    u32::MAX
                } else {
                    a64(v).trailing_zeros()
                }),
                Some(S33_INIT),
                Some(c)
            )),
            sop!("  s_flbit_i32_i64 s32, s[30:31]", |v, c| {
                let x = a64(v);
                let y = if (x as i64) < 0 { !x } else { x };
                (
                    Some(if y == 0 { u32::MAX } else { y.leading_zeros() }),
                    Some(S33_INIT),
                    Some(c),
                )
            }),
            sop!("  s_wqm_b64 s[32:33], s[30:31]", |v, _c| {
                let x = a64(v);
                let r = (0..16).fold(0u64, |r, q| {
                    r | if x >> (4 * q) & 0xf != 0 {
                        0xf << (4 * q)
                    } else {
                        0
                    }
                });
                r64(r, Some(r != 0))
            }),
        ],
        INT,
        true,
    ));
    v
}

// ------------------------------------------------------- VALU int cases
fn valu_int_cases() -> Vec<Case> {
    let mut v = vec![];
    v.extend(valu(
        "VALU int add/sub, carries, clamp",
        vec![
            op!("  v_add_nc_u32 {d}, v1, v2", |v| Some(v[0].wrapping_add(v[1]))),
            // VOP3 clamp on integer adds saturates.
            op!("  v_add_nc_u32_e64 {d}, v1, v2 clamp", |v| Some(
                v[0].saturating_add(v[1])
            )),
            op!("  v_sub_nc_u32_e64 {d}, v1, v2 clamp", |v| Some(
                v[0].saturating_sub(v[1])
            )),
            op!("  v_add_co_u32 {d}, VCC, v1, v2", |v| Some(
                v[0].wrapping_add(v[1])
            )),
            op!(
                "  v_add_co_u32 v20, VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| Some(v[0].overflowing_add(v[1]).1 as u32)
            ),
            op!(
                "  v_and_b32 v20, 1, v3\n  v_cmp_ne_u32_e64 SM40, 0, v20\n  v_add_co_ci_u32_e64 {d}, SM42, v1, v2, SM40",
                |v| Some(v[0].wrapping_add(v[1]).wrapping_add(v[2] & 1))
            ),
            op!(
                "  v_and_b32 v20, 1, v3\n  v_cmp_ne_u32_e64 SM40, 0, v20\n  v_sub_co_ci_u32_e64 v21, SM42, v1, v2, SM40\n  v_cndmask_b32_e64 {d}, 0, 1, SM42",
                |v| Some(((v[0] as u64) < v[1] as u64 + (v[2] & 1) as u64) as u32)
            ),
            op!("  v_add_co_u32_e64 {d}, SM40, v1, v2 clamp", |v| Some(
                v[0].saturating_add(v[1])
            )),
        ],
        INT,
        Check::Exact,
        false,
    ));
    v.extend(valu(
        "VALU int multiply",
        vec![
            op!("  v_mul_lo_u32 {d}, v1, v2", |v| Some(
                v[0].wrapping_mul(v[1])
            )),
            op!("  v_mul_hi_u32 {d}, v1, v2", |v| Some(
                ((v[0] as u64 * v[1] as u64) >> 32) as u32
            )),
            op!("  v_mul_hi_i32 {d}, v1, v2", |v| Some(
                ((v[0] as i32 as i64 * v[1] as i32 as i64) >> 32) as u32
            )),
            op!("  v_mul_u32_u24 {d}, v1, v2", |v| Some(
                (v[0] & 0xff_ffff).wrapping_mul(v[1] & 0xff_ffff)
            )),
            op!("  v_mul_i32_i24 {d}, v1, v2", |v| {
                let s = |x: u32| ((x << 8) as i32 >> 8) as i64;
                Some((s(v[0]) * s(v[1])) as u32)
            }),
            op!("  v_mul_hi_u32_u24 {d}, v1, v2", |v| Some(
                (((v[0] & 0xff_ffff) as u64 * (v[1] & 0xff_ffff) as u64) >> 32) as u32
            )),
            op!("  v_mul_hi_i32_i24 {d}, v1, v2", |v| {
                let s = |x: u32| ((x << 8) as i32 >> 8) as i64;
                Some(((s(v[0]) * s(v[1])) >> 32) as u32)
            }),
            op!("  v_mad_i32_i24 {d}, v1, v2, v3", |v| {
                let s = |x: u32| ((x << 8) as i32 >> 8) as i64;
                Some((s(v[0]) * s(v[1])).wrapping_add(v[2] as i32 as i64) as u32)
            }),
            op!("  v_mad_u32_u24 {d}, v1, v2, v3", |v| Some(
                (v[0] & 0xff_ffff)
                    .wrapping_mul(v[1] & 0xff_ffff)
                    .wrapping_add(v[2])
            )),
            op!("  v_mad_u32_u16 {d}, v1, v2, v3", |v| Some(
                (v[0] & 0xffff)
                    .wrapping_mul(v[1] & 0xffff)
                    .wrapping_add(v[2])
            )),
            op!(
                "  v_mad_i32_i16 {d}, v1, v2, v3 op_sel:[1,0,0,0]",
                |v| Some(
                    ((v[0] >> 16) as u16 as i16 as i32)
                        .wrapping_mul(v[1] as u16 as i16 as i32)
                        .wrapping_add(v[2] as i32) as u32
                )
            ),
            op!(
                "  v_mad_u32_u16 {d}, v1, v2, v3 op_sel:[0,1,0,0]",
                |v| Some((v[0] & 0xffff).wrapping_mul(v[1] >> 16).wrapping_add(v[2]))
            ),
        ],
        INT,
        Check::Exact,
        false,
    ));
    v.extend(valu(
        "VALU int shifts",
        vec![
            // VOP2 shifts: amount in S0[4:0].
            op!("  v_lshlrev_b32 {d}, v1, v2", |v| Some(v[1] << (v[0] & 31))),
            op!("  v_lshrrev_b32 {d}, v1, v2", |v| Some(v[1] >> (v[0] & 31))),
            op!("  v_ashrrev_i32 {d}, v1, v2", |v| Some(
                ((v[1] as i32) >> (v[0] & 31)) as u32
            )),
            // 64-bit: amount in S0[5:0].
            op!(
                "  v_lshlrev_b64 v[20:21], v1, v[2:3]\n  v_mov_b32 {d}, v21",
                |v| {
                    let x = v[1] as u64 | (v[2] as u64) << 32;
                    Some(((x << (v[0] & 63)) >> 32) as u32)
                }
            ),
            op!(
                "  v_lshrrev_b64 v[20:21], v1, v[2:3]\n  v_mov_b32 {d}, v20",
                |v| {
                    let x = v[1] as u64 | (v[2] as u64) << 32;
                    Some((x >> (v[0] & 63)) as u32)
                }
            ),
            op!(
                "  v_ashrrev_i64 v[20:21], v1, v[2:3]\n  v_mov_b32 {d}, v21",
                |v| {
                    let x = v[1] as u64 | (v[2] as u64) << 32;
                    Some((((x as i64) >> (v[0] & 63)) >> 32) as u32)
                }
            ),
            // 16-bit: amount in S0[3:0]; the low half is specified.
            op!(
                "  v_lshlrev_b16 v20, v1, v2\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some((v[1] << (v[0] & 15)) & 0xffff)
            ),
            op!(
                "  v_ashrrev_i16 v20, v1, v2\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some(((v[1] as u16 as i16 >> (v[0] & 15)) as u16) as u32)
            ),
            op!("  v_lshl_add_u32 {d}, v1, v2, v3", |v| Some(
                (v[0] << (v[1] & 31)).wrapping_add(v[2])
            )),
            op!("  v_add_lshl_u32 {d}, v1, v2, v3", |v| Some(
                v[0].wrapping_add(v[1]) << (v[2] & 31)
            )),
            op!("  v_lshl_or_b32 {d}, v1, v2, v3", |v| Some(
                (v[0] << (v[1] & 31)) | v[2]
            )),
            op!(
                "  v_lshrrev_b16 v20, v1, v2\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some((v[1] & 0xffff) >> (v[0] & 15))
            ),
        ],
        INT,
        Check::Exact,
        false,
    ));
    v.extend(valu(
        "VALU int bitfields",
        vec![
            // V_BFE: offset S1[4:0], width S2[4:0]; offset + width > 32 is
            // not specified.
            op!("  v_bfe_u32 {d}, v1, v2, v3", |v| {
                let (o, w) = (v[1] & 31, v[2] & 31);
                (o + w <= 32).then(|| {
                    if w == 0 {
                        0
                    } else {
                        (v[0] >> o) & ((1u64 << w) - 1) as u32
                    }
                })
            }),
            op!("  v_bfe_i32 {d}, v1, v2, v3", |v| {
                let (o, w) = (v[1] & 31, v[2] & 31);
                (o + w <= 32).then(|| {
                    if w == 0 {
                        0
                    } else {
                        ((((v[0] >> o) << (32 - w)) as i32) >> (32 - w)) as u32
                    }
                })
            }),
            op!("  v_bfi_b32 {d}, v1, v2, v3", |v| Some(
                (v[0] & v[1]) | (!v[0] & v[2])
            )),
            op!("  v_bfm_b32 {d}, v1, v2", |v| Some(
                ((1u64 << (v[0] & 31)) as u32).wrapping_sub(1) << (v[1] & 31)
            )),
            op!("  v_alignbit_b32 {d}, v1, v2, v3", |v| Some(
                ((((v[0] as u64) << 32) | v[1] as u64) >> (v[2] & 31)) as u32
            )),
            op!("  v_alignbyte_b32 {d}, v1, v2, v3", |v| Some(
                ((((v[0] as u64) << 32) | v[1] as u64) >> (8 * (v[2] & 3))) as u32
            )),
            // V_PERM_B32: selector byte k picks a byte of {S0, S1} (0..7),
            // the sign of a 16-bit half (8..11), 0x00 (12) or 0xff (13..).
            op!("  v_perm_b32 {d}, v1, v2, v3", |v| {
                let x = (v[0] as u64) << 32 | v[1] as u64;
                let byte = |s: u32| -> u32 {
                    match s {
                        0..=7 => (x >> (8 * s)) as u32 & 0xff,
                        8..=11 => {
                            let bit = [15, 31, 47, 63][(s - 8) as usize];
                            if x >> bit & 1 != 0 { 0xff } else { 0 }
                        }
                        12 => 0,
                        _ => 0xff,
                    }
                };
                Some((0..4).fold(0, |r, k| r | byte(v[2] >> (8 * k) & 0xff) << (8 * k)))
            }),
            op!("  v_bcnt_u32_b32 {d}, v1, v2", |v| Some(
                v[0].count_ones().wrapping_add(v[1])
            )),
            op!("  v_ffbh_u32 {d}, v1", |v| Some(clz(v[0]))),
            op!("  v_ffbl_b32 {d}, v1", |v| Some(ctz(v[0]))),
            op!("  v_ffbh_i32 {d}, v1", |v| Some(flbit_i(v[0]))),
            op!("  v_bfrev_b32 {d}, v1", |v| Some(v[0].reverse_bits())),
            op!("  v_xad_u32 {d}, v1, v2, v3", |v| Some(
                (v[0] ^ v[1]).wrapping_add(v[2])
            )),
            op!("  v_and_or_b32 {d}, v1, v2, v3", |v| Some(
                (v[0] & v[1]) | v[2]
            )),
            op!("  v_xor3_b32 {d}, v1, v2, v3", |v| Some(v[0] ^ v[1] ^ v[2])),
            op!("  v_add3_u32 {d}, v1, v2, v3", |v| Some(
                v[0].wrapping_add(v[1]).wrapping_add(v[2])
            )),
        ],
        INT,
        Check::Exact,
        false,
    ));
    v.extend(valu(
        "VALU int min/max/med3/sad/pack",
        vec![
            op!("  v_min3_i32 {d}, v1, v2, v3", |v| Some(
                (v[0] as i32).min(v[1] as i32).min(v[2] as i32) as u32
            )),
            op!("  v_max3_u32 {d}, v1, v2, v3", |v| Some(
                v[0].max(v[1]).max(v[2])
            )),
            op!("  v_med3_i32 {d}, v1, v2, v3", |v| {
                let mut x = [v[0] as i32, v[1] as i32, v[2] as i32];
                x.sort();
                Some(x[1] as u32)
            }),
            op!("  v_med3_u32 {d}, v1, v2, v3", |v| {
                let mut x = [v[0], v[1], v[2]];
                x.sort();
                Some(x[1])
            }),
            op!("  v_sad_u32 {d}, v1, v2, v3", |v| Some(
                v[0].abs_diff(v[1]).wrapping_add(v[2])
            )),
            // V_CVT_PK_U16_U32 / I16_I32: saturate each source to 16 bits.
            op!("  v_cvt_pk_u16_u32 {d}, v1, v2", |v| Some(
                v[0].min(0xffff) | v[1].min(0xffff) << 16
            )),
            op!("  v_cvt_pk_i16_i32 {d}, v1, v2", |v| {
                let s = |x: u32| (x as i32).clamp(-32768, 32767) as u32 & 0xffff;
                Some(s(v[0]) | s(v[1]) << 16)
            }),
            op!("  v_min_i32 {d}, v1, v2", |v| Some(
                (v[0] as i32).min(v[1] as i32) as u32
            )),
            op!("  v_max_u32 {d}, v1, v2", |v| Some(v[0].max(v[1]))),
            op!("  v_min3_u32 {d}, v1, v2, v3", |v| Some(
                v[0].min(v[1]).min(v[2])
            )),
            op!("  v_max3_i32 {d}, v1, v2, v3", |v| Some(
                (v[0] as i32).max(v[1] as i32).max(v[2] as i32) as u32
            )),
            op!("  v_not_b32 {d}, v1", |v| Some(!v[0])),
        ],
        INT,
        Check::Exact,
        false,
    ));
    // VOPC integer compares (full EXEC): the lane's bit of the mask.
    v.extend(valu(
        "VOPC int compares",
        vec![
            op!(
                "  v_cmp_lt_i32 VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| Some(((v[0] as i32) < v[1] as i32) as u32)
            ),
            op!(
                "  v_cmp_ge_u32_e64 SM40, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, SM40",
                |v| { Some((v[0] >= v[1]) as u32) }
            ),
            op!(
                "  v_cmp_ne_i32 VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| Some((v[0] != v[1]) as u32)
            ),
            op!(
                "  v_cmp_t_u32 VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |_v| Some(1)
            ),
            op!(
                "  v_cmp_f_i32 VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |_v| Some(0)
            ),
            op!(
                "  v_cmp_lt_i64 VCC, v[1:2], v[3:4]\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| {
                    let a = (v[0] as u64 | (v[1] as u64) << 32) as i64;
                    let b = (v[2] as u64 | (v[3] as u64) << 32) as i64;
                    Some((a < b) as u32)
                }
            ),
            op!(
                "  v_cmp_gt_u64 VCC, v[1:2], v[3:4]\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| {
                    let a = v[0] as u64 | (v[1] as u64) << 32;
                    let b = v[2] as u64 | (v[3] as u64) << 32;
                    Some((a > b) as u32)
                }
            ),
            op!(
                "  v_cmp_lt_i16 VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| Some(((v[0] as u16 as i16) < v[1] as u16 as i16) as u32)
            ),
        ],
        INT,
        Check::Exact,
        false,
    ));
    v
}

// ----------------------------------------------------- VALU float cases
fn ff(f: impl Fn(f32, f32, f32) -> f32, v: &[u32; 8]) -> Option<u32> {
    Some(fout(f(fin(v[0]), fin(v[1]), fin(v[2]))))
}

/// Non-IEEE-mode min/max: a NaN operand yields the other operand. The order
/// of -0 and +0 is not specified.
fn fmin_nonieee(a: f32, b: f32) -> Option<f32> {
    if a == 0.0 && b == 0.0 && a.to_bits() != b.to_bits() {
        return None;
    }
    Some(if a.is_nan() {
        b
    } else if b.is_nan() || a < b {
        a
    } else {
        b
    })
}
fn fmax_nonieee(a: f32, b: f32) -> Option<f32> {
    if a == 0.0 && b == 0.0 && a.to_bits() != b.to_bits() {
        return None;
    }
    Some(if a.is_nan() {
        b
    } else if b.is_nan() || a > b {
        a
    } else {
        b
    })
}
/// The sin/cos input after the test's [-255, 255] clamp (NaN -> 255).
fn trig_in(x: u32) -> f32 {
    let a = fin(x);
    if a.is_nan() {
        255.0
    } else {
        a.clamp(-255.0, 255.0)
    }
}

/// Output modifier on an unflushed result; `None` when the result before
/// the modifier is a denormal.
fn omod(r: f32, m: f32) -> Option<u32> {
    (!r.is_subnormal()).then(|| fout(r * m))
}

/// Output clamp with DX10_CLAMP (title RSRC1): NaN -> 0, then [0, 1];
/// -0 -> +0 (D3D saturate).
fn clamp01(x: f32) -> f32 {
    if x.is_nan() {
        0.0
    } else {
        x.clamp(0.0, 1.0) + 0.0
    }
}

fn f32_exact() -> Check {
    Check::F32 { ulps: 0, abs: 0.0 }
}

fn valu_float_cases() -> Vec<Case> {
    let mut v = vec![];
    v.extend(valu(
        "VALU f32 arithmetic (FTZ)",
        vec![
            op!("  v_add_f32 {d}, v1, v2", |v| ff(|a, b, _| a + b, v)),
            op!("  v_sub_f32 {d}, v1, v2", |v| ff(|a, b, _| a - b, v)),
            op!("  v_subrev_f32 {d}, v1, v2", |v| ff(|a, b, _| b - a, v)),
            op!("  v_mul_f32 {d}, v1, v2", |v| ff(|a, b, _| a * b, v)),
            op!("  v_fma_f32 {d}, v1, v2, v3", |v| ff(
                |a, b, c| a.mul_add(b, c),
                v
            )),
            op!("  v_mov_b32 {d}, v3\n  v_fmac_f32 {d}, v1, v2", |v| ff(
                |a, b, c| a.mul_add(b, c),
                v
            )),
            op!("  v_fmaak_f32 {d}, v1, v2, 0x3fc00000", |v| ff(
                |a, b, _| a.mul_add(b, 1.5),
                v
            )),
            op!("  v_fmamk_f32 {d}, v1, 0xc0200000, v2", |v| ff(
                |a, b, _| a.mul_add(-2.5, b),
                v
            )),
            // DX9 multiply: 0 * anything (Inf, NaN) = 0.
            op!("  v_mul_legacy_f32 {d}, v1, v2", |v| {
                let (a, b) = (fin(v[0]), fin(v[1]));
                if a == 0.0 || b == 0.0 {
                    // Sign of the zero result is not specified.
                    None
                } else {
                    Some(fout(a * b))
                }
            }),
            op!("  v_min_f32 {d}, v1, v2", known ftz_driver_minmax, |v| fmin_nonieee(
                fin(v[0]),
                fin(v[1])
            )
            .map(fout)),
            op!("  v_max_f32 {d}, v1, v2", known ftz_driver_minmax, |v| fmax_nonieee(
                fin(v[0]),
                fin(v[1])
            )
            .map(fout)),
            op!("  v_ldexp_f32 {d}, v1, v2", known ftz_driver1, |v| {
                let (a, e) = (fin(v[0]), v[1] as i32);
                if a.is_nan() || a.is_infinite() || a == 0.0 {
                    return Some(fout(a));
                }
                let r = a as f64 * 2f64.powi(e.clamp(-400, 400));
                Some(fout(r as f32))
            }),
            op!("  v_min3_f32 {d}, v1, v2, v3", known ftz_driver_minmax, |v| {
                let r = fmin_nonieee(fin(v[0]), fin(v[1]))?;
                fmin_nonieee(r, fin(v[2])).map(fout)
            }),
            op!("  v_max3_f32 {d}, v1, v2, v3", known ftz_driver_minmax, |v| {
                let r = fmax_nonieee(fin(v[0]), fin(v[1]))?;
                fmax_nonieee(r, fin(v[2])).map(fout)
            }),
            // V_MED3_F32 with a NaN operand is not specified here.
            op!("  v_med3_f32 {d}, v1, v2, v3", known ftz_driver_minmax, |v| {
                let x = [fin(v[0]), fin(v[1]), fin(v[2])];
                if x.iter().any(|f| f.is_nan()) || x.iter().filter(|f| **f == 0.0).count() > 1 {
                    return None;
                }
                let mut s = x;
                s.sort_by(|a, b| a.partial_cmp(b).unwrap());
                Some(fout(s[1]))
            }),
        ],
        F32,
        f32_exact(),
        true,
    ));
    v.extend(valu(
        "VALU f32 modifiers (abs/neg/clamp/omod)",
        vec![
            op!("  v_add_f32_e64 {d}, -v1, |v2|", |v| ff(
                |a, b, _| -a + b.abs(),
                v
            )),
            op!("  v_mul_f32_e64 {d}, -|v1|, v2", |v| ff(
                |a, b, _| -a.abs() * b,
                v
            )),
            op!("  v_add_f32_e64 {d}, v1, v2 clamp", |v| Some(fout(
                clamp01(fin(v[0]) + fin(v[1]))
            ))),
            // Whether omod sees a denormal intermediate before or after the
            // flush is not specified: such lanes are not checked.
            op!("  v_mul_f32_e64 {d}, v1, v2 mul:2", |v| omod(
                fin(v[0]) * fin(v[1]),
                2.0
            )),
            op!("  v_add_f32_e64 {d}, v1, v2 div:2", |v| omod(
                fin(v[0]) + fin(v[1]),
                0.5
            )),
            op!("  v_add_f32_e64 {d}, v1, v2 clamp mul:4", |v| omod(
                fin(v[0]) + fin(v[1]),
                4.0
            )
            .map(|r| fout(clamp01(f32::from_bits(r))))),
            op!("  v_fma_f32 {d}, v1, -v2, |v3| clamp", |v| Some(fout(
                clamp01(fin(v[0]).mul_add(-fin(v[1]), fin(v[2]).abs()))
            ))),
            op!("  v_max_f32_e64 {d}, v1, v2 clamp", known ftz_driver_minmax, |v| fmax_nonieee(
                fin(v[0]),
                fin(v[1])
            )
            .map(|r| fout(clamp01(r)))),
            // abs/neg on a NaN/denormal input: the modifier is a sign-bit
            // operation; a plain move is a bit copy.
            op!("  v_mov_b32 {d}, v1", |v| Some(v[0])),
            op!("  v_mul_f32_e64 {d}, |v1|, 1.0", |v| {
                let a = fin(v[0]).abs();
                Some(if a.is_nan() { QNAN } else { fout(a) })
            }),
        ],
        F32,
        f32_exact(),
        true,
    ));
    v.extend(valu(
        "VALU f32 rounding and unary",
        vec![
            op!("  v_floor_f32 {d}, v1", known ftz_driver1, |v| ff(|a, _, _| a.floor(), v)),
            op!("  v_ceil_f32 {d}, v1", known ftz_driver1, |v| ff(|a, _, _| a.ceil(), v)),
            op!("  v_trunc_f32 {d}, v1", known ftz_driver1, |v| ff(|a, _, _| a.trunc(), v)),
            op!("  v_rndne_f32 {d}, v1", known ftz_driver1, |v| ff(
                |a, _, _| a.round_ties_even(),
                v
            )),
            // V_FRACT_F32: S0 - floor(S0); +-Inf -> NaN. Not specified: the
            // sign of a zero result, and a tiny negative input whose result
            // rounds to 1.0 (hardware may return 0x3f7fffff).
            op!("  v_fract_f32 {d}, v1", known ftz_driver1, |v| {
                let a = fin(v[0]);
                if a.is_infinite() || a.is_nan() {
                    return Some(QNAN);
                }
                let r = a - a.floor();
                (r != 0.0 && r < 1.0).then(|| fout(r))
            }),
            op!("  v_cvt_f32_ubyte0 {d}, v2", |v| Some(
                ((v[1] & 0xff) as f32).to_bits()
            )),
            op!("  v_cvt_f32_ubyte3 {d}, v2", |v| Some(
                ((v[1] >> 24) as f32).to_bits()
            )),
            op!("  v_cvt_f32_ubyte1 {d}, v2", |v| Some(
                ((v[1] >> 8 & 0xff) as f32).to_bits()
            )),
        ],
        F32,
        f32_exact(),
        true,
    ));
    v.extend(valu(
        "VALU f32 transcendentals",
        vec![
            op!("  v_rcp_f32 {d}, v1", |v| ff(|a, _, _| 1.0 / a, v)),
            op!("  v_rsq_f32 {d}, v1", |v| ff(|a, _, _| 1.0 / a.sqrt(), v)),
            op!("  v_sqrt_f32 {d}, v1", |v| ff(|a, _, _| a.sqrt(), v)),
            op!("  v_exp_f32 {d}, v1", |v| {
                let a = fin(v[0]);
                (a.abs() < 64.0 || !a.is_finite()).then(|| fout(a.exp2()))
            }),
            op!("  v_log_f32 {d}, v1", |v| ff(|a, _, _| a.log2(), v)),
            // Revolutions: sin(2 pi x), valid for |x| < 256.
            // Inputs kept inside +-255 (min/max: NaN gives the bound).
            op!(
                "  v_min_f32 v20, 0x437f0000, v1\n  v_max_f32 v20, 0xc37f0000, v20\n  v_sin_f32 {d}, v20",
                |v| Some(fout((trig_in(v[0]) as f64 * std::f64::consts::TAU).sin() as f32))
            ),
            op!(
                "  v_min_f32 v20, 0x437f0000, v1\n  v_max_f32 v20, 0xc37f0000, v20\n  v_cos_f32 {d}, v20",
                |v| Some(fout((trig_in(v[0]) as f64 * std::f64::consts::TAU).cos() as f32))
            ),
            op!("  v_rcp_iflag_f32 {d}, v1", |v| ff(|a, _, _| 1.0 / a, v)),
        ],
        F32,
        Check::F32 {
            ulps: 4,
            abs: 1.0 / 2048.0,
        },
        true,
    ));
    v.extend(valu(
        "VALU f32 conversions",
        vec![
            // Float -> int: truncate, saturate, NaN -> 0.
            op!("  v_cvt_i32_f32 {d}, v1", known ftz_driver1, |v| {
                let a = fin(v[0]);
                Some(if a.is_nan() {
                    0
                } else {
                    a.trunc().clamp(i32::MIN as f32, i32::MAX as f32) as i32 as u32
                })
            }),
            op!("  v_cvt_u32_f32 {d}, v1", known ftz_driver1, |v| {
                let a = fin(v[0]);
                Some(if a.is_nan() {
                    0
                } else {
                    a.trunc().clamp(0.0, u32::MAX as f32) as u32
                })
            }),
            op!("  v_cvt_rpi_i32_f32 {d}, v1", known ftz_driver1, |v| {
                let a = fin(v[0]);
                Some(if a.is_nan() {
                    0
                } else {
                    (a as f64 + 0.5)
                        .floor()
                        .clamp(i32::MIN as f64, i32::MAX as f64) as i32 as u32
                })
            }),
            op!("  v_cvt_flr_i32_f32 {d}, v1", known ftz_driver1, |v| {
                let a = fin(v[0]);
                Some(if a.is_nan() {
                    0
                } else {
                    a.floor().clamp(i32::MIN as f32, i32::MAX as f32) as i32 as u32
                })
            }),
            op!("  v_cvt_f32_i32 {d}, v2", |v| Some(
                (v[1] as i32 as f32).to_bits()
            )),
            op!("  v_cvt_f32_u32 {d}, v2", |v| Some((v[1] as f32).to_bits())),
            // f32 -> f16 (round to nearest even, f16 denormals kept); the
            // low half is specified.
            op!(
                "  v_cvt_f16_f32 v20, v1\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some(f2h(fin(v[0]), false) as u32)
            ),
            // Round toward zero; finite overflow saturates to the max finite.
            op!("  v_cvt_pkrtz_f16_f32 {d}, v1, v2", |v| Some(
                f2h(fin(v[0]), true) as u32 | (f2h(fin(v[1]), true) as u32) << 16
            )),
        ],
        F32,
        Check::F16(0),
        true,
    ));
    v.extend(valu(
        "VALU f32 normalized packs",
        vec![
            // Clamp to [-1, 1] / [0, 1], scale, round to nearest (ties not
            // specified), NaN -> 0.
            op!("  v_cvt_pknorm_i16_f32 {d}, v1, v2", |v| {
                let s = |x: f32| -> Option<u32> {
                    if x.is_nan() {
                        return Some(0);
                    }
                    let y = x.clamp(-1.0, 1.0) * 32767.0;
                    if (y - y.trunc()).abs() == 0.5 {
                        return None;
                    }
                    Some(y.round() as i32 as u32 & 0xffff)
                };
                Some(s(fin(v[0]))? | s(fin(v[1]))? << 16)
            }),
            op!("  v_cvt_pknorm_u16_f32 {d}, v1, v2", |v| {
                let s = |x: f32| -> Option<u32> {
                    if x.is_nan() {
                        return Some(0);
                    }
                    let y = x.clamp(0.0, 1.0) * 65535.0;
                    if (y - y.trunc()).abs() == 0.5 {
                        return None;
                    }
                    Some(y.round() as u32)
                };
                Some(s(fin(v[0]))? | s(fin(v[1]))? << 16)
            }),
        ],
        F32,
        Check::Exact,
        true,
    ));
    // f32 compares with NaN, signed zeros and denormals (flushed: a
    // denormal compares equal to 0 under FLOAT_MODE flush).
    macro_rules! fcmp {
        ($cc:literal) => {
            op!(
                concat!(
                    "  v_cmp_",
                    $cc,
                    "_f32 VCC, v1, v2\n  v_cndmask_b32_e64 {d}, 0, 1, VCC"
                ),
                |v| {
                    let (a, b) = (fin(v[0]), fin(v[1]));
                    let u = a.is_nan() || b.is_nan();
                    Some(match $cc {
                        "lt" => a < b,
                        "eq" => a == b,
                        "le" => a <= b,
                        "gt" => a > b,
                        "lg" => !u && a != b,
                        "ge" => a >= b,
                        "o" => !u,
                        "u" => u,
                        "nge" => !(a >= b),
                        "nlg" => u || a == b,
                        "ngt" => !(a > b),
                        "nle" => !(a <= b),
                        "neq" => !(a == b),
                        _ => !(a < b),
                    } as u32)
                }
            )
        };
    }
    v.extend(valu(
        "VOPC f32 compares (NaN, signed zero, FTZ)",
        vec![
            fcmp!("lt"),
            fcmp!("eq"),
            fcmp!("le"),
            fcmp!("gt"),
            fcmp!("lg"),
            fcmp!("ge"),
            fcmp!("o"),
            fcmp!("u"),
            fcmp!("nge"),
            fcmp!("nlg"),
            fcmp!("ngt"),
            fcmp!("nle"),
            fcmp!("neq"),
            fcmp!("nlt"),
            // Class bits: 0 sNaN 1 qNaN 2 -inf 3 -norm 4 -denorm 5 -0 6 +0
            // 7 +denorm 8 +norm 9 +inf. Whether a denormal input is
            // classified before or after the FTZ flush is not specified.
            op!(
                "  v_cmp_class_f32_e64 SM40, v1, 0x3ff\n  v_cndmask_b32_e64 {d}, 0, 1, SM40",
                |_v| Some(1)
            ),
            op!(
                "  v_mov_b32 v20, 0x3e7\n  v_cmp_class_f32 VCC, v1, v20\n  v_cndmask_b32_e64 {d}, 0, 1, VCC",
                |v| {
                    let x = v[0];
                    let (neg, e, m) = (x >> 31 != 0, x >> 23 & 0xff, x & 0x7f_ffff);
                    if e == 0 && m != 0 {
                        return None;
                    }
                    let class = if e == 0xff && m != 0 {
                        if m & 0x40_0000 != 0 { 1 } else { 0 }
                    } else if e == 0xff {
                        if neg { 2 } else { 9 }
                    } else if e == 0 {
                        if neg { 5 } else { 6 }
                    } else if neg {
                        3
                    } else {
                        8
                    };
                    Some(0x3e7 >> class & 1)
                }
            ),
        ],
        F32,
        Check::Exact,
        true,
    ));
    v.extend(valu(
        "VALU f16 -> f32",
        vec![
            // f16 denormals are exact f32 normals; NaNs stay NaN.
            op!("  v_cvt_f32_f16 {d}, v1", |v| {
                let x = h2f(v[0] as u16);
                Some(if x.is_nan() { QNAN } else { x.to_bits() })
            }),
            op!(
                "  v_cvt_f32_f16_sdwa {d}, v1 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1",
                |v| {
                    let x = h2f((v[0] >> 16) as u16);
                    Some(if x.is_nan() { QNAN } else { x.to_bits() })
                }
            ),
            op!("  v_cvt_f32_f16_e64 {d}, -|v2|", |v| {
                let x = -h2f(v[1] as u16).abs();
                Some(if x.is_nan() { QNAN } else { x.to_bits() })
            }),
        ],
        f16_pool(),
        f32_exact(),
        true,
    ));
    v.extend(valu(
        "VALU f16",
        vec![
            // f16 results in the low half; f16 denormals are kept.
            op!(
                "  v_add_f16 v20, v1, v2\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some(f2h(h2f(v[0] as u16) + h2f(v[1] as u16), false) as u32)
            ),
            op!(
                "  v_mul_f16 v20, v1, v2\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some(f2h(h2f(v[0] as u16) * h2f(v[1] as u16), false) as u32)
            ),
            op!(
                "  v_fma_f16 v20, v1, v2, v3\n  v_and_b32 {d}, 0xffff, v20",
                |v| Some(f2h(
                    (h2f(v[0] as u16) as f64 * h2f(v[1] as u16) as f64 + h2f(v[2] as u16) as f64)
                        as f32,
                    false
                ) as u32)
            ),
            op!(
                "  v_add_f16_e64 v20, v1, v2 clamp\n  v_and_b32 {d}, 0xffff, v20",
                |v| { Some(f2h(clamp01(h2f(v[0] as u16) + h2f(v[1] as u16)), false) as u32) }
            ),
            op!("  v_pk_add_f16 {d}, v1, v2", |v| {
                let h = |k: u32| {
                    f2h(
                        h2f((v[0] >> (16 * k)) as u16) + h2f((v[1] >> (16 * k)) as u16),
                        false,
                    ) as u32
                };
                Some(h(0) | h(1) << 16)
            }),
            op!(
                "  v_pk_mul_f16 {d}, v1, v2 op_sel:[1,0] op_sel_hi:[0,1]",
                |v| {
                    let a = [v[0] >> 16, v[0]];
                    let h = |k: usize| {
                        f2h(h2f(a[k] as u16) * h2f((v[1] >> (16 * k)) as u16), false) as u32
                    };
                    Some(h(0) | h(1) << 16)
                }
            ),
            op!(
                "  v_max_f16 v20, v1, v2\n  v_and_b32 {d}, 0xffff, v20",
                |v| {
                    fmax_nonieee(h2f(v[0] as u16), h2f(v[1] as u16)).map(|r| f2h(r, false) as u32)
                }
            ),
        ],
        f16_pool(),
        Check::F16(0),
        true,
    ));
    v
}

// ---------------------------------------------------- memory: references
/// Byte `a` of the harness input buffer (lane slots of 64 bytes holding
/// v1..v8, scalars at 0x1000).
fn in_byte(lv: &Lanes, sc: &[u32; 8], a: u64) -> u8 {
    let a = a as usize;
    if (SCALAR_AT..SCALAR_AT + 32).contains(&a) {
        let k = (a - SCALAR_AT) / 4;
        return (sc[k] >> (8 * (a % 4))) as u8;
    }
    let (l, o) = (a / LANE_BYTES, a % LANE_BYTES);
    if l < lv.len() && o < 32 {
        (lv[l][o / 4] >> (8 * (o % 4))) as u8
    } else {
        0
    }
}
fn in_dword(lv: &Lanes, sc: &[u32; 8], a: u64) -> u32 {
    (0..4).fold(0, |r, k| r | (in_byte(lv, sc, a + k) as u32) << (8 * k))
}

/// V# word 3 for 32_FLOAT with identity DST_SEL and the given OOB_SELECT.
fn w3(oob: u32) -> u32 {
    0x01016fac | oob << 28
}

fn memory_cases() -> Vec<Case> {
    let mut v = vec![];
    // Raw buffer (OOB_SELECT 3, stride 0): a dword is out of range when its
    // offset is >= num_records; each dword of a multi-dword access is
    // checked on its own (GFX10 per-dword range checks).
    v.push(Case {
        name: "MUBUF raw range checks (OOB_SELECT 3)",
        body: "
  s_mov_b32 s40, s0
  s_and_b32 s41, s1, 0xffff
  s_movk_i32 s42, 0x30
  s_mov_b32 s43, 0x31016fac
  v_and_b32 v20, 15, v0
  v_lshlrev_b32 v20, 2, v20
  buffer_load_dword v10, v20, s[40:43], 0 offen
  buffer_load_dwordx4 v[11:14], v20, s[40:43], 0 offen offset:4
  s_movk_i32 s44, 0x10
  buffer_load_dword v15, v20, s[40:43], s44 offen offset:8
  v_and_b32 v21, 63, v0
  buffer_load_ubyte v16, v21, s[40:43], 0 offen
  s_mov_b32 s42, 0
  buffer_load_dword v17, v20, s[40:43], 0 offen
  s_waitcnt vmcnt(0)",
        reference: Some(|lv, sc, _| {
            (0..lv.len())
                .map(|l| {
                    let off = 4 * (l as u64 & 15);
                    let d = |o: u64| if o < 0x30 { in_dword(lv, sc, o) } else { 0 };
                    let b = l as u64 & 63;
                    [
                        Some(d(off)),
                        Some(d(off + 4)),
                        Some(d(off + 8)),
                        Some(d(off + 12)),
                        Some(d(off + 16)),
                        Some(d(off + 0x18)),
                        Some(if b < 0x30 {
                            in_byte(lv, sc, b) as u32
                        } else {
                            0
                        }),
                        Some(0),
                    ]
                })
                .collect()
        }),
        ..Default::default()
    });
    // Structured buffers: stride 16, num_records = 5 elements, index =
    // lane & 7, offset = (lane >> 3 & 7) * 4 (crosses the stride).
    //   OOB_SELECT 0: out of range if index >= num_records or offset >= stride
    //   OOB_SELECT 1: out of range if index >= num_records
    //   OOB_SELECT 2: never (range checking disabled)
    v.push(Case {
        name: "MUBUF structured range checks (OOB_SELECT 0/1/2)",
        body: leak(format!(
            "
  s_mov_b32 s40, s0
  s_and_b32 s41, s1, 0xffff
  s_or_b32 s41, s41, 0x100000
  s_mov_b32 s42, 5
  s_mov_b32 s43, 0x{:x}
  s_mov_b64 s[44:45], s[40:41]
  s_mov_b32 s46, 5
  s_mov_b32 s47, 0x{:x}
  s_mov_b64 s[48:49], s[40:41]
  s_mov_b32 s50, 5
  s_mov_b32 s51, 0x{:x}
  v_and_b32 v20, 7, v0
  v_lshrrev_b32 v21, 3, v0
  v_and_b32 v21, 7, v21
  v_lshlrev_b32 v21, 2, v21
  buffer_load_dword v10, v[20:21], s[40:43], 0 idxen offen
  buffer_load_dword v11, v[20:21], s[44:47], 0 idxen offen
  buffer_load_dword v12, v[20:21], s[48:51], 0 idxen offen
  buffer_load_dwordx2 v[13:14], v[20:21], s[40:43], 0 idxen offen
  buffer_load_dword v15, v20, s[40:43], 0 idxen offset:12
  buffer_load_dword v16, v20, s[40:43], 0 idxen offset:16
  s_waitcnt vmcnt(0)",
            w3(0),
            w3(1),
            w3(2)
        )),
        reference: Some(|lv, sc, _| {
            (0..lv.len())
                .map(|l| {
                    let (i, o) = (l as u64 & 7, 4 * (l as u64 >> 3 & 7));
                    let at = |o: u64| in_dword(lv, sc, 16 * i + o);
                    let s0 = |o: u64| if i < 5 && o < 16 { at(o) } else { 0 };
                    let s1 = |o: u64| if i < 5 { at(o) } else { 0 };
                    [
                        Some(s0(o)),
                        Some(s1(o)),
                        Some(at(o)),
                        Some(s0(o)),
                        Some(s0(o + 4)),
                        Some(s0(12)),
                        Some(s0(16)),
                        Some(lv[l][7]),
                    ]
                })
                .collect()
        }),
        ..Default::default()
    });
    // Out-of-range stores are dropped (raw V# over the output with
    // num_records ending inside lane 8's scratch dwords).
    v.push(Case {
        name: "MUBUF out-of-range stores dropped",
        body: "
  s_mov_b32 s40, s2
  s_and_b32 s41, s3, 0xffff
  s_movk_i32 s42, 0x22c
  s_mov_b32 s43, 0x31016fac
  v_add_nc_u32 v24, 32, v100
  buffer_store_dword v1, v24, s[40:43], 0 offen
  buffer_store_dwordx2 v[2:3], v24, s[40:43], 0 offen offset:4
  buffer_store_dword v4, v24, s[40:43], 0 offen offset:12
  s_waitcnt vmcnt(0)
  s_movk_i32 s42, 0x1000
  buffer_load_dwordx4 v[10:13], v24, s[40:43], 0 offen
  s_waitcnt vmcnt(0)",
        reference: Some(|lv, _, _| {
            lv.iter()
                .enumerate()
                .map(|(l, v)| {
                    let base = 64 * l as u32 + 32;
                    let st = |k: u32, x: u32| if base + 4 * k < 0x22c { x } else { 0 };
                    [
                        Some(st(0, v[0])),
                        Some(st(1, v[1])),
                        Some(st(2, v[2])),
                        Some(st(3, v[3])),
                        Some(v[4]),
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
                .collect()
        }),
        ..Default::default()
    });
    // s_buffer_load range: bytes num_records (stride 0) or num_records *
    // stride; each dword past the end reads 0.
    v.push(Case {
        name: "SMEM s_buffer_load range",
        body: "
  s_mov_b32 s40, s0
  s_and_b32 s41, s1, 0xffff
  s_movk_i32 s42, 0x14
  s_mov_b32 s43, 0x31016fac
  s_buffer_load_dwordx4 s[44:47], s[40:43], 0x8
  s_or_b32 s41, s41, 0x40000
  s_mov_b32 s42, 3
  s_buffer_load_dwordx4 s[48:51], s[40:43], 0x4
  s_waitcnt lgkmcnt(0)
  v_mov_b32 v10, s44
  v_mov_b32 v11, s45
  v_mov_b32 v12, s46
  v_mov_b32 v13, s47
  v_mov_b32 v14, s48
  v_mov_b32 v15, s49
  v_mov_b32 v16, s50
  v_mov_b32 v17, s51",
        reference: Some(|lv, sc, _| {
            let d = |o: u64, n: u64| if o + 4 <= n { in_dword(lv, sc, o) } else { 0 };
            let r = [
                d(8, 0x14),
                d(12, 0x14),
                d(16, 0x14),
                d(20, 0x14),
                d(4, 12),
                d(8, 12),
                d(12, 12),
                d(16, 12),
            ];
            lv.iter().map(|_| r.map(Some)).collect()
        }),
        ..Default::default()
    });
    // GLOBAL addressing: saddr + vaddr + signed 12-bit immediate.
    v.push(Case {
        name: "GLOBAL saddr/vaddr/negative offset, dwordx3",
        body: "
  v_add_nc_u32 v20, 16, v100
  global_load_dword v10, v20, s[0:1] offset:-12
  global_load_dwordx3 v[11:13], v20, s[0:1] offset:-16
  v_add_co_u32 v22, VCC, s0, v100
  v_add_co_ci_u32_e64 v23, VCC, s1, 0, VCC
  global_load_dword v14, v[22:23], off offset:28
  v_add_nc_u32 v24, 32, v100
  global_store_dwordx3 v24, v[5:7], s[2:3] offset:4
  s_waitcnt vmcnt(0)
  global_load_dwordx3 v[15:17], v24, s[2:3] offset:4
  s_waitcnt vmcnt(0)",
        reference: Some(|lv, _, _| {
            lv.iter()
                .map(|v| [v[1], v[0], v[1], v[2], v[7], v[4], v[5], v[6]].map(Some))
                .collect()
        }),
        ..Default::default()
    });
    // Typed loads with the instruction's format (MTBUF): conversions per
    // numeric format, absent components (0, 0, 0, 1). Element at the lane's
    // input slot (v1 bytes).
    v.push(Case {
        name: "MTBUF typed load formats",
        body: "
  s_mov_b32 s40, s0
  s_and_b32 s41, s1, 0xffff
  s_movk_i32 s42, 0x1000
  s_mov_b32 s43, 0x31016fac
  tbuffer_load_format_x v10, v100, s[40:43], 0 format:[BUF_FMT_8_SNORM] offen
  tbuffer_load_format_x v11, v100, s[40:43], 0 format:[BUF_FMT_16_SNORM] offen
  tbuffer_load_format_x v12, v100, s[40:43], 0 format:[BUF_FMT_8_SSCALED] offen
  tbuffer_load_format_x v13, v100, s[40:43], 0 format:[BUF_FMT_16_USCALED] offen
  tbuffer_load_format_xyzw v[14:17], v100, s[40:43], 0 format:[BUF_FMT_10_10_10_2_UNORM] offen
  s_waitcnt vmcnt(0)",
        check: Check::F32 { ulps: 1, abs: 0.0 },
        reference: Some(|lv, _, _| {
            lv.iter()
                .map(|v| {
                    let x = v[0];
                    // SNORM: max(-1, n / (2^(b-1) - 1)).
                    let sn = |n: i32, b: u32| ((n as f32) / ((1 << (b - 1)) - 1) as f32).max(-1.0);
                    let un = |n: u32, b: u32| n as f32 / ((1u32 << b) - 1) as f32;
                    [
                        Some(sn(x as u8 as i8 as i32, 8).to_bits()),
                        Some(sn(x as u16 as i16 as i32, 16).to_bits()),
                        Some((x as u8 as i8 as f32).to_bits()),
                        Some((x as u16 as f32).to_bits()),
                        // AMD format names list fields from the MSB
                        // (2_10_10_10 is DXGI R10G10B10A2): in 10_10_10_2,
                        // x is the 2-bit field at bit 0.
                        Some(un(x & 3, 2).to_bits()),
                        Some(un(x >> 2 & 0x3ff, 10).to_bits()),
                        Some(un(x >> 12 & 0x3ff, 10).to_bits()),
                        Some(un(x >> 22 & 0x3ff, 10).to_bits()),
                    ]
                })
                .collect()
        }),
        pool: Some(INT),
        ..Default::default()
    });
    v.push(Case {
        name: "MTBUF typed load formats (int, float, defaults)",
        body: "
  s_mov_b32 s40, s0
  s_and_b32 s41, s1, 0xffff
  s_movk_i32 s42, 0x1000
  s_mov_b32 s43, 0x31016fac
  tbuffer_load_format_xyzw v[10:13], v100, s[40:43], 0 format:[BUF_FMT_8_8_SINT] offen
  tbuffer_load_format_xyzw v[14:17], v100, s[40:43], 0 format:[BUF_FMT_16_FLOAT] offen offset:4
  s_waitcnt vmcnt(0)",
        reference: Some(|lv, _, _| {
            lv.iter()
                .map(|v| {
                    let x = v[0];
                    let h = h2f(v[1] as u16);
                    [
                        Some(x as u8 as i8 as i32 as u32),
                        Some((x >> 8) as u8 as i8 as i32 as u32),
                        Some(0),
                        Some(1),
                        Some(if h.is_nan() { QNAN } else { h.to_bits() }),
                        Some(0),
                        Some(0),
                        Some(1.0f32.to_bits()),
                    ]
                })
                .collect()
        }),
        check: Check::F32 { ulps: 0, abs: 0.0 },
        pool: Some(F32),
        ..Default::default()
    });
    // LDS: dword and multi-dword accesses with offsets, write2/read2 offsets
    // in elements (x4 bytes; st64: x256 bytes), and accesses past the
    // allocation (LDS_SIZE 1 KiB here) reading 0 and dropping writes.
    v.push(Case {
        name: "DS offsets, read2/write2, out-of-range LDS",
        body: "
  v_lshlrev_b32 v20, 4, v0
  v_mov_b32 v30, 0
  v_mov_b32 v31, 0
  v_mov_b32 v32, 0
  v_mov_b32 v33, 0
  ds_write_b128 v20, v[30:33]
  ds_write_b128 v20, v[30:33] offset:512
  s_waitcnt lgkmcnt(0)
  s_barrier
  v_mov_b32 v22, 0x400
  ds_write_b32 v22, v4
  v_mov_b32 v23, 0x3fc
  ds_write_b32 v23, v5 offset:4
  s_waitcnt lgkmcnt(0)
  s_barrier
  v_mov_b32 v24, 0
  ds_read_b32 v13, v24
  ds_read_b32 v14, v22
  ds_read_b32 v15, v23 offset:4
  ds_read_b32 v16, v23
  s_waitcnt lgkmcnt(0)
  s_barrier
  v_lshlrev_b32 v21, 2, v0
  ds_write_b32 v21, v1 offset:4
  s_waitcnt lgkmcnt(0)
  s_barrier
  ds_read_b32 v10, v21 offset:4
  s_waitcnt lgkmcnt(0)
  s_barrier
  v_lshlrev_b32 v25, 3, v0
  ds_write2_b32 v25, v2, v3 offset1:1
  s_waitcnt lgkmcnt(0)
  s_barrier
  ds_read2_b32 v[11:12], v25 offset1:1
  s_waitcnt lgkmcnt(0)",
        lds: true,
        // LDS_SIZE 1 KiB: accesses at or past 0x400 drop writes and read 0
        // (no wrap to 0); dword offsets of write2/read2 are in 4-byte units.
        reference: Some(|lv, _, _| {
            lv.iter()
                .map(|v| [v[0], v[1], v[2], 0, 0, 0, 0, v[7]].map(Some))
                .collect()
        }),
        ..Default::default()
    });
    v.push(Case {
        name: "DS atomics with return",
        body: "
  v_lshlrev_b32 v20, 2, v0
  ds_write_b32 v20, v1
  s_waitcnt lgkmcnt(0)
  ds_add_rtn_u32 v10, v20, v2
  s_waitcnt lgkmcnt(0)
  ds_read_b32 v11, v20
  ds_cmpst_rtn_b32 v12, v20, v3, v4
  s_waitcnt lgkmcnt(0)
  ds_read_b32 v13, v20
  s_waitcnt lgkmcnt(0)",
        lds: true,
        reference: Some(|lv, _, _| {
            lv.iter()
                .map(|v| {
                    let m = v[0].wrapping_add(v[1]);
                    // ds_cmpst: DATA0 = compare value, DATA1 = new value.
                    let after = if m == v[2] { v[3] } else { m };
                    [
                        Some(v[0]),
                        Some(m),
                        Some(m),
                        Some(after),
                        Some(v[4]),
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
                .collect()
        }),
        pool: Some(INT),
        ..Default::default()
    });
    v
}

// ------------------------------------------------- EXEC and cross-lane
fn exec_cases() -> Vec<Case> {
    let mut v = vec![];
    // s20/s21 = EXEC mask A (lo/hi), s22/s23 = mask B (never empty).
    fn mask_a(sc: &[u32; 8], ws: usize) -> u64 {
        let m = sc[4] as u64 | (sc[5] as u64) << 32;
        if ws == 32 { m & 0xffff_ffff } else { m }
    }
    fn mask_b(sc: &[u32; 8], ws: usize) -> u64 {
        let m = sc[6] as u64 | (sc[7] as u64) << 32;
        if ws == 32 { m & 0xffff_ffff } else { m }
    }
    v.push(Case {
        name: "EXEC: inactive lanes, VOPC masks, cmpx, readfirstlane, readlane",
        body: "
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  v_add_nc_u32 v10, v2, v3
  v_cmp_gt_u32 VCC, v1, v2
  s_mov_b32 s50, vcc_lo
  s_mov_b32 s51, vcc_hi
  v_readfirstlane_b32 s52, v4
  v_readlane_b32 s53, v5, 7
  v_cmpx_lt_u32 v3, v4
  s_mov_b32 s54, exec_lo
  s_mov_b32 s55, exec_hi
  v_mov_b32 v15, -1
  s_mov_bM EXEC, -1
  v_mov_b32 v11, s50
  v_mov_b32 v12, s51
  v_mov_b32 v13, s52
  v_mov_b32 v14, s53
  v_mov_b32 v16, s54
  v_mov_b32 v17, s55",
        reference: Some(|lv, sc, ws| {
            let a = mask_a(sc, ws);
            let on = |l: usize| a >> l & 1 != 0;
            let vcc = (0..ws).fold(0u64, |m, l| {
                m | (((on(l) && lv[l][0] > lv[l][1]) as u64) << l)
            });
            let first = (0..ws).find(|&l| on(l)).unwrap_or(0);
            let ex = (0..ws).fold(0u64, |m, l| {
                m | (((on(l) && lv[l][2] < lv[l][3]) as u64) << l)
            });
            lv.iter()
                .enumerate()
                .map(|(l, v)| {
                    [
                        Some(if on(l) { v[1].wrapping_add(v[2]) } else { v[0] }),
                        Some(vcc as u32),
                        // wave32: VOPC writes vcc_lo only; vcc_hi is not specified.
                        (ws == 64).then_some((vcc >> 32) as u32),
                        Some(lv[first][3]),
                        Some(lv[7][4]),
                        Some(if ex >> l & 1 != 0 { u32::MAX } else { v[5] }),
                        Some(ex as u32),
                        (ws == 64).then_some((ex >> 32) as u32),
                    ]
                })
                .collect()
        }),
        ..Default::default()
    });
    v.push(Case {
        name: "EXEC: saveexec / wrexec family",
        body: "
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  s_and_saveexec_bM SM50, SM22
  s_cselect_b32 s60, 1, 0
  s_mov_b32 s61, exec_lo
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  s_andn2_saveexec_bM SM52, SM22
  s_mov_b32 s62, exec_lo
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  s_xor_saveexec_bM SM54, SM22
  s_mov_b32 s63, exec_lo
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  s_andn2_wrexec_bM SM56, SM22
  s_mov_b32 s64, exec_lo
  s_mov_bM EXEC, -1
  v_mov_b32 v10, s50
  v_mov_b32 v11, s60
  v_mov_b32 v12, s61
  v_mov_b32 v13, s52
  v_mov_b32 v14, s62
  v_mov_b32 v15, s63
  v_mov_b32 v16, s56
  v_mov_b32 v17, s64",
        reference: Some(|lv, sc, ws| {
            let (a, b) = (mask_a(sc, ws), mask_b(sc, ws));
            let r = [
                Some(a as u32),
                Some((a & b != 0) as u32),
                Some((a & b) as u32),
                Some(a as u32),
                // s_andn2_saveexec: EXEC = S0 & ~EXEC.
                Some((b & !a) as u32),
                Some((b ^ a) as u32),
                // s_andn2_wrexec: EXEC = S0 & ~EXEC, D = new EXEC.
                Some((b & !a) as u32),
                Some((b & !a) as u32),
            ];
            lv.iter().map(|_| r).collect()
        }),
        ..Default::default()
    });
    // DPP16 under a partial EXEC. A source lane that is out of the row or
    // inactive (FI = 0) is invalid: bound_ctrl:1 writes 0, bound_ctrl:0
    // leaves the destination unchanged. FI = 1 reads inactive lanes.
    // Disabled rows/banks (row_mask/bank_mask) leave the destination.
    v.push(Case {
        name: "DPP16 bound_ctrl / fi / row_mask / bank_mask under partial EXEC",
        body: "
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  v_mov_b32_dpp v10, v2 row_shl:1 row_mask:0xf bank_mask:0xf
  v_mov_b32_dpp v11, v2 row_shl:1 row_mask:0xf bank_mask:0xf bound_ctrl:1
  v_mov_b32_dpp v12, v2 row_shr:3 row_mask:0xf bank_mask:0xf fi:1
  v_mov_b32_dpp v13, v2 row_ror:5 row_mask:0x5 bank_mask:0xf
  v_mov_b32_dpp v14, v2 row_mirror row_mask:0xf bank_mask:0x3
  v_add_nc_u32_dpp v15, v2, v3 quad_perm:[3,2,1,0] row_mask:0xf bank_mask:0xf bound_ctrl:1
  s_mov_bM EXEC, -1",
        reference: Some(|lv, sc, ws| {
            let a = mask_a(sc, ws);
            let on = |l: usize| a >> l & 1 != 0;
            (0..ws)
                .map(|l| {
                    let v = &lv[l];
                    let (row, rl) = (l & !15, l & 15);
                    // src lane (within the row) -> value or invalid.
                    let rd = |s: Option<usize>, fi: bool| -> Option<u32> {
                        let s = s?;
                        (on(row + s) || fi).then(|| lv[row + s][1])
                    };
                    let mut o: Out = v.map(Some);
                    if on(l) {
                        let shl = rd((rl + 1 < 16).then_some(rl + 1), false);
                        o[0] = Some(shl.unwrap_or(v[0]));
                        o[1] = Some(shl.unwrap_or(0));
                        let shr = rd(rl.checked_sub(3), true);
                        o[2] = Some(shr.unwrap_or(v[2]));
                        if (0x5 >> (l / 16 % 4)) & 1 != 0 {
                            o[3] = Some(rd(Some((rl + 16 - 5) % 16), false).unwrap_or(v[3]));
                        }
                        if (0x3 >> (rl / 4)) & 1 != 0 {
                            o[4] = Some(rd(Some(15 - rl), false).unwrap_or(v[4]));
                        }
                        let q = rd(Some((rl & !3) | (3 - (rl & 3))), false);
                        o[5] = Some(q.unwrap_or(0).wrapping_add(v[2]));
                    }
                    o
                })
                .collect()
        }),
        ..Default::default()
    });
    // A lane mask set only in lanes 32..63 is not empty (wave64): the
    // title's `s_cmp_eq_u64 s[..], 0` branch shape.
    v.push(Case {
        name: "s_cmp_eq_u64 on a lane mask with only upper lanes",
        body: "
  v_cmp_le_u32 VCC, 32, v0
  s_mov_bM SM40, VCC
  s_cmp_eq_u64 s[40:41], 0
  s_cbranch_scc1 .Lempty
  v_mov_b32 v10, 1
  s_branch .Ldone
.Lempty:
  v_mov_b32 v10, 2
.Ldone:",
        reference: Some(|lv, _, ws| {
            lv.iter()
                .map(|v| {
                    let mut o: Out = v.map(Some);
                    o[0] = Some(if ws == 64 { 1 } else { 2 });
                    o
                })
                .collect()
        }),
        ..Default::default()
    });
    v.push(Case {
        name: "v_mbcnt, v_cndmask with SGPR mask, v_writelane under EXEC",
        body: "
  v_mbcnt_lo_u32_b32 v10, s20, 0
  v_mbcnt_hi_u32_b32 v11, s21, v10
  v_mbcnt_lo_u32_b32 v12, -1, v2
  s_mov_b32 s40, s22
  s_mov_b32 s41, s23
  v_cndmask_b32_e64 v13, v1, v2, SM40
  s_mov_b32 exec_lo, 1
  s_mov_b32 exec_hi, 0
  v_writelane_b32 v14, s16, 5
  s_mov_bM EXEC, -1",
        reference: Some(|lv, sc, ws| {
            let a = mask_a(sc, ws);
            let b = mask_b(sc, ws);
            (0..ws)
                .map(|l| {
                    let v = &lv[l];
                    let lo = (a as u32 & ((1u64 << l.min(32)) - 1) as u32).count_ones();
                    let hi = if l >= 32 {
                        ((a >> 32) as u32 & ((1u64 << (l - 32)) - 1) as u32).count_ones()
                    } else {
                        0
                    };
                    let mut o: Out = v.map(Some);
                    o[0] = Some(lo);
                    o[1] = Some(lo + hi);
                    o[2] = Some((l.min(32) as u32).wrapping_add(v[1]));
                    o[3] = Some(if b >> l & 1 != 0 { v[1] } else { v[0] });
                    // v_writelane ignores EXEC.
                    o[4] = Some(if l == 5 { sc[0] } else { v[4] });
                    o
                })
                .collect()
        }),
        ..Default::default()
    });
    // Divergent loop and if/else through EXEC: per-lane trip counts.
    v.push(Case {
        name: "EXEC-driven loop and if/else (cbranch execz/vccz/scc)",
        body: "
  v_and_b32 v20, 7, v1
  v_mov_b32 v10, 0
  v_mov_b32 v11, v2
  s_mov_bM SM50, EXEC
.Lloop:
  v_cmpx_lt_u32 v10, v20
  s_cbranch_execz .Ldone
  v_add_nc_u32 v10, 1, v10
  v_add_nc_u32 v11, v11, v2
  s_branch .Lloop
.Ldone:
  s_mov_bM EXEC, SM50
  v_and_b32 v21, 1, v3
  v_cmp_ne_u32 VCC, 0, v21
  s_and_saveexec_bM SM52, VCC
  s_cbranch_execz .Lelse
  v_mov_b32 v12, 1
.Lelse:
  s_xor_bM EXEC, EXEC, SM52
  s_cbranch_execz .Lend
  v_mov_b32 v12, 2
.Lend:
  s_mov_bM EXEC, SM52
  v_cmp_gt_u32 VCC, 0, v0
  s_cbranch_vccz .Lz
  v_mov_b32 v13, 7
.Lz:
  s_mov_b32 s60, 0
  s_mov_b32 s61, 0
.Ls:
  s_add_u32 s61, s61, s60
  s_add_u32 s60, s60, 1
  s_cmp_lt_u32 s60, 10
  s_cbranch_scc1 .Ls
  v_mov_b32 v14, s61",
        reference: Some(|lv, _, _| {
            lv.iter()
                .map(|v| {
                    let n = v[0] & 7;
                    [
                        Some(n),
                        Some(v[1].wrapping_mul(n + 1)),
                        Some(if v[2] & 1 != 0 { 1 } else { 2 }),
                        Some(v[3]),
                        Some(45),
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
                .collect()
        }),
        ..Default::default()
    });
    v
}

#[test]
fn isa_conformance_reference_interpreter_gpu() {
    let mut cases = salu_cases();
    cases.extend(valu_int_cases());
    cases.extend(valu_float_cases());
    cases.extend(memory_cases());
    cases.extend(exec_cases());
    let n = cases.len();
    let Some((failures, checked)) = run_suite(cases, "VISPOT_CONF_CASE") else {
        return;
    };
    eprintln!(
        "{n} cases; GPU {}",
        if checked.gpu { "checked" } else { "skipped" }
    );
    assert!(
        failures.is_empty(),
        "{} failures:\n{}",
        failures.len(),
        failures.join("\n")
    );
}
