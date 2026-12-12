#include "gpu/shader/pair.hpp"

namespace ps5::gpu {
namespace {
struct Emit {
    float u, v;
};
struct Sample {
    float gain;
};

Emit decode_emit(Word word, std::size_t offset) {
    if ((word >> 24) != 1) throw Error{"unsupported_vertex_opcode", offset};
    if (((word >> 16) & 255) != 3) throw Error{"unsupported_vertex_mask", offset};
    const auto u = (word >> 8) & 255;
    const auto v = word & 255;
    if (u > 1 || v > 1) throw Error{"unsupported_vertex_uv", offset};
    return {float(u), float(v)};
}

Sample decode_sample(std::span<const Word> code) {
    if (code.size() < 2) throw Error{"truncated_shader", 0};
    const auto gain = fragment_gain(code.first(2));
    if (code.size() == 2) throw Error{"truncated_shader", 2};
    const auto word = code[2];
    if ((word >> 24) != 2) throw Error{"unsupported_fragment_opcode", 2};
    if (((word >> 16) & 255) != 15) throw Error{"unsupported_fragment_mask", 2};
    if (((word >> 8) & 255) != 1) throw Error{"unsupported_interpolation", 2};
    if ((word & 255) != 0) throw Error{"unsupported_texture_slot", 2};
    if (code.size() > 3) throw Error{"unsupported_shader", 3};
    return {gain};
}
}

ShaderPair translate_pair(std::span<const Word> vertex, std::span<const Word> fragment) {
    ShaderPair result{};
    for (std::size_t i = 0; i < result.vertices.size(); ++i) {
        if (i == vertex.size()) throw Error{"truncated_vertex", i};
        const auto [u, v] = decode_emit(vertex[i], i);
        result.vertices[i] = {2*u - 1, 1 - 2*v, u, v};
    }
    if (vertex.size() > result.vertices.size()) throw Error{"unsupported_vertex_opcode", 3};
    result.gain = decode_sample(fragment).gain;
    return result;
}
}
