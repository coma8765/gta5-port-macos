#pragma once
#include "gpu/commands.hpp"

#include <string>

namespace ps5::gpu {
// Generated GFX10.3 program. BUFFER_LOAD_FORMAT_XYZW takes its format
// from the V#, so the host must check both descriptors before execution.
// The opcode selects a decoder only and does not establish a valid program.
inline constexpr std::size_t max_attribute_words = 256;
inline constexpr bool is_attribute(std::span<const Word> code) {
    return !code.empty() && code.front() == 0xe00c2000;
}

enum class AttributeFormat { float32x4, unorm8x4 };
struct AttributeFetch {
    std::size_t offset;
    Word first_sgpr, first_vgpr;
    AttributeFormat format;
};

class AttributeProgram {
    std::array<Word, 2> channels;
    AttributeProgram(Word u, Word v) : channels{u, v} {}
    friend AttributeProgram decode_attribute(std::span<const Word>);

public:
    static constexpr AttributeFetch position{0, 0, 1, AttributeFormat::float32x4};
    static constexpr AttributeFetch color{2, 4, 5, AttributeFormat::unorm8x4};
    static constexpr std::size_t wait_offset = 4, pos_offset = 5, param_offset = 7;
    static constexpr Word packed_words = 5;
    static constexpr std::size_t record_bytes = packed_words * sizeof(Word);
    // Wave64: VGPRS encodes groups of four minus one, including index v0.
    // USER_SGPR occupies bits 1..5. Only this exact layout is supported.
    static constexpr Word rsrc1 = (color.first_vgpr + 3) / 4;
    static constexpr Word rsrc2 = (color.first_sgpr + 4) << 1;
    static constexpr bool valid_layout(Word first, Word second) {
        return first == rsrc1 && second == rsrc2;
    }
    std::array<Word, 2> uv() const { return channels; } // zero-based RGBA
};

inline AttributeProgram decode_attribute(std::span<const Word> code) try {
    using Program = AttributeProgram;
    if (code.size() > max_attribute_words) throw Error{"attribute_word_limit", max_attribute_words};
    auto word = [&](std::size_t pc, std::size_t index = 0) {
        if (pc + index >= code.size()) throw Error{"truncated_shader", pc};
        return code[pc + index];
    };
    // IDXEN on v0, no byte offset, flags or modifiers. Require both
    // disjoint four-VGPR loads and completion before either export.
    for (auto fetch : {Program::position, Program::color}) {
        if (word(fetch.offset) != 0xe00c2000)
            throw Error{"unsupported_attribute_load", fetch.offset};
        const auto fields = 0x80000000u | ((fetch.first_sgpr / 4) << 16) | (fetch.first_vgpr << 8);
        if (word(fetch.offset, 1) != fields)
            throw Error{"unsupported_attribute_binding", fetch.offset};
    }
    const Word wait = word(Program::wait_offset);
    if (wait != 0xbf8c3f70 && wait != 0xbf8c0000)
        throw Error{"missing_attribute_wait", Program::wait_offset};
    if (word(Program::pos_offset) != 0xf80008cf || word(Program::pos_offset, 1) != 0x04030201)
        throw Error{"unsupported_attribute_position", Program::pos_offset};
    if (word(Program::param_offset) != 0xf8000203)
        throw Error{"unsupported_attribute_export", Program::param_offset};
    const auto pair = word(Program::param_offset, 1);
    const Word u = (pair & 255) - Program::color.first_vgpr;
    const Word v = ((pair >> 8) & 255) - Program::color.first_vgpr;
    if (pair >> 16 || u >= 4 || v >= 4)
        throw Error{"unsupported_attribute_routing", Program::param_offset};
    if (word(9) != 0xbf810000) throw Error{"missing_attribute_end", 9};
    for (std::size_t pc = 10; pc < code.size(); ++pc)
        if (code[pc] != 0 && code[pc] != 0xbf800000 && code[pc] != 0xbf9f0000)
            throw Error{"attribute_trailing_code", pc};
    return {u, v};
} catch (Error& e) {
    e.at_word("vertex", code);
    throw;
}

// Append to emit_pixel. Each host-packed record contains four raw float
// words and a little-endian RGBA8 word. No per-record alignment padding.
inline std::string emit_attribute(const AttributeProgram& program) {
    std::string source = R"(
vertex PixelInput triangle(uint id [[vertex_id]], device const uint* vertices [[buffer(0)]]) {
    device const uint* p = vertices + 5u * id;
    float4 pos = as_type<float4>(uint4(p[0], p[1], p[2], p[3]));
    uint4 bytes = (uint4(p[4]) >> uint4(0, 8, 16, 24)) & 255u;
    float4 color = float4(bytes) / 255.0f;
)";
    const auto [u, v] = program.uv();
    return source + "    return {pos, color." + "rgba"[u] + "rgba"[v] + "};\n}\n";
}
}
