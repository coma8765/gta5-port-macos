// Synthetic repeating U ramp and piecewise V offset. LLVM 19 gfx1010 wave64.
s_inst_prefetch 3
s_mov_b32 m0, s20
s_buffer_load_dwordx2 s[24:25], s[16:19], null
s_buffer_load_dword vcc_lo, s[12:15], 0x570
s_brev_b32 s26, 1
s_mov_b32 s27, 0x3e000000
s_mov_b64 s[28:29], exec
s_wqm_b64 exec, exec
v_interp_p1_f32_e32 v6, v0, attr0.x
v_interp_p1_f32_e32 v7, v0, attr0.y
s_waitcnt lgkmcnt(0)
v_rcp_f32_e32 v8, s24
v_rcp_f32_e32 v9, s25
v_interp_p2_f32_e32 v6, v1, attr0.x
v_interp_p2_f32_e32 v7, v1, attr0.y
v_madmk_f32 v10, vcc_lo, 0.25, v6
v_madak_f32 v11, s27, v7, 0.125
v_add_f32_e32 v12, v10, v10
v_fract_f32_e32 v12, v12
v_mul_f32_e32 v12, v8, v12
v_mad_f32 v13, 2.0, v6, -1.0
v_add_f32_e32 v13, 1.0, v13
v_ceil_f32_sdwa v14, -v13 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD
v_add_f32_e32 v15, v7, v7
v_floor_f32_e32 v16, v15
v_ceil_f32_e32 v17, v15
v_add_f32_e32 v18, v14, v16
v_add_f32_e32 v18, v17, v18
v_sub_f32_e32 v19, 0.5, v7
v_add_f32_sdwa v19, -0.5, |v19| dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_add_f32_e32 v19, 0.5, v19
v_mac_f32_e32 v11, v9, v19
v_madmk_f32 v21, v18, 0.0625, v11
v_cmp_gt_f32_e32 vcc, v6, v7
v_cndmask_b32_sdwa v14, -1.0, s26, vcc dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_add_f32_e32 v14, v6, v14
v_max_f32_e32 v14, 0, v14
v_madmk_f32 v20, v14, 0.125, v12
image_sample v[10:12], v[20:21], s[0:7], s[8:11] dmask:0x7 dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(0)
v_cvt_pkrtz_f16_f32_e32 v13, v10, v11
v_cvt_pkrtz_f16_f32_e64 v14, v12, 1.0
s_mov_b64 exec, s[28:29]
exp mrt0 v13,v13,v14,v14 done compr vm
s_endpgm
