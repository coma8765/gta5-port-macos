// llvm-mc-19 -triple=amdgcn -mcpu=gfx1010 -mattr=+wavefrontsize64 -filetype=obj
// GFX1010 wave64. The fixture uses v16..21 for clip and reciprocal temporaries.
s_inst_prefetch 3
s_bfe_u32 vcc_hi, s3, 0x80008
s_and_b32 s0, s3, 0xff
s_lshl_b32 vcc_lo, vcc_hi, 12
s_or_b32 m0, s0, vcc_lo
s_nop 0
s_sendmsg sendmsg(MSG_GS_ALLOC_REQ)
s_sub_i32 vcc_lo, 64, vcc_hi
s_lshr_b64 exec, -1, vcc_lo
exp prim v0, off, off, off done
s_sub_i32 vcc_lo, 64, s0
s_waitcnt expcnt(0)
s_lshr_b64 exec, -1, vcc_lo
v_mov_b32_e32 v16, 0
s_load_dwordx2 s[4:5], s[18:19], null
s_mov_b32 s6, 0x022c0204
s_mov_b32 s7, 0x0fac03ac
s_buffer_load_dwordx2 s[18:19], s[8:11], null
s_nop 0
s_buffer_load_dwordx2 s[8:9], s[12:15], null
v_mov_b32_e32 v17, 1.0
s_waitcnt lgkmcnt(0)

// Float4 selector
s_lshl_b32 vcc_hi, s4, 4
s_bfe_u32 vcc_lo, s4, 0x1001a
s_and_b32 vcc_hi, vcc_hi, 0x1f0
s_cmp_eq_u32 0, vcc_lo
s_load_dwordx4 s[0:3], s[16:17], vcc_hi
s_cselect_b64 s[10:11], exec, 0
s_bfe_u32 s14, s4, 0x70007
s_bfe_u32 vcc_lo, s4, 0x20005
s_lshl_b32 s15, s14, 12
s_lshl4_add_u32 vcc_hi, vcc_lo, 0xc0000
s_waitcnt lgkmcnt(0)
s_and_b32 vcc_lo, s3, 0xfff80000
s_bfe_u64 s[12:13], s[6:7], vcc_hi
s_or_b32 vcc_lo, vcc_lo, s15
v_cndmask_b32_e64 v0, v8, v5, s[10:11]
s_or_b32 vcc_lo, vcc_lo, s12
s_bfe_u32 vcc_hi, s4, 0xc000e
s_cmp_eq_u32 s14, 0
v_rcp_f32_e32 v18, s18
s_cselect_b32 s3, s3, vcc_lo
s_lshl_b32 vcc_lo, s5, 4
buffer_load_format_xyzw v[0:3], v0, s[0:3], vcc_hi idxen

// UNORM selector
s_and_b32 vcc_lo, vcc_lo, 0x1f0
s_bfe_u32 vcc_hi, s5, 0x1001a
s_load_dwordx4 s[0:3], s[16:17], vcc_lo
s_cmp_eq_u32 0, vcc_hi
v_rcp_f32_e32 v19, s19
s_cselect_b64 s[10:11], exec, 0
s_bfe_u32 s4, s5, 0x70007
s_bfe_u32 vcc_hi, s5, 0x20005
s_waitcnt lgkmcnt(0)
s_and_b32 s12, s3, 0xfff80000
s_lshl_b32 vcc_lo, s4, 12
s_lshl4_add_u32 vcc_hi, vcc_hi, 0xc0000
s_or_b32 s12, s12, vcc_lo
s_bfe_u64 vcc, s[6:7], vcc_hi
v_cndmask_b32_e64 v4, v8, v5, s[10:11]
s_or_b32 vcc_lo, s12, vcc_lo
s_bfe_u32 vcc_hi, s5, 0xc000e
s_cmp_eq_u32 s4, 0
v_cvt_f32_i32_e32 v20, s9
s_cselect_b32 s3, s3, vcc_lo
v_cvt_f32_i32_e32 v21, s8
buffer_load_format_xyzw v[4:7], v4, s[0:3], vcc_hi idxen

v_rcp_f32_e32 v20, v20
v_rcp_f32_e32 v21, v21
s_waitcnt vmcnt(1)
v_mul_f32_e32 v0, v0, v18
v_mul_f32_e32 v1, v1, v19
v_mul_f32_e32 v3, v3, v20
v_mul_f32_e32 v2, v2, v21
v_mad_f32 v0, 2.0, v0, -1.0
v_mad_f32 v1, -2.0, v1, 1.0
exp pos0 v0,v1,v16,v17 done
s_waitcnt vmcnt(0)
exp param0 v4,v5,v6,v7
exp param1 v2,v3,off,off
s_endpgm
