// GFX1010 wave64, normalized UVs in attr0.xy.
// Scalar parameters supply amplitude, angular frequency and phase.
s_inst_prefetch 2
s_mov_b32 m0, s20
s_buffer_load_dwordx2 s[24:25], s[16:19], null
s_buffer_load_dword vcc_lo, s[12:15], 0x570
s_mov_b64 s[26:27], exec
s_wqm_b64 exec, exec
v_interp_p1_f32_e32 v8, v0, attr0.y
s_waitcnt lgkmcnt(0)
v_mul_f32_sdwa v10, 2.0, s24 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_interp_p1_f32_e32 v9, v0, attr0.x
v_mad_f32 v11, 2.0, s24, -1.0
v_interp_p2_f32_e32 v8, v1, attr0.y
v_rcp_f32_e32 v10, v10
v_interp_p2_f32_e32 v9, v1, attr0.x
v_mad_f32 v12, s25, v8, vcc_lo
v_mul_f32_e32 v13, v9, v10
v_add_f32_e32 v11, v9, v11
v_mul_f32_e32 v12, 0.15915494, v12
v_max_f32_e32 v13, 0, v13
v_mad_f32 v10, -v10, v11, 1.0 clamp
v_sin_f32_e32 v11, v12
v_min_f32_e32 v13, v10, v13
v_mul_f32_e32 v10, s24, v11
v_mac_f32_e32 v9, v13, v10
image_sample v[4:7], [v9, v8], s[0:7], s[8:11] dmask:0xf dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(0)
v_cvt_pkrtz_f16_f32_e32 v8, v4, v5
v_cvt_pkrtz_f16_f32_e32 v9, v6, v7
s_mov_b64 exec, s[26:27]
exp mrt0 v8,v8,v9,v9 done compr vm
s_endpgm
