// Hand-written synthetic gfx1030 wave32 instructions (operand/modifier syntax coverage).
s_branch -3
s_branch 1709
s_cbranch_vccnz 5
s_cbranch_execz 0
s_waitcnt vmcnt(0) lgkmcnt(0)
s_waitcnt vmcnt(1) expcnt(2) lgkmcnt(3)
s_waitcnt vmcnt(40)
s_waitcnt expcnt(0)
s_waitcnt 0xffff
s_waitcnt_vscnt null, 0x0
s_waitcnt_lgkmcnt null, 0x1
s_waitcnt_vmcnt s1, 0x3
s_getreg_b32 s0, hwreg(HW_REG_MODE, 0, 4)
s_getreg_b32 s0, hwreg(HW_REG_HW_ID)
s_getreg_b32 s0, hwreg(HW_REG_SHADER_CYCLES, 0, 20)
s_setreg_b32 hwreg(HW_REG_MODE, 0, 32), s1
s_setreg_imm32_b32 hwreg(HW_REG_MODE, 2, 3), 0x5
s_sendmsg sendmsg(MSG_GS_DONE, GS_OP_NOP)
s_sendmsg sendmsg(MSG_GS, GS_OP_EMIT, 1)
s_sendmsg sendmsg(MSG_INTERRUPT)
s_sendmsg sendmsg(MSG_SYSMSG, SYSMSG_OP_REG_RD)
s_sendmsghalt sendmsg(MSG_INTERRUPT)
s_load_dword s5, s[2:3], s0 offset:0x10
s_load_dword s5, s[2:3], s0
s_load_dwordx2 s[4:5], s[2:3], -0x10
s_load_dwordx16 s[8:23], s[2:3], 0x0
s_buffer_load_dword s5, s[4:7], s0 offset:0x10 glc dlc
s_buffer_load_dwordx8 s[8:15], s[4:7], 0x1ffff
s_memtime s[0:1]
s_memrealtime s[2:3]
s_dcache_inv
s_gl1_inv
s_getpc_b64 s[0:1]
s_setpc_b64 s[0:1]
s_swappc_b64 s[30:31], s[4:5]
s_rfe_b64 s[0:1]
s_movk_i32 s0, 0xfff0
s_cmpk_lt_i32 s1, -5
s_addk_i32 s2, 0x10
s_call_b64 s[30:31], 4
s_mov_b32 m0, s1
s_mov_b32 s0, src_shared_base
s_mov_b32 s0, src_private_limit
s_mov_b32 s0, ttmp1
s_mov_b64 ttmp[4:5], s[0:1]
s_mov_b64 exec, vcc
s_mov_b32 exec_lo, vcc_hi
s_mov_b64 s[0:1], 0x10
s_mov_b64 s[0:1], 0x12345678
s_mov_b32 s0, 0.15915494
s_mov_b32 s0, -1.0
s_mov_b32 s0, 0x3f800001
s_mov_b32 null, s1
s_add_u32 s0, scc, vccz
s_add_u32 s0, execz, s1
s_bitcmp1_b64 s[0:1], 5
s_bfe_u64 s[0:1], s[2:3], 0x50004
s_cmp_eq_u64 s[0:1], s[2:3]
s_bcnt1_i32_b64 s0, s[2:3]
s_lshl_b64 s[0:1], s[2:3], 4
s_and_saveexec_b32 s0, vcc_lo
s_and_saveexec_b64 s[0:1], vcc
s_andn2_wrexec_b32 s0, s1
s_movrelsd_2_b32 s0, s1
s_nop 7
s_sleep 2
s_setprio 1
s_trap 2
s_round_mode 0x3
s_denorm_mode 0xf
s_ttracedata
s_ttracedata_imm 0x5
s_version 0x4
s_subvector_loop_begin s0, 4
s_subvector_loop_end s0, -4
s_icache_inv
s_barrier
s_wakeup
s_setkill 1
s_sethalt 3
s_incperflevel 2
s_decperflevel 2
s_inst_prefetch 0x1
s_clause 0x3
s_waitcnt_depctr 0xffe3
s_endpgm
s_endpgm_saved
s_endpgm_ordered_ps_done
s_code_end
v_mov_b32 v0, lds_direct
v_cvt_f64_i32 v[0:1], v2
v_cvt_i32_f64 v0, v[2:3]
v_rcp_f64 v[0:1], s[2:3]
v_add_f64 v[0:1], v[2:3], 1.0
v_add_f64 v[0:1], v[2:3], 0.15915494309189532
v_fma_f64 v[0:1], -v[2:3], |v[4:5]|, s[6:7]
v_mad_u64_u32 v[0:1], s0, v2, v3, v[4:5]
v_div_scale_f32 v0, vcc_lo, v1, v2, v3
v_div_scale_f64 v[0:1], s2, v[2:3], v[4:5], v[6:7]
v_add_co_u32 v0, vcc_lo, v1, v2
v_add_co_u32 v0, s4, v1, 5
v_add_co_ci_u32_e64 v0, s0, v1, v2, s3
v_add_co_ci_u32 v0, vcc_lo, v1, v2, vcc_lo
v_cmp_class_f32_e64 s0, v1, 3
v_cmpx_eq_u32_e64 v1, 0x55
v_cmpx_eq_u32 v1, v2
v_cmp_lt_f64_e32 vcc_lo, v[0:1], v[2:3]
v_cmp_lt_i64_e64 s0, v[0:1], 4
v_cmp_eq_u16 vcc_lo, v1, v2
v_cmp_lt_f16_e64 s1, -v1, |v2|
v_lshlrev_b64 v[0:1], 2, v[2:3]
v_ldexp_f64 v[0:1], v[2:3], v4
v_trig_preop_f64 v[0:1], v[2:3], 3
v_readlane_b32 s0, v1, s2
v_readlane_b32 s105, v62, 63
v_writelane_b32 v1, s0, m0
v_readfirstlane_b32 s0, v1
v_readfirstlane_b32 vcc_lo, v1
v_add_f32_e64 v0, -v1, |v2| clamp div:2
v_add_f32_e64 v0, v1, v2 mul:4
v_mul_f32_e64 v0, -|v1|, -2.0
v_mul_f32_e64 v0, neg(1.0), v1
v_mul_f32_e64 v0, -|1.0|, v1
v_mul_f32_e64 v0, v1, 0x40490fdb
v_mul_f16 v0, 0x3c00, v1
v_mul_f16 v0, 0x1234, v1
v_add_nc_u16 v0, v1, 0x1234
v_add_nc_u16 v0, v1, v2 op_sel:[1,1,1]
v_fma_f16 v0, v1, v2, v3 op_sel:[0,1,0,1] clamp
v_fma_f16 v28, 2.0, v6, -1.0 op_sel:[0,0,0,1]
v_div_fixup_f16 v0, v1, v2, v3 op_sel:[1,0,0,0]
v_med3_f16 v0, v1, v2, v3 op_sel:[0,0,1,0]
v_pack_b32_f16 v0, v1, v2 op_sel:[1,0,0]
v_cvt_pknorm_i16_f16 v0, v1, v2 op_sel:[0,1,0]
v_fmaak_f32 v0, v1, v2, 0x41200000
v_fmamk_f32 v0, v39, 0x42c00000, v37
v_fmamk_f16 v0, v1, 0x4100, v2
v_fmaak_f16 v0, v1, v2, 0x4100
v_fmac_f32 v0, 0x3e800000, v1
v_cndmask_b32 v5, s11, v5, vcc_lo
v_cndmask_b32_e64 v0, -v1, |v2|, s0
v_cndmask_b32_e64 v3, 0, s10, vcc_lo
v_add_f32_dpp v0, v1, v2 row_shl:1 row_mask:0x5 bank_mask:0x3 bound_ctrl:0
v_add_f32_dpp v0, -v1, |v2| row_ror:15 row_mask:0xf bank_mask:0xf
v_add_f32_dpp v0, v1, v2 row_shr:3 row_mask:0xf bank_mask:0xf fi:1
v_mov_b32_dpp v0, v1 row_share:3 row_mask:0xf bank_mask:0xf
v_mov_b32_dpp v0, v1 row_xmask:3 row_mask:0xf bank_mask:0xf
v_mov_b32_dpp v0, v1 row_mirror row_mask:0xf bank_mask:0xf
v_mov_b32_dpp v0, v1 row_half_mirror row_mask:0xa bank_mask:0x1
v_mov_b32_dpp v0, v1 quad_perm:[3,2,1,0] row_mask:0xf bank_mask:0xf
v_or_b32_dpp v61, v61, v61 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf fi:1
v_cndmask_b32_dpp v0, v1, v2, vcc_lo quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf
v_add_co_ci_u32_dpp v0, vcc_lo, v1, v2, vcc_lo quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf
v_add_f32 v0, v1, v2 dpp8:[7,6,5,4,3,2,1,0]
v_add_f32 v0, v1, v2 dpp8:[7,6,5,4,3,2,1,0] fi:1
v_mov_b32 v0, v1 dpp8:[0,0,0,0,0,0,0,0]
v_add_f32_sdwa v0, -v1, |v2| clamp dst_sel:BYTE_1 dst_unused:UNUSED_SEXT src0_sel:WORD_0 src1_sel:BYTE_2
v_add_f32_sdwa v0, v1, v2 mul:2 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_mov_b32_sdwa v0, s1 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:BYTE_0
v_mov_b32_sdwa v0, 64 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE src0_sel:BYTE_0
v_add_nc_u32_sdwa v0, sext(v0), v32 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1 src1_sel:DWORD
v_add_nc_u32_sdwa v10, v10, sext(v12) dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:WORD_1
v_add_f32_sdwa v0, v1, s2 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:WORD_0
v_cmp_lt_f32_sdwa s0, v1, v2 src0_sel:WORD_1 src1_sel:DWORD
v_cmp_lt_f32_sdwa vcc_lo, v1, v2 src0_sel:WORD_1 src1_sel:DWORD
v_cmpx_lt_f32_sdwa v1, v2 src0_sel:WORD_1 src1_sel:DWORD
v_cndmask_b32_sdwa v0, v1, v2, vcc_lo dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1 src1_sel:DWORD
v_pk_add_f16 v0, v1, v2 op_sel:[1,0] op_sel_hi:[0,1] neg_lo:[1,0] neg_hi:[0,1]
v_pk_fma_f16 v0, v1, v2, v3 op_sel_hi:[0,0,0]
v_pk_mul_f16 v0, v0, s32 op_sel_hi:[1,0]
v_pk_mul_f16 v11, v11, v16 clamp
v_pk_add_u16 v0, v1, 0x10
v_pk_fma_f16 v0, v1, v2, v3 op_sel:[1,1,1] op_sel_hi:[1,1,1] neg_lo:[0,0,1] neg_hi:[1,0,0] clamp
v_fma_mix_f32 v0, v1, v2, v3 op_sel_hi:[1,1,1]
v_fma_mix_f32 v0, 1.0, v0, v0 op_sel:[0,0,1] op_sel_hi:[0,1,1]
v_fma_mix_f32 v16, s36, v16, neg(0) op_sel:[0,1,0] op_sel_hi:[0,1,0]
v_fma_mixlo_f16 v0, |v1|, -v2, v3 clamp
v_fma_mixhi_f16 v0, v1, v2, v3 op_sel_hi:[1,0,1] clamp
v_dot2_f32_f16 v0, v1, v2, v3 neg_lo:[1,1,0]
v_dot4_i32_i8 v0, 0xeddd14f6, v16, s11
v_dot8_u32_u4 v0, v1, v2, v3
v_interp_p1_f32 v0, v1, attr0.x
v_interp_p2_f32 v0, v1, attr3.w
v_interp_mov_f32 v0, p10, attr1.y
v_interp_mov_f32 v0, p0, attr31.z
v_interp_p1ll_f16 v0, v1, attr2.x
v_interp_p1lv_f16 v0, v1, attr2.z, v3
v_interp_p2_f16 v0, v1, attr2.y, v3 high
ds_write_b32 v1, v2 offset:65535 gds
ds_write_b32 v1, v2
ds_read_b32 v0, v1
ds_read_b64 v[0:1], v2 offset:216
ds_read2_b32 v[20:21], v43 offset0:4 offset1:5
ds_read2st64_b64 v[0:3], v4 offset0:1 offset1:2
ds_write2_b32 v54, v21, v22 offset0:192 offset1:193
ds_add_rtn_u32 v0, v1, v2
ds_add_u32 v1, v2 offset:4
ds_cmpst_rtn_b32 v0, v1, v2, v3
ds_cmpst_b64 v1, v[2:3], v[4:5]
ds_swizzle_b32 v0, v1 offset:swizzle(SWAP,16)
ds_swizzle_b32 v0, v1 offset:swizzle(REVERSE,8)
ds_swizzle_b32 v0, v1 offset:swizzle(BROADCAST,4,1)
ds_swizzle_b32 v0, v1 offset:swizzle(QUAD_PERM,0,1,2,3)
ds_swizzle_b32 v0, v1 offset:swizzle(BITMASK_PERM,"01pip")
ds_swizzle_b32 v0, v1 offset:0xffff
ds_swizzle_b32 v0, v1 offset:0xc123
ds_bpermute_b32 v0, v1, v2 offset:4
ds_permute_b32 v0, v1, v2
ds_append v0 offset:4
ds_consume v0
ds_gws_init v0 offset:8 gds
ds_gws_barrier v0 gds
ds_gws_sema_v offset:4 gds
ds_nop
ds_read_addtid_b32 v0 offset:4
ds_write_addtid_b32 v0 offset:4
ds_write_b96 v1, v[2:4]
ds_write_b128 v12, v[8:11] offset:2048
ds_read_b128 v[0:3], v4
ds_read_u8_d16_hi v0, v1
ds_wrxchg2_rtn_b32 v[0:1], v2, v3, v4 offset0:1 offset1:2
ds_condxchg32_rtn_b64 v[0:1], v2, v[4:5]
ds_ordered_count v0, v1 gds
buffer_load_dword v0, v1, s[4:7], s8 idxen offset:4095
buffer_load_dword v0, v[1:2], s[4:7], 0 idxen offen glc slc dlc
buffer_load_dword v100, v100, s[40:43], 0 offen glc dlc
buffer_load_dword v11, off, s[12:15], 0
buffer_load_dword v[0:1], off, s[4:7], s8 offset:16 tfe
buffer_store_byte v0, off, s[4:7], 1
buffer_store_dwordx4 v[0:3], v7, s[8:11], 0 offen
buffer_atomic_cmpswap v[0:1], v2, s[4:7], 0 offen glc
buffer_atomic_add v0, off, s[16:19], s14
buffer_atomic_add_x2 v[0:1], off, s[4:7], 0
buffer_load_format_d16_xyzw v[0:1], off, s[4:7], 0
buffer_load_format_xyz v[0:2], off, s[4:7], m0
buffer_gl0_inv
buffer_gl1_inv
buffer_load_short_d16_hi v0, off, s[4:7], 0
tbuffer_load_format_xyzw v[0:3], v4, s[4:7], 0 format:[BUF_FMT_32_32_32_32_FLOAT] idxen
tbuffer_store_format_x v0, off, s[4:7], s1 format:[BUF_FMT_8_UNORM] offset:4
tbuffer_load_format_d16_xy v0, off, s[4:7], 0 format:22
tbuffer_load_format_x v0, off, s[4:7], 0 format:0
tbuffer_load_format_x v0, v[2:3], s[4:7], 0 format:[BUF_FMT_10_11_11_FLOAT] idxen offen offset:8 glc slc dlc
image_load v[0:3], v[4:5], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
image_load v[10:11], v28, s[24:31] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm a16 d16
image_load v[0:1], v[2:3], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D d16
image_load v0, v[2:4], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_3D
image_load v[0:1], v[2:3], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D tfe
image_sample v[0:3], v[4:5], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample v[0:3], [v4, v6], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample_lz v[29:31], [v18, v13], s[32:39], s[16:19] dmask:0x7 dim:SQ_RSRC_IMG_2D
image_sample_c_d_o v[0:3], [v4, v6, v7, v8, v9, v10, v11, v12], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample_c_d_o v[0:3], v[4:11], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample_d v[0:3], v[4:9], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample_d v[0:3], v[4:8], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D a16
image_sample_d_g16 v[0:3], v[4:7], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample_l v0, v[4:7], s[8:15], s[16:19] dmask:0x1 dim:SQ_RSRC_IMG_3D glc slc dlc
image_sample_b_cl v[0:3], v[4:7], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
image_sample v[0:3], v[4:6], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_CUBE
image_sample v[0:3], v4, s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_1D r128
image_sample v[0:3], v[4:5], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_1D_ARRAY
image_sample v[0:3], v[4:6], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D_ARRAY
image_gather4 v[0:3], v[4:5], s[8:15], s[16:19] dmask:0x1 dim:SQ_RSRC_IMG_2D
image_gather4_c_lz_o v[0:3], v[4:7], s[8:15], s[16:19] dmask:0x2 dim:SQ_RSRC_IMG_2D
image_get_lod v[0:1], v[4:5], s[8:15], s[16:19] dmask:0x3 dim:SQ_RSRC_IMG_2D
image_load_mip v[0:1], v[4:7], s[8:15] dmask:0x3 dim:SQ_RSRC_IMG_2D_ARRAY unorm
image_load_mip v[0:2], v[4:7], s[8:15] dmask:0x3 dim:SQ_RSRC_IMG_2D_ARRAY unorm tfe lwe
image_store v[0:3], v[4:6], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_3D unorm
image_store_mip v[0:3], v[4:6], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
image_get_resinfo v[0:3], v4, s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D
image_atomic_cmpswap v[0:1], v[2:3], s[8:15] dmask:0x3 dim:SQ_RSRC_IMG_2D glc
image_atomic_add v5, v12, s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm glc a16
image_atomic_add v5, v[12:13], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
image_msaa_load v[0:3], v[4:6], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D_MSAA unorm
image_bvh_intersect_ray v[0:3], v[4:14], s[8:11]
image_bvh_intersect_ray v[0:3], v[4:11], s[8:11] a16
image_bvh64_intersect_ray v[0:3], v[4:15], s[8:11]
flat_load_dword v0, v[1:2] offset:4 glc
flat_load_dwordx4 v[0:3], v[4:5]
flat_store_dwordx4 v[1:2], v[3:6]
flat_store_short_d16_hi v[1:2], v3 offset:2047 slc
flat_atomic_add v0, v[1:2], v3 glc
flat_atomic_add v[1:2], v3
flat_atomic_cmpswap_x2 v[0:1], v[2:3], v[4:7] glc
global_load_dword v0, v[1:2], off offset:-8
global_load_dword v0, v1, s[2:3] offset:16
global_load_dwordx2 v[0:1], v[2:3], off offset:2047 dlc
global_store_dword v1, v2, s[2:3]
global_store_dword v[1:2], v2, off offset:-2048
global_atomic_cmpswap_x2 v[0:1], v2, v[4:7], s[2:3] glc
global_atomic_add v2, v4, s[2:3]
scratch_load_dword v0, v1, off offset:4
scratch_load_dword v0, off, s2 offset:4
scratch_store_dword off, v0, s2 offset:4
scratch_store_dword v1, v0, off
global_load_dword_addtid v0, s[2:3] offset:4
global_store_dword_addtid v0, s[2:3]
exp mrt0 v0, v1, v2, v3 done vm
exp pos0 v0, off, off, off
exp pos4 v0, off, off, off done
exp mrt1 v0, v0, v1, v1 compr
exp mrt2 v0, v0, v1, v1 done compr vm
exp mrtz v0, v1, off, off
exp param3 v0, v1, off, off
exp prim v0, off, off, off done
exp null off, off, off, off done
v_nop
v_nop_e64
v_clrexcp
v_pipeflush
v_swap_b32 v0, v1
v_swaprel_b32 v0, v1
v_movreld_b32 v0, v1
v_cvt_f32_f16_e64 v0, v1 clamp mul:4
v_permlane16_b32 v0, v1, s2, s3 op_sel:[1,0]
v_permlanex16_b32 v110, v109, 0, 0
v_permlanex16_b32 v0, v1, s2, s3 op_sel:[1,1]
v_mov_b32 v0, s0
v_mov_b32 v255, 0x3e22f983
v_mov_b32_e64 v0, 0x41
v_rcp_f32_e64 v0, |v1|
v_add_nc_u32_e64 v0, v1, 0x41 clamp
v_add_nc_u32 v4, 0xffffffc0, v0
v_fmac_f32_e64 v0, v1, 2.0 mul:2
v_med3_i32 v0, -1, 64, -16
s_add_i32 s0, -16, 0x11
v_bfe_u32 v0, v1, 8, 0x1f
v_alignbit_b32 v0, v1, v2, 7
v_cvt_pkrtz_f16_f32 v0, v1, v2
v_mul_lo_u16 v0, v1, v2
v_lshl_or_b32 v0, v1, 2, 0xff
v_lshl_add_u32 v0, s14, 5, v0
v_cubeid_f32 v0, v1, v2, v3
v_sad_u32 v0, v1, v2, v3 clamp
v_xad_u32 v0, v1, v2, v3
v_sub_nc_i32 v0, v1, v2
v_add_nc_i32 v0, v1, v2 clamp
v_mad_u32_u16 v0, v1, v2, v3 op_sel:[1,0,0,0]
v_dot4c_i32_i8 v0, v1, v2
v_dot2c_f32_f16 v0, v1, v2
v_pk_fmac_f16 v0, v1, v2
v_cvt_pk_i16_i32 v0, v1, v2
v_max3_f16 v0, v1, v2, v3
v_cvt_pk_u8_f32 v0, v0, 3, v20
v_mbcnt_hi_u32_b32 v1, -1, v1
v_frexp_exp_i32_f64 v0, v[2:3]
v_cmp_class_f64 vcc_lo, v[0:1], v2
v_qsad_pk_u16_u8 v[0:1], v[2:3], v4, v[6:7]
v_mqsad_u32_u8 v[0:3], v[4:5], v6, v[8:11]
v_lshrrev_b64 v[3:4], 0, 0
v_div_fmas_f64 v[0:1], v[2:3], v[4:5], v[6:7]
