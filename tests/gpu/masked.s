// llvm-mc-19 -triple=amdgcn -mcpu=gfx1030 -mattr=+wavefrontsize64 -filetype=obj
// Synthetic wave64 shader with scratch masks in s[16:21].
s_inst_prefetch 2
s_mov_b32 m0, s12
s_mov_b64 s[16:17], exec
s_wqm_b64 exec, exec
v_interp_p1_f32_e32 v8, v0, attr1.x
v_interp_p1_f32_e32 v9, v0, attr1.y
v_interp_p2_f32_e32 v8, v1, attr1.x
v_interp_p2_f32_e32 v9, v1, attr1.y
image_sample v[4:7], v[8:9], s[0:7], s[8:11] dmask:0xf dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(0)
v_cmp_eq_f32_sdwa s[18:19], 0, v4 src0_sel:DWORD src1_sel:DWORD
v_cmp_eq_f32_e32 vcc, 1.0, v6
v_cmp_eq_f32_sdwa s[20:21], 1.0, v5 src0_sel:DWORD src1_sel:DWORD
s_and_b64 vcc, vcc, s[18:19]
s_and_b64 vcc, s[20:21], vcc
s_andn2_b64 s[16:17], s[16:17], vcc
s_cbranch_scc0 .Lempty
s_wqm_b64 exec, s[16:17]
v_interp_p1_f32_e32 v10, v0, attr0.x
v_interp_p1_f32_e32 v11, v0, attr0.y
v_interp_p1_f32_e32 v12, v0, attr0.z
v_interp_p1_f32_e32 v13, v0, attr0.w
v_interp_p2_f32_e32 v10, v1, attr0.x
v_interp_p2_f32_e32 v11, v1, attr0.y
v_interp_p2_f32_e32 v12, v1, attr0.z
v_interp_p2_f32_e32 v13, v1, attr0.w
v_mul_f32_e32 v4, v4, v10
v_mul_f32_e32 v5, v5, v11
v_mul_f32_e32 v6, v6, v12
v_mul_f32_e32 v7, v7, v13
v_cvt_pkrtz_f16_f32_e32 v8, v4, v5
v_cvt_pkrtz_f16_f32_e32 v9, v6, v7
s_mov_b64 exec, s[16:17]
exp mrt0 v8,v8,v9,v9 done compr vm
s_endpgm
.Lempty:
s_mov_b64 exec, 0
exp mrt0 off,off,off,off done compr vm
s_endpgm
