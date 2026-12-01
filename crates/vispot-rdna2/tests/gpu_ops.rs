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

use ash::vk;
use vispot_rdna2::abi;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp::{self, Dispatch, Images, Memory};
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};

const LANE_BYTES: usize = 64;
const SCALAR_AT: usize = 0x1000;
const IN_BYTES: usize = SCALAR_AT + 0x100;
/// Lane outputs, then the loop diagnostic record (`abi::PC_DIAG`).
const DIAG_AT: usize = 0x1000;
const OUT_BYTES: usize = DIAG_AT + abi::DIAG_RECORD_BYTES as usize;

type Lanes = Vec<[u32; 8]>;
/// Reference: (per-lane inputs v1..v8, scalars s16..s23, wave size) ->
/// expected v10..v17 per lane (`None` = not checked).
type Reference = fn(&Lanes, &[u32; 8], usize) -> Vec<[Option<u32>; 8]>;

#[derive(Clone, Copy, PartialEq)]
enum Check {
    Exact,
    /// f16 halves within this many ulps (both-NaN equal).
    F16(u32),
}

struct Case {
    name: &'static str,
    body: &'static str,
    check: Check,
    reference: Option<Reference>,
    lds: bool,
}

// --------------------------------------------------------------- assembly
fn tool(name: &str) -> Option<String> {
    let exe = std::env::var(name.to_uppercase().replace('-', "_")).unwrap_or_else(|_| name.into());
    std::process::Command::new(&exe)
        .arg("--version")
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|_| exe)
}

fn tmp_dir() -> std::path::PathBuf {
    let d = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!(
        "gpu-ops-{}-{:?}",
        std::process::id(),
        std::thread::current().id()
    ));
    std::fs::create_dir_all(&d).unwrap();
    d
}

/// Substitutes the wave-size tokens: `VCC`, `EXEC`, `_bM` (mask op width),
/// `SM<n>` (lane-mask SGPR operand at s<n>).
fn wave_text(src: &str, wave64: bool) -> String {
    let mut out = src
        .replace("VCC", if wave64 { "vcc" } else { "vcc_lo" })
        .replace("EXEC", if wave64 { "exec" } else { "exec_lo" })
        .replace("_bM", if wave64 { "_b64" } else { "_b32" });
    while let Some(p) = out.find("SM") {
        let digits: String = out[p + 2..]
            .chars()
            .take_while(|c| c.is_ascii_digit())
            .collect();
        let n: u32 = digits.parse().unwrap();
        let rep = if wave64 {
            format!("s[{n}:{}]", n + 1)
        } else {
            format!("s{n}")
        };
        out.replace_range(p..p + 2 + digits.len(), &rep);
    }
    out
}

fn assemble(mc: &str, objcopy: &str, body: &str, wave64: bool) -> Vec<u8> {
    let frame = format!(
        "
.text
  v_lshlrev_b32 v100, 6, v0
  global_load_dwordx4 v[1:4], v100, s[0:1]
  global_load_dwordx4 v[5:8], v100, s[0:1] offset:16
  v_mov_b32 v101, 0x{SCALAR_AT:x}
  global_load_dwordx4 v[90:93], v101, s[0:1]
  global_load_dwordx4 v[94:97], v101, s[0:1] offset:16
  s_waitcnt vmcnt(0)
  v_readfirstlane_b32 s16, v90
  v_readfirstlane_b32 s17, v91
  v_readfirstlane_b32 s18, v92
  v_readfirstlane_b32 s19, v93
  v_readfirstlane_b32 s20, v94
  v_readfirstlane_b32 s21, v95
  v_readfirstlane_b32 s22, v96
  v_readfirstlane_b32 s23, v97
  v_mov_b32 v10, v1
  v_mov_b32 v11, v2
  v_mov_b32 v12, v3
  v_mov_b32 v13, v4
  v_mov_b32 v14, v5
  v_mov_b32 v15, v6
  v_mov_b32 v16, v7
  v_mov_b32 v17, v8
{body}
  s_mov_bM EXEC, -1
  global_store_dwordx4 v100, v[10:13], s[2:3]
  global_store_dwordx4 v100, v[14:17], s[2:3] offset:16
  s_endpgm
"
    );
    let text = wave_text(&frame, wave64);
    let d = tmp_dir();
    let (s, o, b) = (d.join("t.s"), d.join("t.o"), d.join("t.bin"));
    std::fs::write(&s, &text).unwrap();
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
        "llvm-mc:\n{}\n{text}",
        String::from_utf8_lossy(&r.stderr)
    );
    let r = std::process::Command::new(objcopy)
        .args(["-O", "binary", "--only-section=.text"])
        .arg(&o)
        .arg(&b)
        .output()
        .unwrap();
    assert!(r.status.success(), "objcopy failed");
    let bytes = std::fs::read(&b).unwrap();
    let _ = std::fs::remove_dir_all(&d);
    bytes
}

fn spirv_val(words: &[u32]) -> Result<(), String> {
    let Some(val) = tool("spirv-val") else {
        return Ok(());
    };
    let d = tmp_dir();
    let p = d.join("m.spv");
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    std::fs::write(&p, bytes).unwrap();
    let out = std::process::Command::new(val)
        .args(["--target-env", "vulkan1.3"])
        .arg(&p)
        .output()
        .unwrap();
    let _ = std::fs::remove_dir_all(&d);
    if out.status.success() {
        Ok(())
    } else {
        Err(String::from_utf8_lossy(&out.stderr).into_owned())
    }
}

// ----------------------------------------------------------------- inputs
struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
    fn f16(&mut self) -> u32 {
        let x = (self.next() % 2048) as f32 / 256.0 - 4.0;
        interp::f32_to_f16(x) as u32
    }
}

fn inputs(seed: u64, lanes: usize) -> (Lanes, [u32; 8], Vec<u8>) {
    let mut r = Rng(seed | 1);
    let lv: Lanes = (0..lanes)
        .map(|_| {
            let mut v = [0u32; 8];
            for (k, x) in v.iter_mut().enumerate() {
                *x = if k < 4 {
                    r.next()
                } else {
                    r.f16() | r.f16() << 16
                };
            }
            v
        })
        .collect();
    let mut sc = [0u32; 8];
    for x in sc.iter_mut() {
        *x = r.next();
    }
    let mut bytes = vec![0u8; IN_BYTES];
    for (l, v) in lv.iter().enumerate() {
        for (k, x) in v.iter().enumerate() {
            let at = l * LANE_BYTES + 4 * k;
            bytes[at..at + 4].copy_from_slice(&x.to_le_bytes());
        }
    }
    for (k, x) in sc.iter().enumerate() {
        let at = SCALAR_AT + 4 * k;
        bytes[at..at + 4].copy_from_slice(&x.to_le_bytes());
    }
    (lv, sc, bytes)
}

fn out_words(b: &[u8], lanes: usize) -> Vec<[u32; 8]> {
    (0..lanes)
        .map(|l| {
            let mut v = [0u32; 8];
            for (k, x) in v.iter_mut().enumerate() {
                let at = l * LANE_BYTES + 4 * k;
                *x = u32::from_le_bytes(b[at..at + 4].try_into().unwrap());
            }
            v
        })
        .collect()
}

fn f16_close(a: u16, b: u16, ulps: u32) -> bool {
    let nan = |h: u16| h & 0x7c00 == 0x7c00 && h & 0x3ff != 0;
    if nan(a) || nan(b) {
        return nan(a) && nan(b);
    }
    if a == b || (a & 0x7fff == 0 && b & 0x7fff == 0) {
        return true;
    }
    // Transcendentals (sin/cos of whole revolutions): absolute error of the
    // f32 evaluation below 2^-12 lands in f16 denormals.
    let (fa, fb) = (interp::f16_to_f32(a), interp::f16_to_f32(b));
    if fa.abs() < 1.0 / 4096.0 && fb.abs() < 1.0 / 4096.0 {
        return true;
    }
    if (a ^ b) & 0x8000 != 0 {
        return false;
    }
    ((a & 0x7fff) as i32 - (b & 0x7fff) as i32).unsigned_abs() <= ulps
}

fn same(a: u32, b: u32, c: Check) -> bool {
    match c {
        Check::Exact => a == b,
        Check::F16(u) => {
            f16_close(a as u16, b as u16, u) && f16_close((a >> 16) as u16, (b >> 16) as u16, u)
        }
    }
}

// --------------------------------------------------------------- programs
fn frontend_bytes(code: &[u8]) -> &[u8] {
    code
}

fn run_cpu(fe: &vispot_rdna2::translator::Frontend, input: &[u8]) -> Result<Vec<u8>, String> {
    let (ia, oa) = (0x10_0000_0000u64, 0x20_0000_0000u64);
    let mut mem = Memory::default();
    mem.regions.push((ia, input.to_vec()));
    mem.regions.push((oa, vec![0; OUT_BYTES]));
    mem.regions.push((0x7f_0000_0000, vec![0; 4096]));
    let mut user = [0u32; 16];
    user[0] = ia as u32;
    user[1] = (ia >> 32) as u32;
    user[2] = oa as u32;
    user[3] = (oa >> 32) as u32;
    let d = Dispatch {
        user_sgprs: user,
        table_window: 0x7f_0000_0000,
        groups: [1, 1, 1],
        budget: 1_000_000,
        ftz32: false,
    };
    interp::run(fe, &mut mem, &mut Images::default(), &d).map_err(|e| format!("{e:?}"))?;
    Ok(mem.regions[1].1.clone())
}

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
        },
    ]
}

// ----------------------------------------------------------------- Vulkan
struct Gpu {
    _entry: ash::Entry,
    _instance: ash::Instance,
    dev: ash::Device,
    queue: vk::Queue,
    qfam: u32,
    mem_props: vk::PhysicalDeviceMemoryProperties,
    name: String,
}

impl Gpu {
    fn new() -> Option<Gpu> {
        unsafe {
            let entry = ash::Entry::load().ok()?;
            let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_3);
            let instance = entry
                .create_instance(
                    &vk::InstanceCreateInfo::default().application_info(&app),
                    None,
                )
                .ok()?;
            let want = std::env::var("VISPOT_GPU").ok();
            let mut devs: Vec<(i32, vk::PhysicalDevice, String)> = instance
                .enumerate_physical_devices()
                .ok()?
                .into_iter()
                .map(|p| {
                    let pr = instance.get_physical_device_properties(p);
                    let name = pr
                        .device_name_as_c_str()
                        .map(|c| c.to_string_lossy().into_owned())
                        .unwrap_or_default();
                    let rank = match pr.device_type {
                        vk::PhysicalDeviceType::DISCRETE_GPU => 0,
                        vk::PhysicalDeviceType::INTEGRATED_GPU => 1,
                        _ => 2,
                    } - if want.as_ref().is_some_and(|w| name.contains(w.as_str())) {
                        10
                    } else {
                        0
                    };
                    (rank, p, name)
                })
                .filter(|d| {
                    instance.get_physical_device_properties(d.1).api_version >= vk::API_VERSION_1_3
                })
                .collect();
            devs.sort_by_key(|d| d.0);
            let (_, pdev, name) = devs.into_iter().next()?;
            let qfam = instance
                .get_physical_device_queue_family_properties(pdev)
                .iter()
                .position(|q| q.queue_flags.contains(vk::QueueFlags::COMPUTE))?
                as u32;
            let mut sp = vk::PhysicalDeviceSubgroupSizeControlProperties::default();
            let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut sp);
            instance.get_physical_device_properties2(pdev, &mut p2);
            if sp.min_subgroup_size > 32 || sp.max_subgroup_size < 32 {
                return None;
            }
            let prio = [1.0f32];
            let qci = [vk::DeviceQueueCreateInfo::default()
                .queue_family_index(qfam)
                .queue_priorities(&prio)];
            let mut f12 = vk::PhysicalDeviceVulkan12Features::default()
                .buffer_device_address(true)
                .descriptor_indexing(true)
                .runtime_descriptor_array(true)
                .descriptor_binding_partially_bound(true)
                .shader_sampled_image_array_non_uniform_indexing(true)
                .shader_storage_image_array_non_uniform_indexing(true);
            let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
                .subgroup_size_control(true)
                .compute_full_subgroups(true);
            let core = vk::PhysicalDeviceFeatures::default()
                .shader_int64(true)
                .shader_storage_image_read_without_format(true)
                .shader_storage_image_write_without_format(true);
            let dci = vk::DeviceCreateInfo::default()
                .queue_create_infos(&qci)
                .enabled_features(&core)
                .push_next(&mut f12)
                .push_next(&mut f13);
            let dev = instance.create_device(pdev, &dci, None).ok()?;
            let queue = dev.get_device_queue(qfam, 0);
            let mem_props = instance.get_physical_device_memory_properties(pdev);
            Some(Gpu {
                _entry: entry,
                _instance: instance,
                dev,
                queue,
                qfam,
                mem_props,
                name,
            })
        }
    }

    unsafe fn buffer(&self, size: usize) -> (vk::Buffer, vk::DeviceMemory, u64, *mut u8) {
        unsafe {
            let b = self
                .dev
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size as u64).usage(
                        vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                            | vk::BufferUsageFlags::STORAGE_BUFFER,
                    ),
                    None,
                )
                .unwrap();
            let req = self.dev.get_buffer_memory_requirements(b);
            let want =
                vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
            let ty = (0..self.mem_props.memory_type_count)
                .find(|&k| {
                    req.memory_type_bits >> k & 1 != 0
                        && self.mem_props.memory_types[k as usize]
                            .property_flags
                            .contains(want)
                })
                .unwrap();
            let mut flags = vk::MemoryAllocateFlagsInfo::default()
                .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
            let m = self
                .dev
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(ty)
                        .push_next(&mut flags),
                    None,
                )
                .unwrap();
            self.dev.bind_buffer_memory(b, m, 0).unwrap();
            let p = self
                .dev
                .map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .unwrap() as *mut u8;
            let addr = self
                .dev
                .get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(b));
            (b, m, addr, p)
        }
    }

    /// Runs one workgroup of `m` with s[0:1] = input, s[2:3] = output.
    fn run(&self, m: &Emitted, input: &[u8]) -> Result<Vec<u8>, String> {
        unsafe {
            let d = &self.dev;
            let (ib, im, ia, ip) = self.buffer(input.len());
            std::ptr::copy_nonoverlapping(input.as_ptr(), ip, input.len());
            let (ob, om, oa, op) = self.buffer(OUT_BYTES);
            std::ptr::write_bytes(op, 0, OUT_BYTES);
            let n = 16u32;
            let lb: Vec<vk::DescriptorSetLayoutBinding> = [
                (abi::BINDING_SAMPLED, vk::DescriptorType::SAMPLED_IMAGE),
                (abi::BINDING_STORAGE, vk::DescriptorType::STORAGE_IMAGE),
                (abi::BINDING_STORAGE_U32, vk::DescriptorType::STORAGE_IMAGE),
            ]
            .iter()
            .map(|&(b, t)| {
                vk::DescriptorSetLayoutBinding::default()
                    .binding(b)
                    .descriptor_type(t)
                    .descriptor_count(n)
                    .stage_flags(vk::ShaderStageFlags::COMPUTE)
            })
            .collect();
            let bflags = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
            let mut fi =
                vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bflags);
            let dsl = d
                .create_descriptor_set_layout(
                    &vk::DescriptorSetLayoutCreateInfo::default()
                        .bindings(&lb)
                        .push_next(&mut fi),
                    None,
                )
                .unwrap();
            let slb = [vk::DescriptorSetLayoutBinding::default()
                .binding(abi::COMPUTE_SAMPLER_BINDING)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .descriptor_count(1)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)];
            let sdsl = d
                .create_descriptor_set_layout(
                    &vk::DescriptorSetLayoutCreateInfo::default().bindings(&slb),
                    None,
                )
                .unwrap();
            let sizes = [
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::SAMPLED_IMAGE,
                    descriptor_count: n,
                },
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::STORAGE_IMAGE,
                    descriptor_count: 2 * n,
                },
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::SAMPLER,
                    descriptor_count: 1,
                },
            ];
            let pool = d
                .create_descriptor_pool(
                    &vk::DescriptorPoolCreateInfo::default()
                        .max_sets(2)
                        .pool_sizes(&sizes),
                    None,
                )
                .unwrap();
            let sets = d
                .allocate_descriptor_sets(
                    &vk::DescriptorSetAllocateInfo::default()
                        .descriptor_pool(pool)
                        .set_layouts(&[dsl, sdsl]),
                )
                .unwrap();
            let sm = d
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&m.words), None)
                .map_err(|e| format!("{e:?}"))?;
            let pcr = [vk::PushConstantRange::default()
                .stage_flags(vk::ShaderStageFlags::COMPUTE)
                .size(abi::PC_SIZE)];
            let layout = d
                .create_pipeline_layout(
                    &vk::PipelineLayoutCreateInfo::default()
                        .set_layouts(&[dsl, sdsl])
                        .push_constant_ranges(&pcr),
                    None,
                )
                .unwrap();
            let mut rss = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
                .required_subgroup_size(m.subgroup_size);
            let stage = vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::COMPUTE)
                .module(sm)
                .name(c"main")
                .flags(vk::PipelineShaderStageCreateFlags::REQUIRE_FULL_SUBGROUPS)
                .push_next(&mut rss);
            let pipe = d
                .create_compute_pipelines(
                    vk::PipelineCache::null(),
                    &[vk::ComputePipelineCreateInfo::default()
                        .stage(stage)
                        .layout(layout)],
                    None,
                )
                .map_err(|e| format!("pipeline: {:?}", e.1))?[0];
            let cpool = d
                .create_command_pool(
                    &vk::CommandPoolCreateInfo::default().queue_family_index(self.qfam),
                    None,
                )
                .unwrap();
            let cb = d
                .allocate_command_buffers(
                    &vk::CommandBufferAllocateInfo::default()
                        .command_pool(cpool)
                        .command_buffer_count(1),
                )
                .unwrap()[0];
            d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
                .unwrap();
            let mut pc = [0u8; abi::PC_SIZE as usize];
            for (k, v) in [ia as u32, (ia >> 32) as u32, oa as u32, (oa >> 32) as u32]
                .iter()
                .enumerate()
            {
                pc[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
            }
            let diag = oa + DIAG_AT as u64;
            pc[abi::PC_DIAG as usize..abi::PC_DIAG as usize + 8]
                .copy_from_slice(&diag.to_le_bytes());
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, layout, 0, &sets, &[]);
            d.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
            d.cmd_dispatch(cb, 1, 1, 1);
            let mb = vk::MemoryBarrier::default()
                .src_access_mask(vk::AccessFlags::SHADER_WRITE)
                .dst_access_mask(vk::AccessFlags::HOST_READ);
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::HOST,
                vk::DependencyFlags::empty(),
                &[mb],
                &[],
                &[],
            );
            d.end_command_buffer(cb).unwrap();
            let fence = d
                .create_fence(&vk::FenceCreateInfo::default(), None)
                .unwrap();
            d.queue_submit(
                self.queue,
                &[vk::SubmitInfo::default().command_buffers(&[cb])],
                fence,
            )
            .map_err(|e| format!("{e:?}"))?;
            d.wait_for_fences(&[fence], true, 10_000_000_000)
                .map_err(|e| format!("GPU timeout/fault: {e:?}"))?;
            let out = std::slice::from_raw_parts(op, OUT_BYTES).to_vec();
            d.destroy_fence(fence, None);
            d.destroy_command_pool(cpool, None);
            d.destroy_pipeline(pipe, None);
            d.destroy_pipeline_layout(layout, None);
            d.destroy_shader_module(sm, None);
            d.destroy_descriptor_pool(pool, None);
            d.destroy_descriptor_set_layout(dsl, None);
            d.destroy_descriptor_set_layout(sdsl, None);
            for (b, mm) in [(ib, im), (ob, om)] {
                d.destroy_buffer(b, None);
                d.free_memory(mm, None);
            }
            Ok(out)
        }
    }
}

// ------------------------------------------------------------------- test
#[test]
fn new_ops_match_reference_interpreter_and_gpu() {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not available");
        return;
    };
    let gpu = Gpu::new();
    match &gpu {
        Some(g) => eprintln!("GPU: {}", g.name),
        None => eprintln!("no suitable Vulkan device: CPU-only checks"),
    }
    let only = std::env::var("VISPOT_OPS_CASE").ok();
    let mut failures = vec![];
    let mut checked = (0usize, 0usize, 0usize);
    for case in cases() {
        if only
            .as_ref()
            .is_some_and(|o| !case.name.contains(o.as_str()))
        {
            continue;
        }
        for wave64 in [false, true] {
            let ws = if wave64 { 64 } else { 32 };
            let tag = format!("{} (wave{ws})", case.name);
            let code = assemble(&mc, &objcopy, case.body, wave64);
            let cp = ComputeProgram {
                record: 0,
                code: frontend_bytes(&code),
                wave32: !wave64,
                user_sgprs: 4,
                rsrc2: 4 << 1 | if case.lds { 2 << 15 } else { 0 },
                threads: [ws as u32, 1, 1],
                // s[0:1] / s[2:3]: 64-bit addresses (root-CBV class).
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
            let m = match emit(&fe, EmitOptions::default()) {
                Ok(m) => m,
                Err(e) => {
                    failures.push(format!("{tag}: emit: {e}"));
                    continue;
                }
            };
            if let Err(e) = spirv_val(&m.words) {
                failures.push(format!("{tag}: spirv-val: {e}"));
                continue;
            }
            for seed in [1u64, 0x9e37_79b9_7f4a_7c15, 77] {
                let (lv, sc, input) = inputs(seed, ws);
                let mut sc = sc;
                // Partial EXEC masks (s20..s23): never empty.
                sc[4] |= 1;
                sc[6] |= 2;
                let mut input = input;
                for k in [4, 6] {
                    let at = SCALAR_AT + 4 * k;
                    input[at..at + 4].copy_from_slice(&sc[k].to_le_bytes());
                }
                let cpu = match run_cpu(&fe, &input) {
                    Ok(b) => out_words(&b, ws),
                    Err(e) => {
                        failures.push(format!("{tag}: interpreter: {e}"));
                        continue;
                    }
                };
                if let Some(r) = case.reference {
                    let want = r(&lv, &sc, ws);
                    for (l, (w, c)) in want.iter().zip(&cpu).enumerate() {
                        for k in 0..8 {
                            if let Some(x) = w[k] {
                                checked.0 += 1;
                                if !same(x, c[k], case.check) && failures.len() < 40 {
                                    failures.push(format!(
                                        "{tag} seed {seed:#x} lane {l} v{}: reference {x:#010x} cpu {:#010x}",
                                        10 + k,
                                        c[k]
                                    ));
                                }
                            }
                        }
                    }
                }
                if let Some(g) = &gpu {
                    match g.run(&m, &input) {
                        Ok(out) => {
                            let gw = out_words(&out, ws);
                            for (l, (a, b)) in cpu.iter().zip(&gw).enumerate() {
                                for k in 0..8 {
                                    checked.1 += 1;
                                    if !same(a[k], b[k], case.check) && failures.len() < 40 {
                                        failures.push(format!(
                                            "{tag} seed {seed:#x} lane {l} v{}: cpu {:#010x} gpu {:#010x}",
                                            10 + k,
                                            a[k],
                                            b[k]
                                        ));
                                    }
                                }
                            }
                        }
                        Err(e) => failures.push(format!("{tag}: GPU: {e}")),
                    }
                }
                checked.2 += 1;
            }
        }
    }
    eprintln!(
        "{} runs; {} dwords vs reference, {} dwords CPU vs GPU",
        checked.2, checked.0, checked.1
    );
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
    let cp = ComputeProgram {
        record: 0,
        code: frontend_bytes(&code),
        wave32: true,
        user_sgprs: 4,
        rsrc2: 4 << 1,
        threads: [32, 1, 1],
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
    spirv_val(&m.words).expect("spirv-val");
    let (_, _, input) = inputs(1, 32);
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

        let cp = ComputeProgram {
            record: 0,
            code: frontend_bytes(&code),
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
        let cpu = run_cpu(&fe, &input).expect("cpu run");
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
