// llvm-mc-19 -triple=amdgcn -mcpu=gfx1010 -show-encoding
// Synthetic wave64 program. Preserve the index in v1 and rename all data VGPRs.
v_lshl_add_u32 v1, s8, 6, v0
v_mov_b32_e32 v6, s6
v_mov_b32_e32 v4, s4
v_mov_b32_e32 v7, s7
v_mov_b32_e32 v5, s5
buffer_store_format_xyzw v[4:7], v1, s[0:3], 0 idxen
s_endpgm
