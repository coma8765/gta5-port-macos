#include "gpu/shader/pair.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void rejects(std::span<const Word> vertex, std::span<const Word> fragment,
                    std::string_view reason, std::size_t offset) {
    try {
        translate_pair(vertex, fragment);
    } catch (const Error& error) {
        if (error.reason == reason && error.offset == offset) return;
        throw std::runtime_error("incorrect synthetic shader diagnostic");
    }
    throw std::runtime_error("accepted malformed synthetic shader");
}

int main() {
    Word fragment[]{0x7e0002ff, 0x3f000000, 0x020f0100, 0};
    auto code = std::span(fragment).first(3);
    const auto pair = translate_pair(triangle_vertex, code);
    const std::array<std::array<float, 4>, 3> expected{{
        {-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}
    }};
    if (pair.vertices != expected || pair.gain != .5f || pair.color_op != ColorOp::identity)
        throw std::runtime_error("incorrect synthetic shader result");

    const auto program = lower_pair(pair);
    const std::array<EmitUV, 3> corners{{{false,false}, {true,false}, {false,true}}};
    if (program.vertex != corners || program.fragment.rgb.gain != .5f ||
        program.fragment.rgb.operation != ColorOp::identity)
        throw std::runtime_error("incorrect lowered program");
    const auto source = emit_msl(program);
    auto invocation = pair;
    invocation.gain = .25f;
    invocation.color_op = ColorOp::invert;
    if (source.empty() || emit_msl(lower_pair(invocation)) != source)
        throw std::runtime_error("baked in dynamic fragment data");
    invocation.vertices[0][0] = 0;
    try {
        lower_pair(invocation);
        throw std::runtime_error("accepted inconsistent clip position");
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "invalid_vertex_operand" || e.offset != 0) throw;
    }

    Word vertex[]{0x01030000, 0x01030101, 0x01030001, 0};
    auto v = std::span(vertex).first(3);
    if (translate_pair(v, code).vertices[1] != std::array<float, 4>{1, -1, 1, 1})
        throw std::runtime_error("ignored synthetic vertex operand");
    if (emit_msl(lower_pair(translate_pair(v, code))) == source)
        throw std::runtime_error("ignored constant UV in Metal");
    rejects(vertex, code, "unsupported_vertex_opcode", 3);
    rejects(v.first(2), code, "truncated_vertex", 2);
    vertex[1] = 0x02030100;
    rejects(v, code, "unsupported_vertex_opcode", 1);
    vertex[1] = 0x01010100;
    rejects(v, code, "unsupported_vertex_mask", 1);
    vertex[1] = 0x01030200;
    rejects(v, code, "unsupported_vertex_uv", 1);
    vertex[1] = 0x01030102;
    rejects(v, code, "unsupported_vertex_uv", 1);

    rejects(triangle_vertex, fragment, "unsupported_shader", 3);
    rejects(triangle_vertex, code.first(1), "truncated_shader", 0);
    rejects(triangle_vertex, code.first(2), "truncated_shader", 2);
    for (Word opcode : {3u, 4u}) {
        const auto op = opcode == 3 ? ColorOp::swap_rb : ColorOp::invert;
        fragment[2] = (opcode << 24) | 0x0f0100;
        const auto translated = translate_pair(triangle_vertex, code);
        if (translated.color_op != op || translated.gain != .5f || translated.vertices != expected)
            throw std::runtime_error("incorrect synthetic color operation");
        fragment[2] = (opcode << 24) | 0x070100;
        rejects(triangle_vertex, code, "unsupported_fragment_mask", 2);
        fragment[2] = (opcode << 24) | 0x0f0101;
        rejects(triangle_vertex, code, "unsupported_texture_slot", 2);
    }
    fragment[2] = 0x050f0100;
    rejects(triangle_vertex, code, "unsupported_fragment_opcode", 2);
    fragment[2] = 0x010f0100;
    rejects(triangle_vertex, code, "unsupported_fragment_opcode", 2);
    fragment[2] = 0x02070100;
    rejects(triangle_vertex, code, "unsupported_fragment_mask", 2);
    fragment[2] = 0x020f0200;
    rejects(triangle_vertex, code, "unsupported_interpolation", 2);
    fragment[2] = 0x020f0101;
    rejects(triangle_vertex, code, "unsupported_texture_slot", 2);
    fragment[1] = 0x7fc00000;
    rejects(triangle_vertex, code, "invalid_gain", 1);
    fragment[0] = 0x7e0202ff;
    rejects(triangle_vertex, code, "unsupported_destination", 0);
    fragment[0] = 0xffffffff;
    rejects(triangle_vertex, code.first(1), "unsupported_shader", 0);
}
