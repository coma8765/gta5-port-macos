// llvm-mc -triple=amdgcn -mcpu=gfx1030 -show-encoding indexed.s
buffer_load_dword v1, v0, s[0:3], 0 idxen
s_waitcnt vmcnt(0)
v_xor_b32_e32 v1, 0xa50ff05a, v1
buffer_store_dword v1, v0, s[4:7], 0 idxen
s_endpgm
