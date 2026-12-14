#pragma once
#include "gpu/commands.hpp"

#include <string>

namespace ps5::gpu {
// RDNA 2 ISA MUBUF, SOPP, VOP1 and EXP. v0 is the vertex index. The
// host validates the s[0:3] descriptor and packs four dwords per vertex.
inline constexpr std::size_t max_vertex_words = 256;

struct VertexFetch {
    static constexpr Word resource_sgpr = 0, buffer_slot = 0, words = 4;
    static constexpr std::size_t offset = 0, wait_offset = 2;
};

// Both exports select float32 components of the same fetch. The restricted
// position export has constant z=0, w=1 after folding the two moves.
struct VertexExport {
    std::size_t offset;
    Word first, second; // zero-based components of the four-dword record
};
class VertexProgram {
    VertexExport pos, param;
    VertexProgram(VertexExport p, VertexExport uv) : pos(p), param(uv) {}
    friend VertexProgram decode_vertex(std::span<const Word>);
public:
    static constexpr VertexFetch fetch{};
    VertexExport position() const { return pos; }
    VertexExport uv() const { return param; }
};

inline VertexProgram decode_vertex(std::span<const Word> code) try {
    if (code.size() > max_vertex_words) throw Error{"vertex_word_limit", max_vertex_words};
    auto word = [&](std::size_t pc, std::size_t index = 0) {
        if (pc + index >= code.size()) throw Error{"truncated_shader", pc};
        return code[pc + index];
    };

    // BUFFER_LOAD_DWORDX4 v[1:4], v0, s[0:3], 0 idxen, no modifiers.
    if (word(0) != 0xe0382000) throw Error{"unsupported_vertex_load", 0};
    if (word(0, 1) != 0x80000100) throw Error{"unsupported_vertex_binding", 0};
    const Word wait = word(2);
    if (wait != 0xbf8c3f70 && wait != 0xbf8c0000) throw Error{"missing_vertex_wait", 2};

    // V_MOV_B32_e32 to distinct temporaries v5..v7 in either order.
    // Inline integer zero and float one have different operand encodings.
    Word zero = 0, one = 0;
    for (std::size_t pc = 3; pc <= 4; ++pc) {
        const auto inst = word(pc);
        const auto dst = (inst >> 17) & 255;
        if (dst < 5 || dst > 7 || dst == zero || dst == one)
            throw Error{"unsupported_vertex_destination", pc};
        const auto op = inst & 0xfe01ffff;
        if (op == 0x7e000280 && !zero) zero = dst;
        else if (op == 0x7e0002f2 && !one) one = dst;
        else throw Error{"unsupported_vertex_move", pc};
    }

    auto output = [&](std::size_t pc, Word header, Word upper) {
        if (word(pc) != header) throw Error{"unsupported_vertex_export", pc};
        const Word registers = word(pc, 1);
        const auto x = registers & 255;
        const auto y = (registers >> 8) & 255;
        if (!x || x > 4 || !y || y > 4 || (registers >> 16) != upper)
            throw Error{"unsupported_vertex_routing", pc};
        return VertexExport{pc, x - 1, y - 1};
    };
    const auto position = output(5, 0xf80008cf, zero | (one << 8)); // POS0 xyzw DONE
    const auto uv = output(7, 0xf8000203, 0); // PARAM0 xy
    if (word(9) != 0xbf810000) throw Error{"missing_vertex_end", 9};
    for (std::size_t pc = 10; pc < code.size(); ++pc)
        if (code[pc] != 0 && code[pc] != 0xbf800000 && code[pc] != 0xbf9f0000)
            throw Error{"vertex_trailing_code", pc};
    return {position, uv};
} catch (Error& e) {
    e.at_word("vertex", code);
    throw;
}

// Append to emit_pixel's source to share its PixelInput stage interface.
inline std::string emit_vertex(const VertexProgram& program) {
    auto pair = [](VertexExport out) {
        return std::string("record.") + "xyzw"[out.first] + "xyzw"[out.second];
    };
    std::string source = R"(
vertex PixelInput triangle(uint id [[vertex_id]], device const uint* vertices [[buffer(0)]]) {
    device const uint* p = vertices + 4u * id;
    float4 record = as_type<float4>(uint4(p[0], p[1], p[2], p[3]));
)";
    return source + "    return {float4(" + pair(program.position()) + ", 0.0f, 1.0f), " +
           pair(program.uv()) + "};\n}\n";
}
}
