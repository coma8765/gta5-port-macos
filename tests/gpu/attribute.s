// llvm-mc -triple=amdgcn -mcpu=gfx1030 -show-encoding attribute.s
buffer_load_format_xyzw v[1:4], v0, s[0:3], 0 idxen
buffer_load_format_xyzw v[5:8], v0, s[4:7], 0 idxen
s_waitcnt vmcnt(0)
exp pos0 v1, v2, v3, v4 done
exp param0 v5, v6, off, off
s_endpgm
