// GFX1010 wave64. The third sample consumes the last use of v[4:5]
// before reusing v4 as the destination. Export 1, T1.a, T0.a, T2.a.
s_inst_prefetch 1
s_mov_b32 m0, s28
s_mov_b64 vcc, exec
s_wqm_b64 exec, exec
v_interp_p1_f32_e32 v4, v0, attr0.x
v_interp_p1_f32_e32 v5, v0, attr0.y
v_interp_p2_f32_e32 v4, v1, attr0.x
v_interp_p2_f32_e32 v5, v1, attr0.y
image_sample v0, v[4:5], s[16:23], s[24:27] dmask:0x8 dim:SQ_RSRC_IMG_2D
image_sample v1, v[4:5], s[0:7], s[24:27] dmask:0x8 dim:SQ_RSRC_IMG_2D
image_sample v4, v[4:5], s[8:15], s[24:27] dmask:0x8 dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(1)
v_cvt_pkrtz_f16_f32_e32 v0, v1, v0
s_waitcnt vmcnt(0)
v_cvt_pkrtz_f16_f32_e32 v1, 1.0, v4
s_mov_b64 exec, vcc
exp mrt0 v1,v1,v0,v0 done compr vm
s_endpgm
