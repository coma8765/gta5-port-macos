s_inst_prefetch 1
s_mov_b32 m0, s12
s_mov_b64 vcc, exec
s_wqm_b64 exec, exec
v_interp_p1_f32_e32 v8, v0, attr1.x
v_interp_p1_f32_e32 v9, v0, attr1.y
v_interp_p1_f32_e32 v12, v0, attr0.z
v_interp_p1_f32_e32 v10, v0, attr0.x
v_interp_p2_f32_e32 v9, v1, attr1.y
v_interp_p2_f32_e32 v8, v1, attr1.x
image_sample v[4:7], v[8:9], s[0:7], s[8:11] dmask:0xf dim:SQ_RSRC_IMG_2D
v_interp_p1_f32_e32 v11, v0, attr0.y
v_interp_p1_f32_e32 v0, v0, attr0.w
v_interp_p2_f32_e32 v10, v1, attr0.x
v_interp_p2_f32_e32 v12, v1, attr0.z
v_interp_p2_f32_e32 v11, v1, attr0.y
v_interp_p2_f32_e32 v0, v1, attr0.w
s_waitcnt vmcnt(0)
v_mul_f32_e32 v4, v10, v4
v_mul_f32_e32 v5, v5, v11
v_mul_f32_e32 v6, v6, v12
v_mul_f32_e32 v7, v0, v7
v_cvt_pkrtz_f16_f32_e32 v9, v6, v7
v_cvt_pkrtz_f16_f32_e32 v8, v4, v5
s_mov_b64 exec, vcc
exp mrt0 v8,v8,v9,v9 done compr vm
s_endpgm
