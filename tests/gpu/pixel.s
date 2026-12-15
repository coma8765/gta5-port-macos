// llvm-mc -triple=amdgcn -mcpu=gfx1030 -show-encoding pixel.s
image_sample v[2:5], v[0:1], s[0:7], s[8:11] dmask:0xf dim:SQ_RSRC_IMG_2D
s_waitcnt vmcnt(0)
v_mul_f32_e32 v2, 0.5, v2
v_mul_f32_e32 v3, 0.5, v3
v_mul_f32_e32 v4, 0.5, v4
exp mrt0 v2, v3, v4, v5 done vm
s_endpgm
