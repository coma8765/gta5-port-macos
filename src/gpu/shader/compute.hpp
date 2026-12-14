#pragma once
#include "gpu/commands.hpp"
#include <string>

namespace ps5::gpu {
// Generated ABI. V_MOV_B32 v0, literal followed by fixture instruction
// (05 XOR/store, v0, input slot 0, output slot 1). Each x indexes one uint.
struct ComputeProgram {
    Word mask;
};

inline ComputeProgram decode_compute(std::span<const Word> code) try {
    const auto move = literal_move(code);
    if (move.vdst != 0) throw Error{"unsupported_destination", 0};
    if (code.size() == 2) throw Error{"truncated_shader", 2};
    if (code[2] != 0x05000001) throw Error{"unsupported_compute_store", 2};
    if (code.size() > 3) throw Error{"unsupported_shader", 3};
    return {move.literal};
} catch (Error& e) {
    e.at_word("compute", code);
    throw;
}

inline std::string emit_compute(ComputeProgram program) {
    return R"(#include <metal_stdlib>
using namespace metal;
kernel void xor_store(const device uint* src [[buffer(0)]],
                      device uint* dst [[buffer(1)]],
                      uint x [[thread_position_in_grid]]) {
    dst[x] = src[x] ^ )" + std::to_string(program.mask) + "u;\n}\n";
}
}
