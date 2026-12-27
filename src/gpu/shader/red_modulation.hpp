#pragma once

#include "gpu/commands.hpp"

#include <bit>

namespace ps5::gpu {

// Prove just the all-zero input path of a compiled RDNA fragment program.
// The caller establishes an RGBA8 texture with an unwritten red plane.
// Every lane samples zero regardless of the computed UV. Other input values
// still run the original compiled program, including its divergent branches.
inline bool zero_red_exports_black(std::span<const Word> code) {
    size_t pc = 0;
    const auto take = [&](Word expected) { return pc < code.size() && code[pc++] == expected; };
    const auto finite_unit = [](Word bits) {
        const float f = std::bit_cast<float>(bits);
        return f >= 0 && f <= 1;
    };

    // Track only the registers live on the zero path. Reject control flow,
    // stores and unknown destinations during coordinate calculation.
    bool saved = false, whole_quad = false, quad_saved = false;
    bool zero = false, threshold = false;
    while (pc < code.size() && code[pc] != 0xf0800108) {
        const Word w = code[pc++];
        if ((w >> 16) == 0xbfa0 || w == 0xbefc0314 || w == 0xbf8cc07f) continue;
        if (w == 0xbe90047e && !saved) { saved = true; continue; }
        if (w == 0xbefe0a7e && saved && !whole_quad) { whole_quad = true; continue; }
        if (w == 0xbe92047e && whole_quad) { quad_saved = true; continue; }
        if ((w & 0xff80ffff) == 0xbe8003ff) { // s_mov_b32 literal
            const Word dst = (w >> 16) & 127;
            if (pc == code.size() || (dst != 107 && (dst < 22 || dst > 24))) return false;
            if (dst == 22) threshold = finite_unit(code[pc]);
            ++pc;
            continue;
        }
        // Scalar parameter loads into s[20:21] and vcc_lo.
        if (w == 0xf4240508 || w == 0xf4201a86) {
            if (pc == code.size() || (code[pc++] & 0xffe00000) != 0xfa000000) return false;
            continue;
        }
        if (w == 0x7e000280) { zero = true; continue; } // v_mov_b32 v0, 0
        if ((w >> 26) == 0x32 && ((w >> 16) & 3) < 2) {
            if (!((w >> 18) & 255)) return false; // interpolation overwrites v0
            continue;
        }
        if ((w & 0xffffff00) == 0xd7460000) { // v_lshl_add_u32
            if (!(w & 255) || pc == code.size()) return false;
            const Word operands = code[pc++];
            for (unsigned shift : {0u, 9u, 18u})
                if (((operands >> shift) & 511) == 255) return false;
            continue;
        }
        if (!((w >> 17) & 255)) return false; // VOP1/2 destination v0
        const Word src = w & 511;
        if (src == 233 || src == 234 || src == 249 || src == 250) return false; // SDWA / DPP extensions
        switch (w >> 25) {
        case 0x3f: // conversions, fract, sin, cos
            switch ((w >> 9) & 255) {
            case 6: case 7: case 32: case 53: case 54: break;
            default: return false;
            }
            break;
        case 3: case 8: case 26: case 31: break; // add, mul, shift, mac
        case 32: case 33: // madmk / madak with an explicit literal
            if (src == 255 || pc == code.size()) return false;
            ++pc;
            continue;
        default: return false;
        }
        if (src == 255) {
            if (pc == code.size()) return false;
            ++pc;
        }
    }
    if (!quad_saved || !zero || !threshold) return false;
    // IMAGE_SAMPLE 2D, red only, image s[0:7], sampler s[8:11], result v3.
    if (!take(0xf0800108) || pc == code.size() || (code[pc] & 255) == 255 ||
        (code[pc++] & ~255u) != 0x00400300 ||
        !take(0xbf8c3f70)) return false;
    // Comparisons for the nonzero bands leave EXEC and v0 unchanged.
    if (!take(0x7c0c06ff) || pc == code.size() || !finite_unit(code[pc++]) ||
        !take(0x7c0c06f9) || !take(0x06868218) ||
        !take(0x7c0c06f9) || !take(0x06868017)) return false;
    // CMPX_NLE v3, s22 clears EXEC for every lane. Follow the actual
    // forward EXECZ edge, skipping the unreachable nonzero intensity code.
    if (!take(0x7c382cf9) || !take(0x86060003) || pc == code.size()) return false;
    const Word branch = code[pc++];
    if ((branch >> 16) != 0xbf88 || !(branch & 0xffff) || (branch & 0x8000)) return false;
    pc += branch & 0xffff;
    // Restore WQM. v1 = min(v0, v0 + (v3 - v0) * k) = 0.
    if (!take(0xbefe0412) || !take(0x08020103) || !take(0x40020101) ||
        pc == code.size() || !finite_unit(code[pc++]) || !take(0x1e020300)) return false;
    // Blue adds half intensity with a saturated screen blend. Both terms
    // are zero. Pack RG and BA with alpha one, restore EXEC and export MRT0.
    // Two-source VOP3 instructions may encode the unused third operand
    // as either s0 or inline zero.
    const auto pair = [&](Word operands) {
        return pc < code.size() && (code[pc++] & ~0x02000000u) == operands;
    };
    return take(0x100402f9) && take(0x068626f0) && take(0x5e000301) &&
           take(0x06060501) && take(0xd51f0003) && pair(0x40020501) &&
           take(0xd52f0001) && pair(0x0001e503) && take(0xbefe0410) &&
           take(0xf8001c0f) && take(0x100) && take(0xbf810000);
}
}
