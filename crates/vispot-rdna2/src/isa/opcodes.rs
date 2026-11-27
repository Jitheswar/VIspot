//! gfx10.3 (RDNA2) opcode tables, transcribed from the opcode lists in AMD's
//! public "RDNA 2 Instruction Set Architecture Reference Guide" and checked
//! against the differential oracle (see `tests/differential.rs`).

use super::Encoding;

macro_rules! table {
    ($name:ident: $($op:expr => $s:expr),* $(,)?) => {
        pub const $name: &[(u16, &str)] = &[$(($op, $s)),*];
    };
}

table!(SOP2:
    0 => "s_add_u32", 1 => "s_sub_u32", 2 => "s_add_i32", 3 => "s_sub_i32", 4 => "s_addc_u32",
    5 => "s_subb_u32", 6 => "s_min_i32", 7 => "s_min_u32", 8 => "s_max_i32", 9 => "s_max_u32",
    10 => "s_cselect_b32", 11 => "s_cselect_b64", 14 => "s_and_b32", 15 => "s_and_b64",
    16 => "s_or_b32", 17 => "s_or_b64", 18 => "s_xor_b32", 19 => "s_xor_b64", 20 => "s_andn2_b32",
    21 => "s_andn2_b64", 22 => "s_orn2_b32", 23 => "s_orn2_b64", 24 => "s_nand_b32", 25 => "s_nand_b64",
    26 => "s_nor_b32", 27 => "s_nor_b64", 28 => "s_xnor_b32", 29 => "s_xnor_b64", 30 => "s_lshl_b32",
    31 => "s_lshl_b64", 32 => "s_lshr_b32", 33 => "s_lshr_b64", 34 => "s_ashr_i32", 35 => "s_ashr_i64",
    36 => "s_bfm_b32", 37 => "s_bfm_b64", 38 => "s_mul_i32", 39 => "s_bfe_u32", 40 => "s_bfe_i32",
    41 => "s_bfe_u64", 42 => "s_bfe_i64", 44 => "s_absdiff_i32", 46 => "s_lshl1_add_u32",
    47 => "s_lshl2_add_u32", 48 => "s_lshl3_add_u32", 49 => "s_lshl4_add_u32", 50 => "s_pack_ll_b32_b16",
    51 => "s_pack_lh_b32_b16", 52 => "s_pack_hh_b32_b16", 53 => "s_mul_hi_u32", 54 => "s_mul_hi_i32",
);

table!(SOPK:
    0 => "s_movk_i32", 1 => "s_version", 2 => "s_cmovk_i32", 3 => "s_cmpk_eq_i32", 4 => "s_cmpk_lg_i32",
    5 => "s_cmpk_gt_i32", 6 => "s_cmpk_ge_i32", 7 => "s_cmpk_lt_i32", 8 => "s_cmpk_le_i32",
    9 => "s_cmpk_eq_u32", 10 => "s_cmpk_lg_u32", 11 => "s_cmpk_gt_u32", 12 => "s_cmpk_ge_u32",
    13 => "s_cmpk_lt_u32", 14 => "s_cmpk_le_u32", 15 => "s_addk_i32", 16 => "s_mulk_i32",
    18 => "s_getreg_b32", 19 => "s_setreg_b32", 21 => "s_setreg_imm32_b32", 22 => "s_call_b64",
    23 => "s_waitcnt_vscnt", 24 => "s_waitcnt_vmcnt", 25 => "s_waitcnt_expcnt", 26 => "s_waitcnt_lgkmcnt",
    27 => "s_subvector_loop_begin", 28 => "s_subvector_loop_end",
);

table!(SOP1:
    3 => "s_mov_b32", 4 => "s_mov_b64", 5 => "s_cmov_b32", 6 => "s_cmov_b64", 7 => "s_not_b32",
    8 => "s_not_b64", 9 => "s_wqm_b32", 10 => "s_wqm_b64", 11 => "s_brev_b32", 12 => "s_brev_b64",
    13 => "s_bcnt0_i32_b32", 14 => "s_bcnt0_i32_b64", 15 => "s_bcnt1_i32_b32", 16 => "s_bcnt1_i32_b64",
    17 => "s_ff0_i32_b32", 18 => "s_ff0_i32_b64", 19 => "s_ff1_i32_b32", 20 => "s_ff1_i32_b64",
    21 => "s_flbit_i32_b32", 22 => "s_flbit_i32_b64", 23 => "s_flbit_i32", 24 => "s_flbit_i32_i64",
    25 => "s_sext_i32_i8", 26 => "s_sext_i32_i16", 27 => "s_bitset0_b32", 28 => "s_bitset0_b64",
    29 => "s_bitset1_b32", 30 => "s_bitset1_b64", 31 => "s_getpc_b64", 32 => "s_setpc_b64",
    33 => "s_swappc_b64", 34 => "s_rfe_b64", 36 => "s_and_saveexec_b64", 37 => "s_or_saveexec_b64",
    38 => "s_xor_saveexec_b64", 39 => "s_andn2_saveexec_b64", 40 => "s_orn2_saveexec_b64",
    41 => "s_nand_saveexec_b64", 42 => "s_nor_saveexec_b64", 43 => "s_xnor_saveexec_b64",
    44 => "s_quadmask_b32", 45 => "s_quadmask_b64", 46 => "s_movrels_b32", 47 => "s_movrels_b64",
    48 => "s_movreld_b32", 49 => "s_movreld_b64", 52 => "s_abs_i32", 55 => "s_andn1_saveexec_b64",
    56 => "s_orn1_saveexec_b64", 57 => "s_andn1_wrexec_b64", 58 => "s_andn2_wrexec_b64",
    59 => "s_bitreplicate_b64_b32", 60 => "s_and_saveexec_b32", 61 => "s_or_saveexec_b32",
    62 => "s_xor_saveexec_b32", 63 => "s_andn2_saveexec_b32", 64 => "s_orn2_saveexec_b32",
    65 => "s_nand_saveexec_b32", 66 => "s_nor_saveexec_b32", 67 => "s_xnor_saveexec_b32",
    68 => "s_andn1_saveexec_b32", 69 => "s_orn1_saveexec_b32", 70 => "s_andn1_wrexec_b32",
    71 => "s_andn2_wrexec_b32", 73 => "s_movrelsd_2_b32",
);

table!(SOPC:
    0 => "s_cmp_eq_i32", 1 => "s_cmp_lg_i32", 2 => "s_cmp_gt_i32", 3 => "s_cmp_ge_i32", 4 => "s_cmp_lt_i32",
    5 => "s_cmp_le_i32", 6 => "s_cmp_eq_u32", 7 => "s_cmp_lg_u32", 8 => "s_cmp_gt_u32", 9 => "s_cmp_ge_u32",
    10 => "s_cmp_lt_u32", 11 => "s_cmp_le_u32", 12 => "s_bitcmp0_b32", 13 => "s_bitcmp1_b32",
    14 => "s_bitcmp0_b64", 15 => "s_bitcmp1_b64", 18 => "s_cmp_eq_u64", 19 => "s_cmp_lg_u64",
);

table!(SOPP:
    0 => "s_nop", 1 => "s_endpgm", 2 => "s_branch", 3 => "s_wakeup", 4 => "s_cbranch_scc0",
    5 => "s_cbranch_scc1", 6 => "s_cbranch_vccz", 7 => "s_cbranch_vccnz", 8 => "s_cbranch_execz",
    9 => "s_cbranch_execnz", 10 => "s_barrier", 11 => "s_setkill", 12 => "s_waitcnt", 13 => "s_sethalt",
    14 => "s_sleep", 15 => "s_setprio", 16 => "s_sendmsg", 17 => "s_sendmsghalt", 18 => "s_trap",
    19 => "s_icache_inv", 20 => "s_incperflevel", 21 => "s_decperflevel", 22 => "s_ttracedata",
    23 => "s_cbranch_cdbgsys", 24 => "s_cbranch_cdbguser", 25 => "s_cbranch_cdbgsys_or_user",
    26 => "s_cbranch_cdbgsys_and_user", 27 => "s_endpgm_saved", 30 => "s_endpgm_ordered_ps_done",
    31 => "s_code_end", 32 => "s_inst_prefetch", 33 => "s_clause", 35 => "s_waitcnt_depctr",
    36 => "s_round_mode", 37 => "s_denorm_mode", 40 => "s_ttracedata_imm",
);

table!(SMEM:
    0 => "s_load_dword", 1 => "s_load_dwordx2", 2 => "s_load_dwordx4", 3 => "s_load_dwordx8",
    4 => "s_load_dwordx16", 8 => "s_buffer_load_dword", 9 => "s_buffer_load_dwordx2",
    10 => "s_buffer_load_dwordx4", 11 => "s_buffer_load_dwordx8", 12 => "s_buffer_load_dwordx16",
    31 => "s_gl1_inv", 32 => "s_dcache_inv", 36 => "s_memtime", 37 => "s_memrealtime",
    38 => "s_atc_probe", 39 => "s_atc_probe_buffer",
);

table!(VOP2:
    1 => "v_cndmask_b32", 2 => "v_dot2c_f32_f16", 3 => "v_add_f32", 4 => "v_sub_f32", 5 => "v_subrev_f32",
    6 => "v_fmac_legacy_f32", 7 => "v_mul_legacy_f32", 8 => "v_mul_f32", 9 => "v_mul_i32_i24",
    10 => "v_mul_hi_i32_i24", 11 => "v_mul_u32_u24", 12 => "v_mul_hi_u32_u24", 13 => "v_dot4c_i32_i8",
    15 => "v_min_f32", 16 => "v_max_f32", 17 => "v_min_i32", 18 => "v_max_i32", 19 => "v_min_u32",
    20 => "v_max_u32", 22 => "v_lshrrev_b32", 24 => "v_ashrrev_i32", 26 => "v_lshlrev_b32",
    27 => "v_and_b32", 28 => "v_or_b32", 29 => "v_xor_b32", 30 => "v_xnor_b32",
    // gfx10.1 multiply-add family, removed on gfx1030 but used by Scarlett title shaders.
    31 => "v_mac_f32", 32 => "v_madmk_f32", 33 => "v_madak_f32", 37 => "v_add_nc_u32",
    38 => "v_sub_nc_u32", 39 => "v_subrev_nc_u32", 40 => "v_add_co_ci_u32", 41 => "v_sub_co_ci_u32",
    42 => "v_subrev_co_ci_u32", 43 => "v_fmac_f32", 44 => "v_fmamk_f32", 45 => "v_fmaak_f32",
    47 => "v_cvt_pkrtz_f16_f32", 50 => "v_add_f16", 51 => "v_sub_f16", 52 => "v_subrev_f16",
    53 => "v_mul_f16", 54 => "v_fmac_f16", 55 => "v_fmamk_f16", 56 => "v_fmaak_f16", 57 => "v_max_f16",
    58 => "v_min_f16", 59 => "v_ldexp_f16", 60 => "v_pk_fmac_f16",
);

table!(VOP1:
    0 => "v_nop", 1 => "v_mov_b32", 2 => "v_readfirstlane_b32", 3 => "v_cvt_i32_f64", 4 => "v_cvt_f64_i32",
    5 => "v_cvt_f32_i32", 6 => "v_cvt_f32_u32", 7 => "v_cvt_u32_f32", 8 => "v_cvt_i32_f32",
    10 => "v_cvt_f16_f32", 11 => "v_cvt_f32_f16", 12 => "v_cvt_rpi_i32_f32", 13 => "v_cvt_flr_i32_f32",
    14 => "v_cvt_off_f32_i4", 15 => "v_cvt_f32_f64", 16 => "v_cvt_f64_f32", 17 => "v_cvt_f32_ubyte0",
    18 => "v_cvt_f32_ubyte1", 19 => "v_cvt_f32_ubyte2", 20 => "v_cvt_f32_ubyte3", 21 => "v_cvt_u32_f64",
    22 => "v_cvt_f64_u32", 23 => "v_trunc_f64", 24 => "v_ceil_f64", 25 => "v_rndne_f64", 26 => "v_floor_f64",
    27 => "v_pipeflush", 32 => "v_fract_f32", 33 => "v_trunc_f32", 34 => "v_ceil_f32", 35 => "v_rndne_f32",
    36 => "v_floor_f32", 37 => "v_exp_f32", 39 => "v_log_f32", 42 => "v_rcp_f32", 43 => "v_rcp_iflag_f32",
    46 => "v_rsq_f32", 47 => "v_rcp_f64", 49 => "v_rsq_f64", 51 => "v_sqrt_f32", 52 => "v_sqrt_f64",
    53 => "v_sin_f32", 54 => "v_cos_f32", 55 => "v_not_b32", 56 => "v_bfrev_b32", 57 => "v_ffbh_u32",
    58 => "v_ffbl_b32", 59 => "v_ffbh_i32", 60 => "v_frexp_exp_i32_f64", 61 => "v_frexp_mant_f64",
    62 => "v_fract_f64", 63 => "v_frexp_exp_i32_f32", 64 => "v_frexp_mant_f32", 65 => "v_clrexcp",
    66 => "v_movreld_b32", 67 => "v_movrels_b32", 68 => "v_movrelsd_b32", 72 => "v_movrelsd_2_b32",
    80 => "v_cvt_f16_u16", 81 => "v_cvt_f16_i16", 82 => "v_cvt_u16_f16", 83 => "v_cvt_i16_f16",
    84 => "v_rcp_f16", 85 => "v_sqrt_f16", 86 => "v_rsq_f16", 87 => "v_log_f16", 88 => "v_exp_f16",
    89 => "v_frexp_mant_f16", 90 => "v_frexp_exp_i16_f16", 91 => "v_floor_f16", 92 => "v_ceil_f16",
    93 => "v_trunc_f16", 94 => "v_rndne_f16", 95 => "v_fract_f16", 96 => "v_sin_f16", 97 => "v_cos_f16",
    98 => "v_sat_pk_u8_i16", 99 => "v_cvt_norm_i16_f16", 100 => "v_cvt_norm_u16_f16", 101 => "v_swap_b32",
    104 => "v_swaprel_b32",
);

/// Native VOP3 opcodes: (opcode, name, source count, supports op_sel).
pub const VOP3: &[(u16, &str, u8, bool)] = &[
    (0x140, "v_fma_legacy_f32", 3, false),
    (0x141, "v_mad_f32", 3, false), // gfx10.1 / Scarlett
    (0x142, "v_mad_i32_i24", 3, false),
    (0x143, "v_mad_u32_u24", 3, false),
    (0x144, "v_cubeid_f32", 3, false),
    (0x145, "v_cubesc_f32", 3, false),
    (0x146, "v_cubetc_f32", 3, false),
    (0x147, "v_cubema_f32", 3, false),
    (0x148, "v_bfe_u32", 3, false),
    (0x149, "v_bfe_i32", 3, false),
    (0x14a, "v_bfi_b32", 3, false),
    (0x14b, "v_fma_f32", 3, false),
    (0x14c, "v_fma_f64", 3, false),
    (0x14d, "v_lerp_u8", 3, false),
    (0x14e, "v_alignbit_b32", 3, false),
    (0x14f, "v_alignbyte_b32", 3, false),
    (0x151, "v_min3_f32", 3, false),
    (0x152, "v_min3_i32", 3, false),
    (0x153, "v_min3_u32", 3, false),
    (0x154, "v_max3_f32", 3, false),
    (0x155, "v_max3_i32", 3, false),
    (0x156, "v_max3_u32", 3, false),
    (0x157, "v_med3_f32", 3, false),
    (0x158, "v_med3_i32", 3, false),
    (0x159, "v_med3_u32", 3, false),
    (0x15a, "v_sad_u8", 3, false),
    (0x15b, "v_sad_hi_u8", 3, false),
    (0x15c, "v_sad_u16", 3, false),
    (0x15d, "v_sad_u32", 3, false),
    (0x15e, "v_cvt_pk_u8_f32", 3, false),
    (0x15f, "v_div_fixup_f32", 3, false),
    (0x160, "v_div_fixup_f64", 3, false),
    (0x164, "v_add_f64", 2, false),
    (0x165, "v_mul_f64", 2, false),
    (0x166, "v_min_f64", 2, false),
    (0x167, "v_max_f64", 2, false),
    (0x168, "v_ldexp_f64", 2, false),
    (0x169, "v_mul_lo_u32", 2, false),
    (0x16a, "v_mul_hi_u32", 2, false),
    (0x16c, "v_mul_hi_i32", 2, false),
    (0x16d, "v_div_scale_f32", 3, false),
    (0x16e, "v_div_scale_f64", 3, false),
    (0x16f, "v_div_fmas_f32", 3, false),
    (0x170, "v_div_fmas_f64", 3, false),
    (0x171, "v_msad_u8", 3, false),
    (0x172, "v_qsad_pk_u16_u8", 3, false),
    (0x173, "v_mqsad_pk_u16_u8", 3, false),
    (0x174, "v_trig_preop_f64", 2, false),
    (0x175, "v_mqsad_u32_u8", 3, false),
    (0x176, "v_mad_u64_u32", 3, false),
    (0x177, "v_mad_i64_i32", 3, false),
    (0x178, "v_xor3_b32", 3, false),
    (0x2ff, "v_lshlrev_b64", 2, false),
    (0x300, "v_lshrrev_b64", 2, false),
    (0x301, "v_ashrrev_i64", 2, false),
    (0x303, "v_add_nc_u16", 2, true),
    (0x304, "v_sub_nc_u16", 2, true),
    (0x305, "v_mul_lo_u16", 2, true),
    (0x307, "v_lshrrev_b16", 2, true),
    (0x308, "v_ashrrev_i16", 2, true),
    (0x309, "v_max_u16", 2, true),
    (0x30a, "v_max_i16", 2, true),
    (0x30b, "v_min_u16", 2, true),
    (0x30c, "v_min_i16", 2, true),
    (0x30d, "v_add_nc_i16", 2, true),
    (0x30e, "v_sub_nc_i16", 2, true),
    (0x30f, "v_add_co_u32", 2, false),
    (0x310, "v_sub_co_u32", 2, false),
    (0x311, "v_pack_b32_f16", 2, true),
    (0x312, "v_cvt_pknorm_i16_f16", 2, true),
    (0x313, "v_cvt_pknorm_u16_f16", 2, true),
    (0x314, "v_lshlrev_b16", 2, true),
    (0x319, "v_subrev_co_u32", 2, false),
    (0x340, "v_mad_u16", 3, true),
    (0x342, "v_interp_p1ll_f16", 2, false),
    (0x343, "v_interp_p1lv_f16", 3, false),
    (0x344, "v_perm_b32", 3, false),
    (0x345, "v_xad_u32", 3, false),
    (0x346, "v_lshl_add_u32", 3, false),
    (0x347, "v_add_lshl_u32", 3, false),
    (0x34b, "v_fma_f16", 3, true),
    (0x351, "v_min3_f16", 3, true),
    (0x352, "v_min3_i16", 3, true),
    (0x353, "v_min3_u16", 3, true),
    (0x354, "v_max3_f16", 3, true),
    (0x355, "v_max3_i16", 3, true),
    (0x356, "v_max3_u16", 3, true),
    (0x357, "v_med3_f16", 3, true),
    (0x358, "v_med3_i16", 3, true),
    (0x359, "v_med3_u16", 3, true),
    (0x35a, "v_interp_p2_f16", 3, false),
    (0x35e, "v_mad_i16", 3, true),
    (0x35f, "v_div_fixup_f16", 3, true),
    (0x360, "v_readlane_b32", 2, false),
    (0x361, "v_writelane_b32", 2, false),
    (0x362, "v_ldexp_f32", 2, false),
    (0x363, "v_bfm_b32", 2, false),
    (0x364, "v_bcnt_u32_b32", 2, false),
    (0x365, "v_mbcnt_lo_u32_b32", 2, false),
    (0x366, "v_mbcnt_hi_u32_b32", 2, false),
    (0x368, "v_cvt_pknorm_i16_f32", 2, false),
    (0x369, "v_cvt_pknorm_u16_f32", 2, false),
    (0x36a, "v_cvt_pk_u16_u32", 2, false),
    (0x36b, "v_cvt_pk_i16_i32", 2, false),
    (0x36d, "v_add3_u32", 3, false),
    (0x36f, "v_lshl_or_b32", 3, false),
    (0x371, "v_and_or_b32", 3, false),
    (0x372, "v_or3_b32", 3, false),
    (0x373, "v_mad_u32_u16", 3, true),
    (0x375, "v_mad_i32_i16", 3, true),
    (0x376, "v_sub_nc_i32", 2, false),
    (0x377, "v_permlane16_b32", 3, true),
    (0x378, "v_permlanex16_b32", 3, true),
    (0x37f, "v_add_nc_i32", 2, false),
];

/// VOP3P opcodes: (opcode, name, source count).
pub const VOP3P: &[(u16, &str, u8)] = &[
    (0, "v_pk_mad_i16", 3),
    (1, "v_pk_mul_lo_u16", 2),
    (2, "v_pk_add_i16", 2),
    (3, "v_pk_sub_i16", 2),
    (4, "v_pk_lshlrev_b16", 2),
    (5, "v_pk_lshrrev_b16", 2),
    (6, "v_pk_ashrrev_i16", 2),
    (7, "v_pk_max_i16", 2),
    (8, "v_pk_min_i16", 2),
    (9, "v_pk_mad_u16", 3),
    (10, "v_pk_add_u16", 2),
    (11, "v_pk_sub_u16", 2),
    (12, "v_pk_max_u16", 2),
    (13, "v_pk_min_u16", 2),
    (14, "v_pk_fma_f16", 3),
    (15, "v_pk_add_f16", 2),
    (16, "v_pk_mul_f16", 2),
    (17, "v_pk_min_f16", 2),
    (18, "v_pk_max_f16", 2),
    (19, "v_dot2_f32_f16", 3),
    (20, "v_dot2_i32_i16", 3),
    (21, "v_dot2_u32_u16", 3),
    (22, "v_dot4_i32_i8", 3),
    (23, "v_dot4_u32_u8", 3),
    (24, "v_dot8_i32_i4", 3),
    (25, "v_dot8_u32_u4", 3),
    (32, "v_fma_mix_f32", 3),
    (33, "v_fma_mixlo_f16", 3),
    (34, "v_fma_mixhi_f16", 3),
];

table!(DS:
    0 => "ds_add_u32", 1 => "ds_sub_u32", 2 => "ds_rsub_u32", 3 => "ds_inc_u32", 4 => "ds_dec_u32",
    5 => "ds_min_i32", 6 => "ds_max_i32", 7 => "ds_min_u32", 8 => "ds_max_u32", 9 => "ds_and_b32",
    10 => "ds_or_b32", 11 => "ds_xor_b32", 12 => "ds_mskor_b32", 13 => "ds_write_b32", 14 => "ds_write2_b32",
    15 => "ds_write2st64_b32", 16 => "ds_cmpst_b32", 17 => "ds_cmpst_f32", 18 => "ds_min_f32",
    19 => "ds_max_f32", 20 => "ds_nop", 21 => "ds_add_f32", 24 => "ds_gws_sema_release_all",
    25 => "ds_gws_init", 26 => "ds_gws_sema_v", 27 => "ds_gws_sema_br", 28 => "ds_gws_sema_p",
    29 => "ds_gws_barrier", 30 => "ds_write_b8", 31 => "ds_write_b16", 32 => "ds_add_rtn_u32",
    33 => "ds_sub_rtn_u32", 34 => "ds_rsub_rtn_u32", 35 => "ds_inc_rtn_u32", 36 => "ds_dec_rtn_u32",
    37 => "ds_min_rtn_i32", 38 => "ds_max_rtn_i32", 39 => "ds_min_rtn_u32", 40 => "ds_max_rtn_u32",
    41 => "ds_and_rtn_b32", 42 => "ds_or_rtn_b32", 43 => "ds_xor_rtn_b32", 44 => "ds_mskor_rtn_b32",
    45 => "ds_wrxchg_rtn_b32", 46 => "ds_wrxchg2_rtn_b32", 47 => "ds_wrxchg2st64_rtn_b32",
    48 => "ds_cmpst_rtn_b32", 49 => "ds_cmpst_rtn_f32", 50 => "ds_min_rtn_f32", 51 => "ds_max_rtn_f32",
    52 => "ds_wrap_rtn_b32", 53 => "ds_swizzle_b32", 54 => "ds_read_b32", 55 => "ds_read2_b32",
    56 => "ds_read2st64_b32", 57 => "ds_read_i8", 58 => "ds_read_u8", 59 => "ds_read_i16", 60 => "ds_read_u16",
    61 => "ds_consume", 62 => "ds_append", 63 => "ds_ordered_count", 64 => "ds_add_u64", 65 => "ds_sub_u64",
    66 => "ds_rsub_u64", 67 => "ds_inc_u64", 68 => "ds_dec_u64", 69 => "ds_min_i64", 70 => "ds_max_i64",
    71 => "ds_min_u64", 72 => "ds_max_u64", 73 => "ds_and_b64", 74 => "ds_or_b64", 75 => "ds_xor_b64",
    76 => "ds_mskor_b64", 77 => "ds_write_b64", 78 => "ds_write2_b64", 79 => "ds_write2st64_b64",
    80 => "ds_cmpst_b64", 81 => "ds_cmpst_f64", 82 => "ds_min_f64", 83 => "ds_max_f64",
    85 => "ds_add_rtn_f32", 96 => "ds_add_rtn_u64", 97 => "ds_sub_rtn_u64", 98 => "ds_rsub_rtn_u64",
    99 => "ds_inc_rtn_u64", 100 => "ds_dec_rtn_u64", 101 => "ds_min_rtn_i64", 102 => "ds_max_rtn_i64",
    103 => "ds_min_rtn_u64", 104 => "ds_max_rtn_u64", 105 => "ds_and_rtn_b64", 106 => "ds_or_rtn_b64",
    107 => "ds_xor_rtn_b64", 108 => "ds_mskor_rtn_b64", 109 => "ds_wrxchg_rtn_b64",
    110 => "ds_wrxchg2_rtn_b64", 111 => "ds_wrxchg2st64_rtn_b64", 112 => "ds_cmpst_rtn_b64",
    113 => "ds_cmpst_rtn_f64", 114 => "ds_min_rtn_f64", 115 => "ds_max_rtn_f64", 118 => "ds_read_b64",
    119 => "ds_read2_b64", 120 => "ds_read2st64_b64", 126 => "ds_condxchg32_rtn_b64",
    160 => "ds_write_b8_d16_hi", 161 => "ds_write_b16_d16_hi", 162 => "ds_read_u8_d16",
    163 => "ds_read_u8_d16_hi", 164 => "ds_read_i8_d16", 165 => "ds_read_i8_d16_hi", 166 => "ds_read_u16_d16",
    167 => "ds_read_u16_d16_hi", 176 => "ds_write_addtid_b32", 177 => "ds_read_addtid_b32",
    178 => "ds_permute_b32", 179 => "ds_bpermute_b32", 222 => "ds_write_b96", 223 => "ds_write_b128",
    254 => "ds_read_b96", 255 => "ds_read_b128",
);

table!(MUBUF:
    0 => "buffer_load_format_x", 1 => "buffer_load_format_xy", 2 => "buffer_load_format_xyz",
    3 => "buffer_load_format_xyzw", 4 => "buffer_store_format_x", 5 => "buffer_store_format_xy",
    6 => "buffer_store_format_xyz", 7 => "buffer_store_format_xyzw", 8 => "buffer_load_ubyte",
    9 => "buffer_load_sbyte", 10 => "buffer_load_ushort", 11 => "buffer_load_sshort", 12 => "buffer_load_dword",
    13 => "buffer_load_dwordx2", 14 => "buffer_load_dwordx4", 15 => "buffer_load_dwordx3",
    24 => "buffer_store_byte", 25 => "buffer_store_byte_d16_hi", 26 => "buffer_store_short",
    27 => "buffer_store_short_d16_hi", 28 => "buffer_store_dword", 29 => "buffer_store_dwordx2",
    30 => "buffer_store_dwordx4", 31 => "buffer_store_dwordx3", 32 => "buffer_load_ubyte_d16",
    33 => "buffer_load_ubyte_d16_hi", 34 => "buffer_load_sbyte_d16", 35 => "buffer_load_sbyte_d16_hi",
    36 => "buffer_load_short_d16", 37 => "buffer_load_short_d16_hi", 38 => "buffer_load_format_d16_hi_x",
    39 => "buffer_store_format_d16_hi_x", 48 => "buffer_atomic_swap", 49 => "buffer_atomic_cmpswap",
    50 => "buffer_atomic_add", 51 => "buffer_atomic_sub", 53 => "buffer_atomic_smin",
    54 => "buffer_atomic_umin", 55 => "buffer_atomic_smax", 56 => "buffer_atomic_umax",
    57 => "buffer_atomic_and", 58 => "buffer_atomic_or", 59 => "buffer_atomic_xor", 60 => "buffer_atomic_inc",
    61 => "buffer_atomic_dec", 62 => "buffer_atomic_fcmpswap", 63 => "buffer_atomic_fmin",
    64 => "buffer_atomic_fmax", 80 => "buffer_atomic_swap_x2", 81 => "buffer_atomic_cmpswap_x2",
    82 => "buffer_atomic_add_x2", 83 => "buffer_atomic_sub_x2", 85 => "buffer_atomic_smin_x2",
    86 => "buffer_atomic_umin_x2", 87 => "buffer_atomic_smax_x2", 88 => "buffer_atomic_umax_x2",
    89 => "buffer_atomic_and_x2", 90 => "buffer_atomic_or_x2", 91 => "buffer_atomic_xor_x2",
    92 => "buffer_atomic_inc_x2", 93 => "buffer_atomic_dec_x2", 94 => "buffer_atomic_fcmpswap_x2",
    95 => "buffer_atomic_fmin_x2", 96 => "buffer_atomic_fmax_x2", 113 => "buffer_gl0_inv",
    114 => "buffer_gl1_inv", 128 => "buffer_load_format_d16_x", 129 => "buffer_load_format_d16_xy",
    130 => "buffer_load_format_d16_xyz", 131 => "buffer_load_format_d16_xyzw",
    132 => "buffer_store_format_d16_x", 133 => "buffer_store_format_d16_xy",
    134 => "buffer_store_format_d16_xyz", 135 => "buffer_store_format_d16_xyzw",
);

table!(MTBUF:
    0 => "tbuffer_load_format_x", 1 => "tbuffer_load_format_xy", 2 => "tbuffer_load_format_xyz",
    3 => "tbuffer_load_format_xyzw", 4 => "tbuffer_store_format_x", 5 => "tbuffer_store_format_xy",
    6 => "tbuffer_store_format_xyz", 7 => "tbuffer_store_format_xyzw", 8 => "tbuffer_load_format_d16_x",
    9 => "tbuffer_load_format_d16_xy", 10 => "tbuffer_load_format_d16_xyz",
    11 => "tbuffer_load_format_d16_xyzw", 12 => "tbuffer_store_format_d16_x",
    13 => "tbuffer_store_format_d16_xy", 14 => "tbuffer_store_format_d16_xyz",
    15 => "tbuffer_store_format_d16_xyzw",
);

table!(MIMG:
    0 => "image_load", 1 => "image_load_mip", 2 => "image_load_pck", 3 => "image_load_pck_sgn",
    4 => "image_load_mip_pck", 5 => "image_load_mip_pck_sgn", 8 => "image_store", 9 => "image_store_mip",
    10 => "image_store_pck", 11 => "image_store_mip_pck", 14 => "image_get_resinfo",
    15 => "image_atomic_swap", 16 => "image_atomic_cmpswap", 17 => "image_atomic_add",
    18 => "image_atomic_sub", 20 => "image_atomic_smin", 21 => "image_atomic_umin", 22 => "image_atomic_smax",
    23 => "image_atomic_umax", 24 => "image_atomic_and", 25 => "image_atomic_or", 26 => "image_atomic_xor",
    27 => "image_atomic_inc", 28 => "image_atomic_dec", 29 => "image_atomic_fcmpswap",
    30 => "image_atomic_fmin", 31 => "image_atomic_fmax", 32 => "image_sample", 33 => "image_sample_cl",
    34 => "image_sample_d", 35 => "image_sample_d_cl", 36 => "image_sample_l", 37 => "image_sample_b",
    38 => "image_sample_b_cl", 39 => "image_sample_lz", 40 => "image_sample_c", 41 => "image_sample_c_cl",
    42 => "image_sample_c_d", 43 => "image_sample_c_d_cl", 44 => "image_sample_c_l", 45 => "image_sample_c_b",
    46 => "image_sample_c_b_cl", 47 => "image_sample_c_lz", 48 => "image_sample_o", 49 => "image_sample_cl_o",
    50 => "image_sample_d_o", 51 => "image_sample_d_cl_o", 52 => "image_sample_l_o", 53 => "image_sample_b_o",
    54 => "image_sample_b_cl_o", 55 => "image_sample_lz_o", 56 => "image_sample_c_o",
    57 => "image_sample_c_cl_o", 58 => "image_sample_c_d_o", 59 => "image_sample_c_d_cl_o",
    60 => "image_sample_c_l_o", 61 => "image_sample_c_b_o", 62 => "image_sample_c_b_cl_o",
    63 => "image_sample_c_lz_o", 64 => "image_gather4", 65 => "image_gather4_cl", 68 => "image_gather4_l",
    69 => "image_gather4_b", 70 => "image_gather4_b_cl", 71 => "image_gather4_lz", 72 => "image_gather4_c",
    73 => "image_gather4_c_cl", 76 => "image_gather4_c_l", 77 => "image_gather4_c_b",
    78 => "image_gather4_c_b_cl", 79 => "image_gather4_c_lz", 80 => "image_gather4_o",
    81 => "image_gather4_cl_o", 84 => "image_gather4_l_o", 85 => "image_gather4_b_o",
    86 => "image_gather4_b_cl_o", 87 => "image_gather4_lz_o", 88 => "image_gather4_c_o",
    89 => "image_gather4_c_cl_o", 92 => "image_gather4_c_l_o", 93 => "image_gather4_c_b_o",
    94 => "image_gather4_c_b_cl_o", 95 => "image_gather4_c_lz_o", 96 => "image_get_lod",
    128 => "image_msaa_load", 162 => "image_sample_d_g16", 163 => "image_sample_d_cl_g16",
    170 => "image_sample_c_d_g16", 171 => "image_sample_c_d_cl_g16", 178 => "image_sample_d_o_g16",
    179 => "image_sample_d_cl_o_g16", 186 => "image_sample_c_d_o_g16", 187 => "image_sample_c_d_cl_o_g16",
    230 => "image_bvh_intersect_ray", 231 => "image_bvh64_intersect_ray",
);

// FLAT-family opcodes shared by flat/global/scratch (prefix added at decode).
table!(FLAT:
    8 => "load_ubyte", 9 => "load_sbyte", 10 => "load_ushort", 11 => "load_sshort", 12 => "load_dword",
    13 => "load_dwordx2", 14 => "load_dwordx4", 15 => "load_dwordx3", 22 => "load_dword_addtid",
    23 => "store_dword_addtid", 24 => "store_byte", 25 => "store_byte_d16_hi", 26 => "store_short",
    27 => "store_short_d16_hi", 28 => "store_dword", 29 => "store_dwordx2", 30 => "store_dwordx4",
    31 => "store_dwordx3", 32 => "load_ubyte_d16", 33 => "load_ubyte_d16_hi", 34 => "load_sbyte_d16",
    35 => "load_sbyte_d16_hi", 36 => "load_short_d16", 37 => "load_short_d16_hi", 48 => "atomic_swap",
    49 => "atomic_cmpswap", 50 => "atomic_add", 51 => "atomic_sub", 53 => "atomic_smin", 54 => "atomic_umin",
    55 => "atomic_smax", 56 => "atomic_umax", 57 => "atomic_and", 58 => "atomic_or", 59 => "atomic_xor",
    60 => "atomic_inc", 61 => "atomic_dec", 62 => "atomic_fcmpswap", 63 => "atomic_fmin", 64 => "atomic_fmax",
    80 => "atomic_swap_x2", 81 => "atomic_cmpswap_x2", 82 => "atomic_add_x2", 83 => "atomic_sub_x2",
    85 => "atomic_smin_x2", 86 => "atomic_umin_x2", 87 => "atomic_smax_x2", 88 => "atomic_umax_x2",
    89 => "atomic_and_x2", 90 => "atomic_or_x2", 91 => "atomic_xor_x2", 92 => "atomic_inc_x2",
    93 => "atomic_dec_x2", 94 => "atomic_fcmpswap_x2", 95 => "atomic_fmin_x2", 96 => "atomic_fmax_x2",
);

/// VOPC comparison suffixes for the 16-entry float groups.
pub const CMP_F: [&str; 16] = [
    "f", "lt", "eq", "le", "gt", "lg", "ge", "o", "u", "nge", "nlg", "ngt", "nle", "neq", "nlt",
    "tru",
];
/// VOPC comparison suffixes for 8-entry integer groups.
pub const CMP_I: [&str; 8] = ["f", "lt", "eq", "le", "gt", "ne", "ge", "t"];

/// VOPC opcode -> mnemonic (allocates: names are composed).
pub fn vopc_name(op: u16) -> Option<String> {
    let (x, base) = (op & 0x10 != 0, op & !0x10);
    let pre = if x { "v_cmpx_" } else { "v_cmp_" };
    let s = match base {
        0x00..=0x0f => format!("{}_f32", CMP_F[base as usize]),
        0x20..=0x2f => format!("{}_f64", CMP_F[(base - 0x20) as usize]),
        0x80..=0x87 => format!("{}_i32", CMP_I[(base - 0x80) as usize]),
        0x88 => "class_f32".into(),
        0x89..=0x8e => format!("{}_i16", CMP_I[(base - 0x88) as usize]),
        0x8f => "class_f16".into(),
        0xa0..=0xa7 => format!("{}_i64", CMP_I[(base - 0xa0) as usize]),
        0xa8 => "class_f64".into(),
        0xa9..=0xae => format!("{}_u16", CMP_I[(base - 0xa8) as usize]),
        0xc0..=0xc7 => format!("{}_u32", CMP_I[(base - 0xc0) as usize]),
        0xc8..=0xcf => format!("{}_f16", CMP_F[(base - 0xc8) as usize]),
        0xe0..=0xe7 => format!("{}_u64", CMP_I[(base - 0xe0) as usize]),
        0xe8..=0xef => format!("{}_f16", CMP_F[(base - 0xe8 + 8) as usize]),
        _ => return None,
    };
    Some(format!("{pre}{s}"))
}

pub fn lookup(table: &'static [(u16, &'static str)], op: u16) -> Option<&'static str> {
    table.iter().find(|e| e.0 == op).map(|e| e.1)
}

pub fn lookup_vop3(op: u16) -> Option<(&'static str, u8, bool)> {
    VOP3.iter().find(|e| e.0 == op).map(|e| (e.1, e.2, e.3))
}

pub fn lookup_vop3p(op: u16) -> Option<(&'static str, u8)> {
    VOP3P.iter().find(|e| e.0 == op).map(|e| (e.1, e.2))
}

/// Every (encoding, opcode, name) in the static tables (VOPC excluded).
pub fn all_static() -> Vec<(Encoding, u16, &'static str)> {
    let mut v = Vec::new();
    for (enc, t) in [
        (Encoding::Sop2, SOP2),
        (Encoding::Sopk, SOPK),
        (Encoding::Sop1, SOP1),
        (Encoding::Sopc, SOPC),
        (Encoding::Sopp, SOPP),
        (Encoding::Smem, SMEM),
        (Encoding::Vop2, VOP2),
        (Encoding::Vop1, VOP1),
        (Encoding::Ds, DS),
        (Encoding::Mubuf, MUBUF),
        (Encoding::Mtbuf, MTBUF),
        (Encoding::Mimg, MIMG),
        (Encoding::Flat, FLAT),
    ] {
        v.extend(t.iter().map(|&(o, n)| (enc, o, n)));
    }
    v.extend(VOP3.iter().map(|&(o, n, _, _)| (Encoding::Vop3, o, n)));
    v.extend(VOP3P.iter().map(|&(o, n, _)| (Encoding::Vop3p, o, n)));
    v
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashSet;

    #[test]
    fn tables_have_unique_opcodes_and_names() {
        let all = all_static();
        let mut seen = HashSet::new();
        for (enc, op, _) in &all {
            assert!(seen.insert((*enc, *op)), "duplicate opcode {enc:?} {op}");
        }
        let mut names = HashSet::new();
        for (enc, _, name) in &all {
            assert!(names.insert((*enc, *name)), "duplicate name {name}");
        }
    }

    #[test]
    fn vopc_names() {
        assert_eq!(vopc_name(0xd4).as_deref(), Some("v_cmpx_gt_u32"));
        assert_eq!(vopc_name(0x84).as_deref(), Some("v_cmp_gt_i32"));
        assert_eq!(vopc_name(0x88).as_deref(), Some("v_cmp_class_f32"));
        assert_eq!(vopc_name(0x08).as_deref(), Some("v_cmp_u_f32"));
        assert_eq!(vopc_name(0x8a).as_deref(), Some("v_cmp_eq_i16"));
        assert_eq!(vopc_name(0xee).as_deref(), Some("v_cmp_nlt_f16"));
        assert_eq!(vopc_name(0x40), None);
    }
}
