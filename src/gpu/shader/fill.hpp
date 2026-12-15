#pragma once
#include "gpu/commands.hpp"
#include <string>

namespace ps5::gpu {
inline constexpr std::size_t fill_words = 9;
inline constexpr Word fill_group_size = 64;

// GFX1010: one indexed uint4 store per thread. The only variable part of
// the lowered operation is the routing from s[4:7] to the stored components.
class FillProgram {
    std::array<Word, 4> components{};
    FillProgram() = default;
    friend FillProgram decode_fill(std::span<const Word>);
public:
    auto channels() const { return components; }
};

inline FillProgram decode_fill(std::span<const Word> code) try {
    std::size_t cursor = 0;
    auto next = [&](std::size_t pc) {
        if (cursor == code.size()) throw Error{"truncated_shader", pc};
        return code[cursor++];
    };

    // V_LSHL_ADD_U32: (group X in s8 << 6) + local X in v0.
    // The supported resource layout provides v0..v7. After this read
    // of v0 the payload moves can reuse it unless it now holds the index.
    const auto index_op = next(0);
    if ((index_op & ~7u) != 0xd7460000 || next(0) != 0x04010c08)
        throw Error{"invalid_fill_index", 0};
    const auto index = index_op & 7;
    std::array<std::optional<Word>, 8> values{};
    for (unsigned i = 0; i < 4; ++i) {
        const auto pc = cursor;
        const auto move = next(pc);
        const auto dst = (move >> 17) & 255, src = move & 511;
        if ((move & 0xfe01fe00) != 0x7e000200 || src < 4 || src > 7 ||
            dst >= values.size() || dst == index || values[dst])
            throw Error{"invalid_fill_move", pc};
        values[dst] = src - 4;
    }

    // BUFFER_STORE_FORMAT_XYZW, only IDXEN, no modifiers or offsets.
    // Require VADDR to carry the index and VDATA to name four initialized
    // VGPRs. Resolve their definitions in store order, not issue order.
    const auto pc = cursor;
    if (next(pc) != 0xe01c2000) throw Error{"invalid_fill_store", pc};
    const auto operands = next(pc);
    const auto first = (operands >> 8) & 255;
    if ((operands & 0xffff00ff) != (0x80000000 | index) || first > 4)
        throw Error{"invalid_fill_binding", pc};
    FillProgram program;
    for (unsigned i = 0; i < 4; ++i) {
        const auto source = values[first + i];
        if (!source) throw Error{"invalid_fill_binding", pc};
        program.components[i] = *source;
    }
    const auto end = cursor;
    if (next(end) != 0xbf810000) throw Error{"missing_fill_end", end};
    if (cursor != code.size()) throw Error{"fill_trailing_code", cursor};
    return program;
} catch (Error& e) {
    e.at_word("compute", code);
    throw;
}

inline std::string emit_fill(const FillProgram& program) {
    // A zero-origin grid of complete 64-thread groups makes the guest
    // shift-add exactly the global X coordinate. No bounds masking is needed.
    std::string source = R"(#include <metal_stdlib>
using namespace metal;
kernel void fill_main(constant uint4& value [[buffer(0)]],
                      device uint4* dst [[buffer(1)]],
                      uint x [[thread_position_in_grid]]) {
    dst[x] = value.)";
    for (const auto component : program.channels()) source += "xyzw"[component];
    return source + ";\n}\n";
}
}
