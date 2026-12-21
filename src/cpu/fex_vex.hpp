#pragma once
#include <cstdint>

namespace ps5::cpu {
struct FexMove {
    unsigned width{};
    bool store{}, unaligned{};
};

// Only map 0F. Validate the reserved VEX.vvvv field before rewriting.
// Scalar register moves merge lanes from vvvv. The compatibility engine
// may merge from the old destination instead, so require those to alias.
inline FexMove vex_move(unsigned opcode, unsigned control, bool direct, unsigned dest = 0, bool relative = false) {
    const unsigned pp = control & 3, lhs = (~control >> 3) & 15;
    const bool wide = control & 4;
    // The checked reference only recognizes wide aligned pp=1 moves
    // for the RIP-relative VMOVDQA load. Preserve its #UD elsewhere.
    if (wide && pp == 1 && (opcode == 0x28 || opcode == 0x29 || opcode == 0x7f ||
                            (opcode == 0x6f && !relative))) return {};
    const unsigned packed = wide ? 32 : 16;
    if ((opcode == 0x10 || opcode == 0x11) && pp >= 2) {
        if (wide || lhs != (direct ? dest : 0)) return {};
        return {pp == 2 ? 4u : 8u, opcode == 0x11, true};
    }
    if (lhs) return {};
    switch (opcode) {
    case 0x10: case 0x11:
        return {packed, opcode == 0x11, true};
    case 0x13:
        // VMOVLPS/VMOVLPD write exactly the low 64 bits. Preserve the
        // entire source register, including its high YMM lanes.
        if (!direct && !wide && !(control & 128) && pp <= 1) return {8, true, true};
        break;
    case 0x28: case 0x29:
        if (pp <= 1) return {packed, opcode == 0x29, false};
        break;
    case 0x6f: case 0x7f:
        if (pp == 1 || pp == 2) return {packed, opcode == 0x7f, pp == 2};
        break;
    case 0x6e: case 0x7e:
        if (!direct && !wide && pp == 1) return {control & 128 ? 8u : 4u, opcode == 0x7e, true};
        if (!direct && !wide && pp == 2 && opcode == 0x7e) return {8, false, true};
        break;
    case 0xd6:
        if (!direct && !wide && pp == 1) return {8, true, true};
        break;
    }
    return {};
}
}
