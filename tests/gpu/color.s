// Generated alpha-gated stripes with three independent color scales.
// Assemble with LLVM 19 gfx1010 wave64.
s_inst_prefetch 3
s_mov_b32 m0, s20
s_buffer_load_dwordx2 vcc, s[16:19], null
s_mov_b32 s30, 0x3e800000
s_brev_b32 s31, 1
s_mov_b32 s32, 0x3e000000
s_buffer_load_dwordx4 s[16:19], s[12:15], 0x4e0
s_mov_b32 s33, 0x3fc00000
s_mov_b64 s[28:29], exec
s_wqm_b64 exec, exec
v_interp_p1_f32_e32 v6, v0, attr0.x
v_interp_p1_f32_e32 v7, v0, attr0.y
s_waitcnt lgkmcnt(0)
v_min_f32_sdwa v8, 0.5, s16 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_interp_p2_f32_e32 v6, v1, attr0.x
v_interp_p2_f32_e32 v7, v1, attr0.y
v_mul_f32_e32 v10, vcc_lo, v6
image_sample v9, v[6:7], s[0:7], s[8:11] dmask:0x8 dim:SQ_RSRC_IMG_2D
v_mul_f32_e32 v11, vcc_hi, v7
v_min_f32_sdwa v12, 0.5, s17 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_min_f32_sdwa v13, 0.5, s18 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
s_waitcnt vmcnt(0)
v_cmp_lt_f32_e32 vcc, 0.5, v9
v_cndmask_b32_sdwa v14, 0, s30, vcc dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
s_buffer_load_dword vcc_lo, s[12:15], 0x570
s_waitcnt lgkmcnt(0)
v_madmk_f32 v15, vcc_lo, 0.125, v14
v_mad_f32 v16, 0x3e000000, v10, -v15
v_fract_f32_e32 v16, v16
v_cmp_gt_f32_e32 vcc, v10, v11
v_cndmask_b32_sdwa v17, -1.0, s31, vcc dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_add_f32_e32 v17, v17, v16
v_add_f32_sdwa v18, -0.5, |v17| dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_mad_f32 v19, 0x3f400000, |v18|, s32 clamp
v_ceil_f32_sdwa v20, -v18 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD
v_madak_f32 v20, s32, v20, 0.125
v_mac_f32_e32 v19, v20, v20
v_fmac_f32_e32 v19, 0.5, v19
v_mul_f32_e32 v8, v8, v19
v_mul_f32_e32 v12, v12, v19
v_mul_f32_e32 v13, v13, v19
v_mul_f32_sdwa v8, s33, v8 clamp dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_mul_f32_sdwa v12, s33, v12 clamp dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_mul_f32_sdwa v13, s33, v13 clamp dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_cvt_pkrtz_f16_f32_e32 v20, v8, v12
v_cvt_pkrtz_f16_f32_e64 v21, v13, 1.0
s_mov_b64 exec, s[28:29]
exp mrt0 v20,v20,v21,v21 done compr vm
s_endpgm
