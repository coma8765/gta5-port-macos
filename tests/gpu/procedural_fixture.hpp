#pragma once
#include "gpu/commands.hpp"

// LLVM 19 gfx1010 wave64, tests/gpu/procedural.s.
inline constexpr std::array<ps5::gpu::Word, 59> procedural_fixture{
    0xbfa00003, 0xbefc0314, 0xf4240608, 0xfa000000, 0xf4201a86, 0xfa000570,
    0xbe9a0b81, 0xbe9b03ff, 0x3e000000, 0xbe9c047e, 0xbefe0a7e, 0xc8180000,
    0xc81c0100, 0xbf8cc07f, 0x7e105418, 0x7e125419, 0xc8190001, 0xc81d0101,
    0x40140c6a, 0x3e800000, 0x42160e1b, 0x3e000000, 0x0618150a, 0x7e18410c,
    0x10181908, 0xd541000d, 0x03ce0cf4, 0x061a1af2, 0x7e1c44f9, 0x0016060d,
    0x061e0f07, 0x7e20490f, 0x7e22450f, 0x0624210e, 0x06242511, 0x08260ef0,
    0x062626f9, 0x268606f1, 0x062626f0, 0x3e162709, 0x402a1712, 0x3d800000,
    0x7c080f06, 0x021c34f9, 0x868606f3, 0x061c1d06, 0x201c1c80, 0x4028190e,
    0x3e000000, 0xf0800708, 0x00400a14, 0xbf8c3f70, 0x5e1a170a, 0xd52f000e,
    0x0001e50c, 0xbefe041c, 0xf8001c0f, 0x00000e0d, 0xbf810000,
};

// llvm-mc -triple=amdgcn -mcpu=gfx1010 -mattr=+wavefrontsize64 -show-encoding
inline constexpr auto capped_ramp = [] {
    auto code = procedural_fixture;
    code[35] = 0x0a260ef0; // v_subrev_f32_e32 v19, 0.5, v7
    code[42] = 0x7c020f06; // v_cmp_lt_f32_e32 vcc, v6, v7
    code[46] = 0x1e1c1cf0; // v_min_f32_e32 v14, 0.5, v14
    return code;
}();
