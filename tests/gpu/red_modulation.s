// Synthetic wave64 fragment. The nonzero band is deliberately simple.
// llvm-mc -triple=amdgcn -mcpu=gfx1010 -mattr=+wavefrontsize64,-wavefrontsize32
s_mov_b64 s[16:17], exec
s_wqm_b64 exec, exec
s_mov_b64 s[18:19], exec
s_mov_b32 s22, 0x3d800000
s_mov_b32 s23, 0x3e000000
s_mov_b32 s24, 0x3ec00000
v_mov_b32 v0, 0
image_sample v3, v[1:2], s[0:7], s[8:11] dmask:0x1 dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(0)
v_cmp_ge_f32_e32 vcc, 0x3f200000, v3
v_cmp_ge_f32_sdwa s[2:3], s24, v3 src0_sel:DWORD src1_sel:DWORD
v_cmp_ge_f32_sdwa s[0:1], s23, v3 src0_sel:DWORD src1_sel:DWORD
v_cmpx_nle_f32_sdwa v3, s22 src0_sel:DWORD src1_sel:DWORD
s_cbranch_execz 1
v_mov_b32 v0, 1.0
s_mov_b64 exec, s[18:19]
v_sub_f32_e32 v1, v3, v0
v_madmk_f32 v1, v1, 0x3e000000, v0
v_min_f32_e32 v1, v0, v1
v_mul_f32_sdwa v2, 0.5, v1 clamp dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:DWORD
v_cvt_pkrtz_f16_f32_e32 v0, v1, v1
v_add_f32_e32 v3, v1, v2
v_mac_f32_e64 v3, v1, -v2
v_cvt_pkrtz_f16_f32_e64 v1, v3, 1.0
s_mov_b64 exec, s[16:17]
exp mrt0, v0, v0, v1, v1 done compr vm
s_endpgm
