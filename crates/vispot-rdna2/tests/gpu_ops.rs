//! Per-opcode tests for the RDNA2 ops added for title compute coverage
//! (s_bfm_b64, s_getpc_b64 code tables and long branches, s_bitreplicate,
//! s_absdiff, s_cmovk, s_sext, s_flbit, v_permlane16/x16, SDWA f16, f16
//! unary maths, GLOBAL memory, v_movrel*, v_sub_co, packed 16-bit shifts,
//! ds_append/consume, LDS exchange/compare-store, buffer cmpswap, 16-bit
//! compares, typed (V# FORMAT / DST_SEL) and sub-dword buffer loads and stores).
//!
//! Each snippet is assembled at test time by LLVM `llvm-mc -mcpu=gfx1030`
//! (offline oracle only; skipped when missing), wrapped in a fixed frame
//! that loads per-lane inputs v1..v8 and scalar inputs s16..s23 (GLOBAL
//! loads + readfirstlane) and stores v10..v17 per lane. Every case runs in wave32 and
//! wave64 and is checked three ways: the Rust reference written from the ISA
//! text below (where given), the CPU interpreter, and the translated SPIR-V
//! on the GPU (`spirv-val` first). GPU runs are skipped without a Vulkan 1.3
//! device with subgroup size 32.
//!
//! Run: `cargo test -p vispot-rdna2 --test gpu_ops -- --nocapture`

mod ops_harness;

use ops_harness::*;
use vispot_rdna2::abi;
use vispot_rdna2::interp;
use vispot_rdna2::spirv::{EmitOptions, emit};

// ------------------------------------------------------------------ cases
fn bfm(a: u32, b: u32) -> u64 {
    (1u64 << (a & 63)).wrapping_sub(1) << (b & 63)
}

fn flbit64(x: u64) -> u32 {
    if x == 0 { u32::MAX } else { x.leading_zeros() }
}

fn each(lv: &Lanes, f: impl Fn(usize, &[u32; 8]) -> [Option<u32>; 8]) -> Vec<[Option<u32>; 8]> {
    lv.iter().enumerate().map(|(l, v)| f(l, v)).collect()
}

fn all(v: [u32; 8]) -> [Option<u32>; 8] {
    v.map(Some)
}

fn cases() -> Vec<Case> {
    vec![
        Case {
            name: "s_bfm_b64",
            body: "
  s_bfm_b64 s[30:31], s16, s17
  s_bfm_b64 s[32:33], 1, 31
  s_bfm_b64 s[34:35], 32, 8
  s_bfm_b64 s[36:37], 63, 1
  v_mov_b32 v10, s30
  v_mov_b32 v11, s31
  v_mov_b32 v12, s32
  v_mov_b32 v13, s33
  v_mov_b32 v14, s34
  v_mov_b32 v15, s35
  v_mov_b32 v16, s36
  v_mov_b32 v17, s37",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                let r = [bfm(sc[0], sc[1]), bfm(1, 31), bfm(32, 8), bfm(63, 1)];
                each(lv, |_, _| {
                    all([
                        r[0] as u32,
                        (r[0] >> 32) as u32,
                        r[1] as u32,
                        (r[1] >> 32) as u32,
                        r[2] as u32,
                        (r[2] >> 32) as u32,
                        r[3] as u32,
                        (r[3] >> 32) as u32,
                    ])
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "s_bitreplicate/absdiff/sext/cmovk",
            body: "
  s_bitreplicate_b64_b32 s[30:31], s16
  s_absdiff_i32 s32, s17, s18
  s_cselect_b32 s33, 1, 0
  s_absdiff_i32 s34, 5, 5
  s_cselect_b32 s35, 1, 0
  s_sext_i32_i16 s36, s19
  s_sext_i32_i8 s37, s19
  s_cmp_eq_u32 s16, s16
  s_mov_b32 s38, 7
  s_cmovk_i32 s38, 0xfffd
  s_cmp_lg_u32 s16, s16
  s_mov_b32 s39, 9
  s_cmovk_i32 s39, 0x1234
  v_mov_b32 v10, s30
  v_mov_b32 v11, s31
  v_mov_b32 v12, s32
  v_lshl_or_b32 v13, s35, 1, s33
  v_mov_b32 v14, s36
  v_mov_b32 v15, s37
  v_mov_b32 v16, s38
  v_mov_b32 v17, s39",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                let rep = (0..32).fold(0u64, |r, k| r | ((sc[0] as u64 >> k & 1) * 3) << (2 * k));
                let ad = (sc[1] as i32).wrapping_sub(sc[2] as i32).wrapping_abs() as u32;
                each(lv, |_, _| {
                    all([
                        rep as u32,
                        (rep >> 32) as u32,
                        ad,
                        (ad != 0) as u32,
                        sc[3] as u16 as i16 as i32 as u32,
                        sc[3] as u8 as i8 as i32 as u32,
                        0xffff_fffd,
                        9,
                    ])
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "s_flbit",
            body: "
  s_flbit_i32_b64 s30, s[16:17]
  s_mov_b32 s40, 0
  s_mov_b32 s41, 0
  s_flbit_i32_b64 s31, s[40:41]
  s_mov_b32 s41, 0
  s_mov_b32 s40, 0x80
  s_flbit_i32_b64 s32, s[40:41]
  s_flbit_i32_i64 s33, s[16:17]
  s_mov_b32 s40, -1
  s_mov_b32 s41, -1
  s_flbit_i32_i64 s34, s[40:41]
  s_mov_b32 s41, 0xfff00000
  s_flbit_i32_i64 s35, s[40:41]
  s_flbit_i32 s36, s18
  s_flbit_i32 s37, -8
  v_mov_b32 v10, s30
  v_mov_b32 v11, s31
  v_mov_b32 v12, s32
  v_mov_b32 v13, s33
  v_mov_b32 v14, s34
  v_mov_b32 v15, s35
  v_mov_b32 v16, s36
  v_mov_b32 v17, s37",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                let x = sc[0] as u64 | (sc[1] as u64) << 32;
                let sx = if (x as i64) < 0 { !x } else { x };
                let s32 = |a: u32| {
                    let y = if (a as i32) < 0 { !a } else { a };
                    if y == 0 { u32::MAX } else { y.leading_zeros() }
                };
                each(lv, |_, _| {
                    all([
                        flbit64(x),
                        u32::MAX,
                        56,
                        flbit64(sx),
                        u32::MAX,
                        12,
                        s32(sc[2]),
                        s32(-8i32 as u32),
                    ])
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "s_getpc_b64 code tables + long branch",
            body: "
  s_getpc_b64 s[30:31]
.Lpc:
  s_add_u32 s30, s30, .Ltab-.Lpc
  s_addc_u32 s31, s31, 0
  s_load_dwordx4 s[32:35], s[30:31], 0x4
  s_mov_b32 s40, s30
  s_and_b32 s41, s31, 0xffff
  s_mov_b32 s42, 32
  s_mov_b32 s43, 0x30000000
  v_and_b32 v20, 7, v1
  v_lshlrev_b32 v20, 2, v20
  buffer_load_dword v12, v20, s[40:43], 0 offen
  global_load_dword v13, v20, s[30:31] offset:4
  v_mov_b32 v21, 40
  buffer_load_dword v14, v21, s[40:43], 0 offen
  s_waitcnt vmcnt(0) lgkmcnt(0)
  v_mov_b32 v10, s32
  v_mov_b32 v11, s35
  s_mov_b32 s50, 3
  v_mov_b32 v15, 0
.Lloop:
  v_add_nc_u32 v15, v15, v2
  s_sub_u32 s50, s50, 1
  s_cmp_eq_u32 s50, 0
  s_cbranch_scc1 .Ldone
  s_getpc_b64 s[52:53]
.Lpc2:
  s_sub_u32 s52, s52, .Lpc2-.Lloop
  s_subb_u32 s53, s53, 0
  s_setpc_b64 s[52:53]
.Ldone:
  v_mov_b32 v16, s50
  s_branch .Lend
.Ltab:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
  .long 0x55555555, 0x66666666, 0x77777777, 0x88888888
.Lend:",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                let t = [
                    0x11111111u32,
                    0x22222222,
                    0x33333333,
                    0x44444444,
                    0x55555555,
                    0x66666666,
                    0x77777777,
                    0x88888888,
                ];
                each(lv, |_, v| {
                    let k = (v[0] & 7) as usize;
                    [
                        Some(t[1]),
                        Some(t[4]),
                        Some(t[k]),
                        t.get(k + 1).copied(),
                        Some(0),
                        Some(v[1].wrapping_mul(3)),
                        Some(0),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            // Every s_getpc_b64 adds a literal: only the image tail from
            // .Ltab is embedded (`spirv::code_table_floor`, story-loading 12.24).
            name: "s_getpc_b64 code table tail",
            body: "
  v_mov_b32 v15, 0
  v_mov_b32 v16, 0
  s_getpc_b64 s[30:31]
.Lpc:
  s_add_u32 s30, s30, .Ltab-.Lpc
  s_addc_u32 s31, s31, 0
  s_load_dwordx4 s[32:35], s[30:31], 0x4
  s_mov_b32 s40, s30
  s_and_b32 s41, s31, 0xffff
  s_mov_b32 s42, 32
  s_mov_b32 s43, 0x30000000
  v_and_b32 v20, 7, v1
  v_lshlrev_b32 v20, 2, v20
  buffer_load_dword v12, v20, s[40:43], 0 offen
  global_load_dword v13, v20, s[30:31] offset:4
  v_mov_b32 v21, 40
  buffer_load_dword v14, v21, s[40:43], 0 offen
  s_waitcnt vmcnt(0) lgkmcnt(0)
  v_mov_b32 v10, s32
  v_mov_b32 v11, s35
  s_branch .Lend
.Ltab:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
  .long 0x55555555, 0x66666666, 0x77777777, 0x88888888
.Lend:",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                let t = [
                    0x11111111u32,
                    0x22222222,
                    0x33333333,
                    0x44444444,
                    0x55555555,
                    0x66666666,
                    0x77777777,
                    0x88888888,
                ];
                each(lv, |_, v| {
                    let k = (v[0] & 7) as usize;
                    [
                        Some(t[1]),
                        Some(t[4]),
                        Some(t[k]),
                        t.get(k + 1).copied(),
                        Some(0),
                        Some(0),
                        Some(0),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_permlane16/x16 full exec",
            body: "
  v_permlane16_b32 v10, v1, s16, s17
  v_permlanex16_b32 v11, v1, s18, s19
  s_mov_b32 s40, 0x76543210
  s_mov_b32 s41, 0xfedcba98
  v_permlane16_b32 v12, v2, s40, s41
  v_permlanex16_b32 v13, v2, 0, 0",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                let pick = |l: usize, s1: u32, s2: u32, x: bool, k: usize| {
                    let r = l & 15;
                    let sel = if r < 8 { s1 } else { s2 };
                    let nib = (sel >> (4 * (r & 7))) & 15;
                    let row = if x { (l & 16) ^ 16 } else { l & 16 };
                    lv[(l & !31) + row + nib as usize][k]
                };
                each(lv, |l, v| {
                    [
                        Some(pick(l, sc[0], sc[1], false, 0)),
                        Some(pick(l, sc[2], sc[3], true, 0)),
                        Some(pick(l, 0x76543210, 0xfedcba98, false, 1)),
                        Some(pick(l, 0, 0, true, 1)),
                        Some(v[4]),
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_permlane16/x16 partial exec (fi/bound_ctrl)",
            body: "
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  v_permlane16_b32 v10, v1, s16, s17
  v_permlane16_b32 v11, v1, s16, s17 op_sel:[1,0]
  v_permlane16_b32 v12, v1, s16, s17 op_sel:[0,1]
  v_permlane16_b32 v13, v1, s16, s17 op_sel:[1,1]
  v_permlanex16_b32 v14, v2, s18, s19
  v_permlanex16_b32 v15, v2, s18, s19 op_sel:[1,0]
  v_permlanex16_b32 v16, v2, s18, s19 op_sel:[0,1]
  v_permlanex16_b32 v17, v2, s18, s19 op_sel:[1,1]",
            check: Check::Exact,
            reference: None,
            lds: false,
            ..Default::default()
        },
        Case {
            name: "SDWA f16 binary",
            body: "
  v_add_f16_sdwa v10, v5, v6 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:WORD_1 src1_sel:WORD_0
  v_add_f16_sdwa v11, v5, v6 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:WORD_1
  v_mul_f16_sdwa v12, -v6, |v7| dst_sel:WORD_0 dst_unused:UNUSED_PRESERVE src0_sel:WORD_1 src1_sel:WORD_1
  v_mul_f16_sdwa v13, v7, v8 dst_sel:WORD_1 dst_unused:UNUSED_PAD src0_sel:WORD_0 src1_sel:WORD_1
  v_sub_f16_sdwa v14, v5, v8 dst_sel:WORD_0 dst_unused:UNUSED_SEXT src0_sel:WORD_1 src1_sel:WORD_1
  v_max_f16_sdwa v15, v6, v7 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:WORD_0 src1_sel:WORD_1
  v_add_f16_sdwa v16, v5, v6 clamp dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1 src1_sel:WORD_1
  v_mul_f16_sdwa v17, v5, v6 mul:2 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:WORD_0 src1_sel:WORD_0",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                let h = |x: u32, hi: bool| interp::f16_to_f32((x >> if hi { 16 } else { 0 }) as u16);
                let q = |f: f32| interp::f32_to_f16(f) as u32;
                each(lv, |_, v| {
                    let (v5, v6, v7, v8) = (v[4], v[5], v[6], v[7]);
                    [
                        Some((v[0] & 0xffff) | q(h(v5, true) + h(v6, false)) << 16),
                        Some(q(h(v5, false) + h(v6, true))),
                        Some((v[2] & 0xffff_0000) | q(-h(v6, true) * h(v7, true).abs())),
                        Some(q(h(v7, false) * h(v8, true)) << 16),
                        Some(q(h(v5, true) - h(v8, true)) as u16 as i16 as i32 as u32),
                        Some((v6 & 0xffff) | q(h(v6, false).max(h(v7, true))) << 16),
                        Some(q((h(v5, true) + h(v6, true)).clamp(0.0, 1.0))),
                        Some((v[7] & 0xffff) | q(h(v5, false) * h(v6, false) * 2.0) << 16),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "SDWA f16 unary + conversions",
            body: "
  v_exp_f16_sdwa v10, v5 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:WORD_1
  v_exp_f16_sdwa v11, -v6 dst_sel:WORD_0 dst_unused:UNUSED_PAD src0_sel:WORD_0
  v_cvt_u16_f16_sdwa v12, v5 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:WORD_1
  v_cvt_i16_f16_sdwa v13, v6 dst_sel:WORD_0 dst_unused:UNUSED_SEXT src0_sel:WORD_1
  v_floor_f16_sdwa v14, v7 dst_sel:WORD_1 dst_unused:UNUSED_PAD src0_sel:WORD_1
  v_fract_f16_sdwa v15, v7 dst_sel:WORD_0 dst_unused:UNUSED_PRESERVE src0_sel:WORD_0
  v_log_f16_sdwa v16, |v8| dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1
  v_cvt_f16_u16_sdwa v17, v1 dst_sel:WORD_1 dst_unused:UNUSED_PAD src0_sel:BYTE_1",
            check: Check::F16(1),
            reference: None,
            lds: false,
            ..Default::default()
        },
        Case {
            name: "f16 unary VOP1/VOP3 + med3",
            body: "
  v_exp_f16 v10, v5
  v_log_f16_e64 v11, |v6| mul:2
  v_sin_f16 v12, v7
  v_cos_f16_e64 v13, v7 clamp
  v_trunc_f16 v14, v8
  v_rndne_f16_e64 v15, -v8 div:2
  v_ceil_f16 v16, v5
  v_med3_f16 v17, v5, v6, v7",
            check: Check::F16(1),
            reference: None,
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_cvt 16-bit ints + i16 compares",
            body: "
  v_cvt_u16_f16 v10, v5
  v_cvt_i16_f16_e64 v11, -v6
  v_cvt_f16_i16 v12, v1
  v_cvt_f16_u16_e64 v13, v2 clamp
  v_cmp_gt_i16_e64 SM30, v1, v2
  v_cmp_le_i16_e32 VCC, v3, v4
  v_cndmask_b32_e64 v14, 0, 1, SM30
  v_cndmask_b32_e64 v15, 0, 1, VCC
  v_cmp_lt_u16_e64 SM30, v1, v2
  v_cndmask_b32_e64 v16, 0, 1, SM30",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    let i16_ = |x: u32| x as u16 as i16;
                    [
                        None,
                        None,
                        Some(interp::f32_to_f16(i16_(v[0]) as f32) as u32),
                        None,
                        Some((i16_(v[0]) > i16_(v[1])) as u32),
                        Some((i16_(v[2]) <= i16_(v[3])) as u32),
                        Some(((v[0] as u16) < v[1] as u16) as u32),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "GLOBAL loads, stores, atomics",
            body: "
  v_and_b32 v20, 63, v1
  global_load_ubyte v10, v20, s[0:1]
  global_load_sbyte v11, v20, s[0:1] offset:1
  v_and_b32 v21, 62, v2
  global_load_ushort v12, v21, s[0:1]
  global_load_sshort v13, v21, s[0:1] offset:2
  v_add_co_u32 v22, VCC, 0x1000, s0
  v_add_co_ci_u32_e64 v23, VCC, s1, 0, VCC
  global_load_dwordx2 v[14:15], v[22:23], off offset:4
  s_waitcnt vmcnt(0)
  v_add_nc_u32 v24, 32, v100
  global_store_byte v24, v3, s[2:3] offset:1
  global_store_short v24, v4, s[2:3] offset:6
  v_mov_b32 v25, 0
  global_store_dword v24, v25, s[2:3] offset:16
  global_atomic_add v26, v24, v1, s[2:3] offset:16 glc
  global_atomic_cmpswap v27, v24, v[1:2], s[2:3] offset:16 glc
  s_waitcnt vmcnt(0)
  global_load_dword v16, v24, s[2:3] offset:16
  global_load_dword v17, v24, s[2:3]
  s_waitcnt vmcnt(0)
  v_add_nc_u32 v16, v16, v26",
            check: Check::Exact,
            reference: None,
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_movrels/movreld/movrelsd",
            body: "
  s_and_b32 m0, s16, 3
  v_movrels_b32 v10, v1
  s_mov_b32 m0, 1
  v_movreld_b32 v13, v4
  s_mov_b32 m0, 2
  v_movrelsd_b32 v11, v5
  s_mov_b32 m0, 0",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                let m = (sc[0] & 3) as usize;
                each(lv, |_, v| {
                    let mut o = *v;
                    o[0] = v[m];
                    o[4] = v[3];
                    // v14 <- v4 (movreld, m0 = 1); v13 <- v7 (movrelsd, m0 = 2:
                    // v[11+2] = v[5+2]).
                    o[3] = v[6];
                    all(o)
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_sub_co / v_subrev_co",
            body: "
  v_sub_co_u32 v10, VCC, v1, v2
  v_cndmask_b32_e64 v11, 0, 1, VCC
  v_subrev_co_u32 v12, SM30, v3, v4
  v_cndmask_b32_e64 v13, 0, 1, SM30
  v_sub_co_u32 v14, SM30, v1, v1
  v_cndmask_b32_e64 v15, 0, 1, SM30",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    [
                        Some(v[0].wrapping_sub(v[1])),
                        Some((v[1] > v[0]) as u32),
                        Some(v[3].wrapping_sub(v[2])),
                        Some((v[2] > v[3]) as u32),
                        Some(0),
                        Some(0),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_pk shifts",
            body: "
  v_pk_lshrrev_b16 v10, v1, v2
  v_pk_lshlrev_b16 v11, v1, v2
  v_pk_ashrrev_i16 v12, v1, v2
  v_pk_lshrrev_b16 v13, v1, v2 op_sel:[1,0] op_sel_hi:[0,1]
  v_pk_ashrrev_i16 v14, 4, v3",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    let pk = |a: u32, b: u32, op: u8| {
                        let h = |k: u32| {
                            let sh = (a >> (16 * k)) & 15;
                            let x = (b >> (16 * k)) & 0xffff;
                            (match op {
                                0 => x >> sh,
                                1 => x << sh,
                                _ => ((x as u16 as i16 as i32) >> sh) as u32,
                            }) & 0xffff
                        };
                        h(0) | h(1) << 16
                    };
                    let (a, b) = (v[0], v[1]);
                    // op_sel:[1,0] op_sel_hi:[0,1]: S0 lo <- a.hi, S0 hi <- a.lo.
                    let a2 = (a >> 16) | (a & 0xffff) << 16;
                    [
                        Some(pk(a, b, 0)),
                        Some(pk(a, b, 1)),
                        Some(pk(a, b, 2)),
                        Some(pk(a2, b, 0)),
                        None,
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "ds_append/consume + wrxchg/cmpst",
            body: "
  v_lshlrev_b32 v20, 2, v0
  v_add_nc_u32 v20, 64, v20
  ds_write_b32 v20, v1
  v_mov_b32 v21, 0
  ds_write_b32 v21, v21
  s_waitcnt lgkmcnt(0)
  s_barrier
  s_mov_b32 m0, 0
  s_mov_b32 exec_lo, s20
  s_mov_b32 exec_hi, s21
  ds_append v10
  ds_append v11
  s_mov_b32 exec_lo, s22
  s_mov_b32 exec_hi, s23
  ds_consume v12
  s_mov_bM EXEC, -1
  s_waitcnt lgkmcnt(0)
  ds_wrxchg_rtn_b32 v13, v20, v2
  ds_read_b32 v14, v20
  ds_cmpst_rtn_b32 v15, v20, v2, v3
  ds_cmpst_rtn_b32 v16, v20, v4, v3
  ds_read_b32 v17, v20
  s_waitcnt lgkmcnt(0)",
            check: Check::Exact,
            reference: None,
            lds: true,
            ..Default::default()
        },
        Case {
            name: "buffer_atomic_cmpswap",
            body: "
  s_mov_b32 s40, s2
  s_and_b32 s41, s3, 0xffff
  s_mov_b32 s42, 0x1000
  s_mov_b32 s43, 0x30000000
  v_add_nc_u32 v24, 32, v100
  buffer_store_dword v1, v24, s[40:43], 0 offen
  s_waitcnt vmcnt(0)
  buffer_atomic_cmpswap v[10:11], v24, s[40:43], 0 offen glc
  v_mov_b32 v26, v2
  v_mov_b32 v27, v1
  buffer_atomic_cmpswap v[26:27], v24, s[40:43], 0 offen glc
  s_waitcnt vmcnt(0)
  buffer_load_dword v12, v24, s[40:43], 0 offen
  s_waitcnt vmcnt(0)
  v_mov_b32 v13, v26",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    let mut o = all(*v);
                    // First compare fails (memory v1, compare v2), the second
                    // swaps v1 -> v2; both return the old value.
                    o[0] = Some(v[0]);
                    o[1] = Some(v[1]);
                    o[2] = Some(v[1]);
                    o[3] = Some(v[0]);
                    o
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            // GFX10 typed buffer loads convert per the V# FORMAT and apply
            // DST_SEL; the element (here 2 or 4 bytes, idxen * stride) need
            // not be dword aligned. Run-time V#s over the input buffer.
            name: "buffer_load_format (V# FORMAT, stride, sub-dword elements)",
            body: "
  s_and_b32 s41, s1, 0xffff
  s_mov_b32 s40, s0
  s_or_b32 s41, s41, 0x20000
  s_movk_i32 s42, 0x880
  s_mov_b32 s43, 0x0100bfac
  s_and_b32 s45, s1, 0xffff
  s_mov_b32 s44, s0
  s_or_b32 s45, s45, 0x40000
  s_movk_i32 s46, 0x440
  s_mov_b32 s47, 0x0101dfac
  s_mov_b64 s[48:49], s[40:41]
  s_mov_b32 s50, s42
  s_mov_b32 s51, 0x0100cfac
  s_mov_b64 s[52:53], s[44:45]
  s_mov_b32 s54, s46
  s_mov_b32 s55, 0x01038fac
  v_lshlrev_b32 v20, 5, v0
  v_lshlrev_b32 v22, 4, v0
  v_add_nc_u32 v21, 1, v20
  buffer_load_format_x v10, v21, s[40:43], 0 idxen
  v_add_nc_u32 v21, 4, v22
  buffer_load_format_xy v[11:12], v21, s[44:47], 0 idxen
  v_add_nc_u32 v21, 6, v20
  buffer_load_format_x v13, v21, s[48:51], 0 idxen
  v_add_nc_u32 v21, 1, v22
  buffer_load_format_xyzw v[14:17], v21, s[52:55], 0 idxen
  s_waitcnt vmcnt(0)",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    let f = |h: u32| interp::f16_to_f32(h as u16).to_bits();
                    let un = |b: u32| ((b & 0xff) as f32 * (1.0 / 255.0)).to_bits();
                    [
                        Some(v[0] >> 16),
                        Some(f(v[4] & 0xffff)),
                        Some(f(v[4] >> 16)),
                        Some(v[3] as u16 as i16 as i32 as u32),
                        Some(un(v[1])),
                        Some(un(v[1] >> 8)),
                        Some(un(v[1] >> 16)),
                        Some(un(v[1] >> 24)),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            // DST_SEL swizzle (Z, Y, X, 1), absent components (0, 0, 1),
            // sub-dword loads at odd addresses, a misaligned 32-bit element.
            name: "buffer_load DST_SEL, ubyte/sshort/sbyte/short_d16_hi, misaligned dword",
            body: "
  s_and_b32 s41, s1, 0xffff
  s_mov_b32 s40, s0
  s_or_b32 s41, s41, 0x40000
  s_movk_i32 s42, 0x440
  s_mov_b32 s43, 0x0103c32e
  s_and_b32 s45, s1, 0xffff
  s_mov_b32 s44, s0
  s_movk_i32 s46, 0x1100
  s_mov_b32 s47, 0x31014fac
  v_lshlrev_b32 v22, 4, v0
  v_add_nc_u32 v21, 2, v22
  buffer_load_format_xyzw v[10:13], v21, s[40:43], 0 idxen
  buffer_load_ubyte v14, v100, s[44:47], 0 offen offset:5
  buffer_load_sshort v15, v100, s[44:47], 0 offen offset:6
  buffer_load_sbyte v16, v100, s[44:47], 0 offen offset:3
  buffer_load_short_d16_hi v17, v100, s[44:47], 0 offen offset:2
  buffer_load_format_x v13, v100, s[44:47], 0 offen offset:2
  s_waitcnt vmcnt(0)",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    [
                        Some(v[2] >> 16 & 0xff),
                        Some(v[2] >> 8 & 0xff),
                        Some(v[2] & 0xff),
                        Some(v[0] >> 16 | v[1] << 16),
                        Some(v[1] >> 8 & 0xff),
                        Some((v[1] >> 16) as u16 as i16 as i32 as u32),
                        Some((v[0] >> 24) as u8 as i8 as i32 as u32),
                        Some(v[0] & 0xffff_0000 | v[7] & 0xffff),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            // Typed and sub-dword stores into bytes 32..63 of each lane's
            // output slot, read back as dwords: masked partial-dword writes
            // (neighbouring lanes and components share dwords).
            name: "buffer_store_format / store_byte / store_short (d16, d16_hi)",
            body: "
  s_and_b32 s41, s3, 0xffff
  s_mov_b32 s40, s2
  s_movk_i32 s42, 0x1000
  s_mov_b32 s43, 0x31016fac
  s_and_b32 s45, s3, 0xffff
  s_mov_b32 s44, s2
  s_or_b32 s45, s45, 0x20000
  s_movk_i32 s46, 0x800
  s_mov_b32 s47, 0x0100bfac
  s_and_b32 s49, s3, 0xffff
  s_mov_b32 s48, s2
  s_or_b32 s49, s49, 0x40000
  s_movk_i32 s50, 0x400
  s_mov_b32 s51, 0x01038fac
  s_and_b32 s53, s3, 0xffff
  s_mov_b32 s52, s2
  s_or_b32 s53, s53, 0x80000
  s_movk_i32 s54, 0x200
  s_mov_b32 s55, 0x01047fac
  s_mov_b64 s[56:57], s[48:49]
  s_mov_b32 s58, s50
  s_mov_b32 s59, 0x0103cfac
  v_add_nc_u32 v24, 32, v100
  v_mov_b32 v30, 0
  v_mov_b32 v31, 0
  v_mov_b32 v32, 0
  v_mov_b32 v33, 0
  buffer_store_dwordx4 v[30:33], v24, s[40:43], 0 offen
  buffer_store_dwordx4 v[30:33], v24, s[40:43], 0 offen offset:16
  s_waitcnt vmcnt(0)
  buffer_store_byte v1, v24, s[40:43], 0 offen offset:1
  buffer_store_short v2, v24, s[40:43], 0 offen offset:2
  buffer_store_byte_d16_hi v3, v24, s[40:43], 0 offen
  buffer_store_short_d16_hi v4, v24, s[40:43], 0 offen offset:6
  v_lshlrev_b32 v20, 5, v0
  v_add_nc_u32 v21, 20, v20
  buffer_store_format_x v1, v21, s[44:47], 0 idxen
  v_add_nc_u32 v21, 21, v20
  buffer_store_format_x v2, v21, s[44:47], 0 idxen
  v_mov_b32 v40, 0
  v_mov_b32 v41, 1.0
  v_mov_b32 v42, 0.5
  v_mov_b32 v43, -1.0
  v_lshlrev_b32 v22, 4, v0
  v_add_nc_u32 v21, 11, v22
  buffer_store_format_xyzw v[40:43], v21, s[48:51], 0 idxen
  v_lshlrev_b32 v23, 3, v0
  v_add_nc_u32 v25, 6, v23
  buffer_store_format_d16_xyzw v[5:6], v25, s[52:55], 0 idxen
  s_waitcnt vmcnt(0)
  buffer_load_dwordx4 v[10:13], v24, s[40:43], 0 offen
  buffer_load_dwordx2 v[14:15], v24, s[40:43], 0 offen offset:16
  buffer_load_format_d16_xyzw v[16:17], v21, s[56:59], 0 idxen
  s_waitcnt vmcnt(0)",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    [
                        Some(v[2] >> 16 & 0xff | (v[0] & 0xff) << 8 | (v[1] & 0xffff) << 16),
                        Some(v[3] & 0xffff_0000),
                        Some(v[0] & 0xffff | (v[1] & 0xffff) << 16),
                        Some(0x0080_ff00),
                        Some(v[4]),
                        Some(v[5]),
                        Some(0x00ff_0000),
                        Some(0x0000_0080),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "s_brev_b64",
            body: "
  s_brev_b64 s[30:31], s[16:17]
  s_brev_b64 s[32:33], 0x50ebc4bc
  s_brev_b64 s[34:35], -1
  s_brev_b64 s[36:37], 1
  v_mov_b32 v10, s30
  v_mov_b32 v11, s31
  v_mov_b32 v12, s32
  v_mov_b32 v13, s33
  v_mov_b32 v14, s34
  v_mov_b32 v15, s35
  v_mov_b32 v16, s36
  v_mov_b32 v17, s37",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                let r0 = (sc[0] as u64 | ((sc[1] as u64) << 32)).reverse_bits();
                let r1 = (0x50eb_c4bc_u64).reverse_bits();
                let r2 = u64::MAX.reverse_bits();
                let r3 = 1u64.reverse_bits();
                each(lv, |_, _| {
                    all([
                        r0 as u32,
                        (r0 >> 32) as u32,
                        r1 as u32,
                        (r1 >> 32) as u32,
                        r2 as u32,
                        (r2 >> 32) as u32,
                        r3 as u32,
                        (r3 >> 32) as u32,
                    ])
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "u16_nc_arith",
            body: "
  v_add_nc_u16 v10, v1, v2
  v_add_nc_u16_e64 v11, v1, v2 op_sel:[1,0,1]
  v_add_nc_u16_e64 v12, v1, v2 clamp
  v_sub_nc_u16_e64 v13, v1, v2 op_sel:[0,1,0] clamp
  v_mul_lo_u16 v14, v1, v2
  v_mul_lo_u16 v15, v1, v2 op_sel:[1,1,1]
  v_sub_nc_u16 v16, v3, v4
  v_add_nc_u16_e64 v17, v3, 0xffff clamp",
            check: Check::Exact,
            reference: Some(|lv, _, _| {
                each(lv, |_, v| {
                    let lo = |x: u32| (x & 0xffff) as u16;
                    let hi = |x: u32| (x >> 16) as u16;
                    let put_lo = |old: u32, x: u16| (old & 0xffff_0000) | x as u32;
                    let put_hi = |old: u32, x: u16| (old & 0x0000_ffff) | ((x as u32) << 16);
                    // Frame initializes v10..v17 from v1..v8 = v[0..8].
                    all([
                        put_lo(v[0], lo(v[0]).wrapping_add(lo(v[1]))),
                        put_hi(v[1], hi(v[0]).wrapping_add(lo(v[1]))),
                        put_lo(v[2], lo(v[0]).saturating_add(lo(v[1]))),
                        put_lo(v[3], lo(v[0]).saturating_sub(hi(v[1]))),
                        put_lo(v[4], lo(v[0]).wrapping_mul(lo(v[1]))),
                        put_hi(v[5], hi(v[0]).wrapping_mul(hi(v[1]))),
                        put_lo(v[6], lo(v[2]).wrapping_sub(lo(v[3]))),
                        put_lo(v[7], lo(v[2]).saturating_add(0xffff)),
                    ])
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "v_xnor_b32",
            body: "
  v_xnor_b32 v10, v1, v2
  v_xnor_b32 v11, s16, v2
  v_xnor_b32 v12, 0xa5a55a5a, v3",
            check: Check::Exact,
            reference: Some(|lv, sc, _| {
                each(lv, |_, v| {
                    [
                        Some(!(v[0] ^ v[1])),
                        Some(!(sc[0] ^ v[1])),
                        Some(!(0xa5a5_5a5a ^ v[2])),
                        Some(v[3]),
                        Some(v[4]),
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
        Case {
            name: "ds_bpermute_b32",
            body: "
  // Target lane = (v1 ^ v0) * 4 (tests dynamic cross-lane + wave64 cross-half pulls).
  v_xor_b32 v20, v1, v0
  v_lshlrev_b32 v20, 2, v20
  ds_bpermute_b32 v10, v20, v1
  ds_bpermute_b32 v11, v20, v2 offset:16
  ds_bpermute_b32 v12, v20, v12
  // Partial EXEC mask: inactive source lanes must return 0, inactive dst lanes keep old v13.
  s_mov_bM EXEC, SM20
  ds_bpermute_b32 v13, v20, v4
  s_mov_bM EXEC, -1",
            check: Check::Exact,
            reference: Some(|lv, sc, ws| {
                let exec = if ws == 64 {
                    sc[4] as u64 | ((sc[5] as u64) << 32)
                } else {
                    sc[4] as u64
                };
                each(lv, |l, v| {
                    let addr = (v[0] ^ l as u32).wrapping_mul(4);
                    let src0 = ((addr >> 2) as usize) & (ws - 1);
                    let src1 = ((addr.wrapping_add(16) >> 2) as usize) & (ws - 1);
                    let active = (exec >> l) & 1 != 0;
                    let src_active = (exec >> src0) & 1 != 0;
                    let v13 = if active {
                        if src_active { lv[src0][3] } else { 0 }
                    } else {
                        v[3]
                    };
                    [
                        Some(lv[src0][0]),
                        Some(lv[src1][1]),
                        Some(lv[src0][2]),
                        Some(v13),
                        Some(v[4]),
                        Some(v[5]),
                        Some(v[6]),
                        Some(v[7]),
                    ]
                })
            }),
            lds: false,
            ..Default::default()
        },
    ]
}

// ------------------------------------------------------------------- test
#[test]
fn new_ops_match_reference_interpreter_and_gpu() {
    let Some((failures, _)) = run_suite(cases(), "VISPOT_OPS_CASE") else {
        return;
    };
    assert!(
        failures.is_empty(),
        "{} failures:\n{}",
        failures.len(),
        failures.join("\n")
    );
}

/// `abi::PC_DIAG`: a dispatch loop that reaches 2^16 trips records its
/// block, trip count and SGPRs, and its results do not change.
#[test]
fn loop_diagnostic_record_on_gpu() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not found");
        return;
    };
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with subgroup size 32");
        return;
    };
    let body = "
  s_mov_b32 s40, 0
  s_mov_b32 s41, 0x5eed
.Lspin:
  s_add_u32 s40, s40, 1
  s_cmp_lg_u32 s40, 0x30000
  s_cbranch_scc1 .Lspin
  v_mov_b32 v10, s40";
    let code = assemble(&mc, &objcopy, body, false);
    let cp = program(&code, false, false);
    let fe = vispot_rdna2::translator::title_compute_frontend(&cp).expect("frontend");
    let m = emit(&fe, EmitOptions::default()).expect("emit");
    spirv_val(&m.words).expect("spirv-val");
    let (_, _, input) = inputs(1, 32, None);
    let out = g.run(&m, &input).expect("GPU run");
    let w = |at: usize| u32::from_le_bytes(out[at..at + 4].try_into().unwrap());
    // The loop ran to the end: the record does not stop it.
    assert_eq!(out_words(&out, 32)[5][0], 0x30000);
    let d = |k: u32| w(DIAG_AT + 4 * k as usize);
    assert_eq!(d(2), abi::DIAG_MAGIC, "record written");
    assert_eq!(d(0), 32, "every invocation reached the threshold once");
    assert_eq!(d(4), 1 << 16, "trip count");
    let spin = fe
        .cfg
        .blocks
        .iter()
        .position(|b| {
            b.succs.iter().any(|s| {
                s.0 == fe
                    .cfg
                    .blocks
                    .iter()
                    .position(|x| x.start == b.start)
                    .unwrap()
            })
        })
        .expect("loop block");
    assert_eq!(d(3) as usize, spin, "block of the loop");
    assert_eq!(d(abi::DIAG_SGPR_DWORD + 41), 0x5eed, "s41");
    let s40 = d(abi::DIAG_SGPR_DWORD + 40);
    assert!(s40 > 0 && s40 < 0x30000, "s40 mid-loop: {s40:#x}");
}

/// Multi-wave partial workgroup (`[9, 9, 1]` = 81 threads, wave32 and wave64):
/// verifies `tidig_comp_cnt = 1` 2D thread IDs, `s_barrier` + LDS across waves
/// without hanging on padded lanes, and that tail lanes (81..padded) stay
/// masked out of `EXEC` and never write to LDS or output memory.
#[test]
fn multi_wave_partial_group_matches_interpreter() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not found");
        return;
    };
    let gpu = Gpu::new();
    let src = "
.text
  v_mul_lo_u32 v2, v1, 9
  v_add_nc_u32 v2, v2, v0
  v_lshlrev_b32 v3, 2, v2
  v_xor_b32 v4, v2, 0x55aa
  ds_write_b32 v3, v4
  s_waitcnt lgkmcnt(0)
  s_barrier
  v_sub_nc_u32 v5, 80, v2
  v_lshlrev_b32 v6, 2, v5
  ds_read_b32 v7, v6
  s_waitcnt lgkmcnt(0)
  v_lshlrev_b32 v8, 4, v2
  v_mov_b32 v10, v0
  v_mov_b32 v11, v1
  v_mov_b32 v12, v2
  v_mov_b32 v13, v7
  global_store_dwordx4 v8, v[10:13], s[2:3]
  s_endpgm
";
    for wave64 in [false, true] {
        let d = tmp_dir();
        let (s, o, b) = (d.join("pw.s"), d.join("pw.o"), d.join("pw.bin"));
        std::fs::write(&s, src).unwrap();
        let attr = if wave64 {
            "+wavefrontsize64"
        } else {
            "+wavefrontsize32"
        };
        let r = std::process::Command::new(&mc)
            .args(["-arch=amdgcn", "-mcpu=gfx1030", &format!("-mattr={attr}")])
            .args(["-filetype=obj", "-o"])
            .arg(&o)
            .arg(&s)
            .output()
            .unwrap();
        assert!(
            r.status.success(),
            "llvm-mc:\n{}",
            String::from_utf8_lossy(&r.stderr)
        );
        let r = std::process::Command::new(&objcopy)
            .args(["-O", "binary", "--only-section=.text"])
            .arg(&o)
            .arg(&b)
            .output()
            .unwrap();
        assert!(r.status.success(), "objcopy failed");
        let code = std::fs::read(&b).unwrap();
        let _ = std::fs::remove_dir_all(&d);

        let cp = vispot_rdna2::fssm::ComputeProgram {
            record: 0,
            code: &code,
            wave32: !wave64,
            user_sgprs: 4,
            // 4 user SGPRs, tidig_comp_cnt = 1 (v0=x, v1=y), 1024 bytes LDS (2 * 512).
            rsrc2: (4 << 1) | (1 << 11) | (2 << 15),
            threads: [9, 9, 1],
            bindings: [0u8, 2]
                .iter()
                .map(|&u| vispot_rdna2::accc::HwBinding {
                    kind: 0x102,
                    table_dword_offset: 0,
                    register: u as u32,
                    dimension: 0,
                    dwords: 2,
                    user_sgpr: u,
                    root_param: u / 2,
                })
                .collect(),
        };
        let fe = vispot_rdna2::translator::title_compute_frontend(&cp).expect("frontend");
        let m = emit(&fe, EmitOptions::default()).expect("emit");
        assert_eq!(
            m.local_size,
            [if wave64 { 64 } else { 96 }, 1, 1],
            "padded local_size"
        );
        spirv_val(&m.words).expect("spirv-val");
        let input = vec![0u8; IN_BYTES];
        let cpu = run_cpu(&fe, &input, false).expect("cpu run");
        let check_out = |out: &[u8], who: &str| {
            let rd = |at: usize| u32::from_le_bytes(out[at..at + 4].try_into().unwrap());
            for tid in 0..81usize {
                let want = [
                    (tid % 9) as u32,
                    (tid / 9) as u32,
                    tid as u32,
                    (80 - tid as u32) ^ 0x55aa,
                ];
                let got = [
                    rd(tid * 16),
                    rd(tid * 16 + 4),
                    rd(tid * 16 + 8),
                    rd(tid * 16 + 12),
                ];
                assert_eq!(got, want, "{who} wave64={wave64} tid {tid}");
            }
            for tail in 81..128usize {
                for k in 0..4 {
                    assert_eq!(
                        rd(tail * 16 + k * 4),
                        0,
                        "{who} wave64={wave64} tail lane {tail} wrote memory"
                    );
                }
            }
        };
        check_out(&cpu, "cpu");
        if let Some(g) = &gpu {
            let g_out = g.run(&m, &input).expect("gpu run");
            check_out(&g_out, "gpu");
            assert_eq!(
                &cpu[..128 * 16],
                &g_out[..128 * 16],
                "wave64={wave64} CPU vs GPU mismatch"
            );
        }
    }
}

/// The code-table tail case embeds only [.Ltab, end) (32 bytes plus the
/// frame epilogue), the long-branch case (s_sub_u32 after s_getpc_b64) the
/// whole image.
#[test]
fn code_table_embeds_tail_only_when_every_getpc_adds_a_literal() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not available");
        return;
    };
    let all = cases();
    for (name, tail) in [
        ("s_getpc_b64 code table tail", true),
        ("s_getpc_b64 code tables + long branch", false),
    ] {
        let case = all.iter().find(|c| c.name == name).expect("case");
        let code = assemble(&mc, &objcopy, case.body, false);
        let cp = program(&code, false, false);
        let fe = vispot_rdna2::translator::title_compute_frontend(&cp).expect("frontend");
        let floor = vispot_rdna2::spirv::code_table_floor(&fe);
        let len = fe.accc.code_section.len() as u64;
        if tail {
            assert!(
                floor > 0 && len - floor < 96,
                "{name}: floor {floor} of {len}"
            );
        } else {
            assert_eq!(floor, 0, "{name}");
        }
        assert_eq!(vispot_rdna2::spirv::code_table_key_tag(&fe), "-ct1");
    }
}

/// Assembles a whole program (no frame) for `-mcpu=gfx1030`.
fn assemble_program(mc: &str, objcopy: &str, src: &str, wave64: bool) -> Vec<u8> {
    let d = tmp_dir();
    let (s, o, b) = (d.join("p.s"), d.join("p.o"), d.join("p.bin"));
    std::fs::write(&s, src).unwrap();
    let attr = if wave64 {
        "+wavefrontsize64"
    } else {
        "+wavefrontsize32"
    };
    let r = std::process::Command::new(mc)
        .args(["-arch=amdgcn", "-mcpu=gfx1030", &format!("-mattr={attr}")])
        .args(["-filetype=obj", "-o"])
        .arg(&o)
        .arg(&s)
        .output()
        .unwrap();
    assert!(
        r.status.success(),
        "llvm-mc:\n{}",
        String::from_utf8_lossy(&r.stderr)
    );
    let r = std::process::Command::new(objcopy)
        .args(["-O", "binary", "--only-section=.text"])
        .arg(&o)
        .arg(&b)
        .output()
        .unwrap();
    assert!(r.status.success(), "objcopy failed");
    let code = std::fs::read(&b).unwrap();
    let _ = std::fs::remove_dir_all(&d);
    code
}

/// Host side of `D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS` (abi.rs ABI
/// 10): `n` total threads per dimension run as `ceil(n / group)` groups.
fn thread_groups(n: [u32; 3], group: [u32; 3]) -> [u32; 3] {
    [0, 1, 2].map(|d| n[d].div_ceil(group[d].max(1)))
}

/// Thread-count dispatches (GDKX `D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS`,
/// abi.rs ABI 10): the host launches `ceil(n / group)` groups and writes `n`
/// to `PC_THREAD_LIMIT`; exactly the threads with global id `< n` run, as on
/// the console, whose last group per dimension is partial.
///  * 1D, group 64: n = 128 (exact multiple), 100 and 1 (non-multiples).
///  * 2D, group 8x8 (`tidig_comp_cnt` 1): n = (10, 3), (16, 8) and (1, 1).
///  * 256-thread group with LDS and `s_barrier`, n = 3: waves with no live
///    lane start exited and the barrier does not hang.
///  * `thread_limit` 0 (an ordinary dispatch): every lane of every group runs.
#[test]
fn thread_count_dispatch_masks_tail_lanes() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not found");
        return;
    };
    let gpu = Gpu::new();
    // s[0:1] input, s[2:3] output, s4 = TGID.x, s5 = TGID.y.
    let one_d = "
.text
  s_lshl_b32 s6, s4, 6
  v_add_nc_u32 v1, s6, v0
  v_lshlrev_b32 v2, 2, v1
  v_add_nc_u32 v3, 0x1000, v1
  global_store_dword v2, v3, s[2:3]
  s_endpgm
";
    let two_d = "
.text
  s_lshl_b32 s6, s4, 3
  s_lshl_b32 s7, s5, 3
  v_add_nc_u32 v2, s6, v0
  v_add_nc_u32 v3, s7, v1
  v_lshlrev_b32 v4, 4, v3
  v_add_nc_u32 v4, v4, v2
  v_lshlrev_b32 v5, 2, v4
  v_lshlrev_b32 v6, 8, v3
  v_add_nc_u32 v6, v6, v2
  v_add_nc_u32 v6, 0x20000, v6
  global_store_dword v5, v6, s[2:3]
  s_endpgm
";
    let barrier = "
.text
  v_lshlrev_b32 v2, 2, v0
  v_add_nc_u32 v3, 7, v0
  ds_write_b32 v2, v3
  s_waitcnt lgkmcnt(0)
  s_barrier
  v_xor_b32 v4, 1, v0
  v_lshlrev_b32 v4, 2, v4
  ds_read_b32 v5, v4
  s_waitcnt lgkmcnt(0)
  global_store_dword v2, v5, s[2:3]
  s_endpgm
";
    struct Case {
        name: &'static str,
        src: &'static str,
        threads: [u32; 3],
        rsrc2: u32,
        n: [u32; 3],
        limit: bool,
        want: fn([u32; 3], usize) -> u32,
    }
    let tgx = 1 << 7;
    let tgy = 1 << 8;
    let r1 = (4 << 1) | tgx;
    let r2 = (4 << 1) | tgx | tgy | (1 << 11);
    let rb = (4 << 1) | (2 << 15); // 1 KiB LDS
    let w1: fn([u32; 3], usize) -> u32 = |n, i| {
        if (i as u32) < n[0] {
            0x1000 + i as u32
        } else {
            0
        }
    };
    let w2: fn([u32; 3], usize) -> u32 = |n, i| {
        let (x, y) = (i as u32 % 16, i as u32 / 16);
        if x < n[0] && y < n[1] {
            0x20000 + (y << 8) + x
        } else {
            0
        }
    };
    // Lane i reads lane i ^ 1's LDS word: both must have written it. With
    // n = 3, lane 2 reads lane 3, which never ran (LDS starts undefined; only
    // lanes 0 and 1 are checked).
    let wb: fn([u32; 3], usize) -> u32 = |_, i| match i {
        0 => 8,
        1 => 7,
        2 => u32::MAX,
        _ => 0,
    };
    let cases = [
        Case {
            name: "1d exact 128",
            src: one_d,
            threads: [64, 1, 1],
            rsrc2: r1,
            n: [128, 1, 1],
            limit: true,
            want: w1,
        },
        Case {
            name: "1d 100",
            src: one_d,
            threads: [64, 1, 1],
            rsrc2: r1,
            n: [100, 1, 1],
            limit: true,
            want: w1,
        },
        Case {
            name: "1d 1",
            src: one_d,
            threads: [64, 1, 1],
            rsrc2: r1,
            n: [1, 1, 1],
            limit: true,
            want: w1,
        },
        Case {
            name: "1d unbounded",
            src: one_d,
            threads: [64, 1, 1],
            rsrc2: r1,
            n: [128, 1, 1],
            limit: false,
            want: w1,
        },
        Case {
            name: "2d 10x3",
            src: two_d,
            threads: [8, 8, 1],
            rsrc2: r2,
            n: [10, 3, 1],
            limit: true,
            want: w2,
        },
        Case {
            name: "2d exact 16x8",
            src: two_d,
            threads: [8, 8, 1],
            rsrc2: r2,
            n: [16, 8, 1],
            limit: true,
            want: w2,
        },
        Case {
            name: "2d 1x1",
            src: two_d,
            threads: [8, 8, 1],
            rsrc2: r2,
            n: [1, 1, 1],
            limit: true,
            want: w2,
        },
        Case {
            name: "barrier 3 of 256",
            src: barrier,
            threads: [256, 1, 1],
            rsrc2: rb,
            n: [3, 1, 1],
            limit: true,
            want: wb,
        },
    ];
    let mut gpu_runs = 0;
    for c in &cases {
        for wave64 in [false, true] {
            let code = assemble_program(&mc, &objcopy, c.src, wave64);
            let cp = vispot_rdna2::fssm::ComputeProgram {
                record: 0,
                code: &code,
                wave32: !wave64,
                user_sgprs: 4,
                rsrc2: c.rsrc2,
                threads: c.threads,
                bindings: [0u8, 2]
                    .iter()
                    .map(|&u| vispot_rdna2::accc::HwBinding {
                        kind: 0x102,
                        table_dword_offset: 0,
                        register: u as u32,
                        dimension: 0,
                        dwords: 2,
                        user_sgpr: u,
                        root_param: u / 2,
                    })
                    .collect(),
            };
            let fe = vispot_rdna2::translator::title_compute_frontend(&cp).expect("frontend");
            let m = emit(&fe, EmitOptions::default()).expect("emit");
            let group = c.threads;
            assert_eq!(m.group_size, group, "{} group_size", c.name);
            spirv_val(&m.words).expect("spirv-val");
            let Some(g) = &gpu else { continue };
            let groups = thread_groups(c.n, group);
            let limit = if c.limit { c.n } else { [0; 3] };
            let out = g
                .run_dispatch(&m, &[0u8; IN_BYTES], groups, limit)
                .unwrap_or_else(|e| panic!("{} wave64={wave64}: {e}", c.name));
            let rd = |i: usize| u32::from_le_bytes(out[4 * i..4 * i + 4].try_into().unwrap());
            for i in 0..1024 {
                let want = (c.want)(c.n, i);
                if want == u32::MAX {
                    continue;
                }
                assert_eq!(rd(i), want, "{} wave64={wave64} word {i}", c.name);
            }
            gpu_runs += 1;
        }
    }
    eprintln!("thread-count dispatch: {gpu_runs} GPU runs checked");
}

#[test]
fn thread_groups_round_up() {
    assert_eq!(thread_groups([128, 1, 1], [64, 1, 1]), [2, 1, 1]);
    assert_eq!(thread_groups([100, 1, 1], [64, 1, 1]), [2, 1, 1]);
    assert_eq!(thread_groups([1, 1, 1], [64, 1, 1]), [1, 1, 1]);
    assert_eq!(thread_groups([10, 3, 1], [8, 8, 1]), [2, 1, 1]);
    assert_eq!(thread_groups([16, 9, 2], [8, 8, 1]), [2, 2, 2]);
    assert_eq!(thread_groups([0, 1, 1], [64, 1, 1]), [0, 1, 1]);
}
