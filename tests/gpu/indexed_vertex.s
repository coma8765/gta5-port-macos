s_bfe_u32 vcc_hi, s3, 0x80008
s_lshl_b32 vcc_lo, vcc_hi, 12
s_and_b32 s0, s3, 0xff
s_or_b32 m0, s0, vcc_lo
s_sendmsg sendmsg(MSG_GS_ALLOC_REQ)
s_sub_i32 vcc_lo, 64, vcc_hi
s_lshr_b64 exec, -1, vcc_lo
exp prim v0, off, off, off done
s_sub_i32 vcc_lo, 64, s0
s_waitcnt expcnt(0)
s_lshr_b64 exec, -1, vcc_lo
s_load_dwordx4 s[16:19], s[12:13], 0
s_waitcnt lgkmcnt(0)
buffer_load_dwordx2 v[6:7], v5, s[16:19], 0 idxen offset:24
buffer_load_dwordx4 v[8:11], v5, s[16:19], 0 idxen
v_mov_b32_e32 v2, 0
v_mov_b32_e32 v3, 1.0
s_waitcnt vmcnt(0)
exp pos0 v6,v7,v2,v3 done
exp param3 v8,v9,v10,v11
exp param0 v3,v3,v3,v3
s_endpgm
