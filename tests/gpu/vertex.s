// llvm-mc -triple=amdgcn -mcpu=gfx1030 -show-encoding vertex.s
buffer_load_dwordx4 v[1:4], v0, s[0:3], 0 idxen
s_waitcnt vmcnt(0)
v_mov_b32_e32 v5, 0
v_mov_b32_e32 v6, 1.0
exp pos0 v1, v2, v5, v6 done
exp param0 v3, v4, off, off
s_endpgm
