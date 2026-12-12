#include "gpu/commands.hpp"

#include <bit>
#include <cmath>

namespace ps5::gpu {
Move literal_move(std::span<const Word> code) {
    if (code.empty()) throw Error{"truncated_shader", 0};
    // VOP1 opcode 1, literal source 255. Only VDST (bits 17–24) varies.
    if ((code[0] & 0xfe01ffff) != 0x7e0002ff) throw Error{"unsupported_shader", 0};
    if (code.size() < 2) throw Error{"truncated_shader", 0};
    return {(code[0] >> 17) & 0xff, code[1]};
}

float fragment_gain(std::span<const Word> code) {
    const auto move = literal_move(code);
    if (move.vdst != 0) throw Error{"unsupported_destination", 0};
    const auto gain = std::bit_cast<float>(move.literal);
    if (!std::isfinite(gain) || gain < 0 || gain > 1) throw Error{"invalid_gain", 1};
    if (code.size() > 2) throw Error{"unsupported_shader", 2};
    return gain;
}
}
