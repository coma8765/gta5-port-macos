// Generated horizontal FIR. Weights from center outward: [0.34375, 0.1875, 0.09375, 0.046875].
s_inst_prefetch 3
s_mov_b32 m0, s16
s_buffer_load_dword s16, s[12:15], 0x584
s_mov_b64 vcc, exec
s_wqm_b64 exec, exec
v_mov_b32_e32 v3, 0
v_interp_p1_f32_e32 v2, v0, attr0.x
v_interp_p1_f32_e32 v31, v0, attr0.y
v_interp_p2_f32_e32 v2, v1, attr0.x
v_interp_p2_f32_e32 v31, v1, attr0.y
image_get_resinfo v0, v3, s[0:7] dmask:1 dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(0)
v_cvt_f32_u32_e32 v0, v0
v_rcp_f32_e32 v1, v0
s_waitcnt lgkmcnt(0)
v_mul_f32_e32 v0, s16, v1
v_mad_f32 v20, -s16, v1, v2
v_mad_f32 v21, s16, v1, v2
v_mad_f32 v30, -2.0, v0, v2
v_madmk_f32 v28, v0, 0x40400000, v2
v_mad_f32 v24, 2.0, v0, v2
image_sample v[4:7], v[30:31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
image_sample v[8:11], [v20, v31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
image_sample v[12:15], [v2, v31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
image_sample v[16:19], [v21, v31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
v_madmk_f32 v30, v0, 0xc0400000, v2
image_sample v[20:23], [v24, v31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
image_sample v[24:27], [v28, v31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
image_sample v[28:31], v[30:31], s[0:7], s[8:11] dmask:15 dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(6)
v_mul_f32_e32 v4, 0x3dc00000, v4
v_mul_f32_e32 v5, 0x3dc00000, v5
v_mul_f32_e32 v6, 0x3dc00000, v6
v_mul_f32_e32 v7, 0x3dc00000, v7
s_waitcnt vmcnt(5)
v_madmk_f32 v4, v8, 0x3e400000, v4
v_madmk_f32 v5, v9, 0x3e400000, v5
v_madmk_f32 v6, v10, 0x3e400000, v6
v_madmk_f32 v7, v11, 0x3e400000, v7
s_waitcnt vmcnt(0)
v_add_f32_e32 v24, v28, v24
v_add_f32_e32 v25, v29, v25
v_add_f32_e32 v26, v30, v26
v_add_f32_e32 v27, v31, v27
v_madmk_f32 v4, v12, 0x3eb00000, v4
v_madmk_f32 v5, v13, 0x3eb00000, v5
v_madmk_f32 v6, v14, 0x3eb00000, v6
v_madmk_f32 v7, v15, 0x3eb00000, v7
v_madmk_f32 v4, v16, 0x3e400000, v4
v_madmk_f32 v5, v17, 0x3e400000, v5
v_madmk_f32 v6, v18, 0x3e400000, v6
v_madmk_f32 v7, v19, 0x3e400000, v7
v_madmk_f32 v4, v20, 0x3dc00000, v4
v_madmk_f32 v5, v21, 0x3dc00000, v5
v_madmk_f32 v6, v22, 0x3dc00000, v6
v_madmk_f32 v7, v23, 0x3dc00000, v7
v_madmk_f32 v4, v24, 0x3d400000, v4
v_madmk_f32 v5, v25, 0x3d400000, v5
v_madmk_f32 v6, v26, 0x3d400000, v6
v_madmk_f32 v7, v27, 0x3d400000, v7
v_cvt_pkrtz_f16_f32_e32 v4, v4, v5
v_cvt_pkrtz_f16_f32_e32 v6, v6, v7
s_mov_b64 exec, vcc
exp mrt0 v4,v4,v6,v6 done compr vm
s_endpgm
