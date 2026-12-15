#include "gpu/shader/vertex.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

// Assembled from tests/gpu/vertex.s with llvm-mc-19 -mcpu=gfx1030.
static constexpr std::array<Word, 10> shader{
    0xe0382000, 0x80000100, 0xbf8c3f70, 0x7e0a0280, 0x7e0c02f2,
    0xf80008cf, 0x06050201, 0xf8000203, 0x00000403, 0xbf810000
};

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void rejects(std::span<const Word> code, std::string_view reason, std::size_t offset) {
    try {
        decode_vertex(code);
    } catch (const Error& e) {
        check(e.stage && std::string_view(e.stage) == "vertex", "wrong vertex stage");
        check(e.reason == reason && e.offset == offset, "wrong diagnostic");
        check(offset < code.size() ? e.operation == code[offset] : !e.operation, "wrong opcode");
        return;
    }
    throw std::runtime_error("accepted malformed vertex shader");
}

int main() try {
    auto code = shader;
    const auto program = decode_vertex(code);
    code.fill(0);
    const auto source = emit_vertex(program);
    check(source.find("vertex PixelInput triangle(") != std::string::npos, "missing vertex entry");
    const auto pos = program.position();
    const auto uv = program.uv();
    check(pos.offset == 5 && pos.first == 0 && pos.second == 1, "bad position export");
    check(uv.offset == 7 && uv.first == 2 && uv.second == 3, "bad UV export");
    check(source.find("float4(record.xy, 0.0f, 1.0f), record.zw") != std::string::npos,
          "lost component routing");

    // A register rename must preserve the exports. A component swap must
    // survive translation even though the input layout stays the same.
    code = shader;
    code[3] = 0x7e0e02f2; // v_mov_b32_e32 v7, 1.0
    code[4] = 0x7e0c0280; // v_mov_b32_e32 v6, 0
    code[6] = 0x07060201;
    check(emit_vertex(decode_vertex(code)) == source, "unfolded constants");
    code[6] = 0x07060102;
    code[8] = 0x00000304;
    const auto swapped = emit_vertex(decode_vertex(code));
    check(swapped.find("float4(record.yx, 0.0f, 1.0f), record.wz") != std::string::npos,
          "lost reordered channels");

    constexpr std::size_t starts[]{0, 0, 2, 3, 4, 5, 5, 7, 7, 9};
    for (std::size_t i = 0; i < shader.size(); ++i)
        rejects(std::span(shader).first(i), "truncated_shader", starts[i]);
    auto bad = [&](std::size_t index, Word word, std::string_view reason, std::size_t pc) {
        auto copy = shader;
        copy[index] = word;
        rejects(copy, reason, pc);
    };
    bad(0, 0xe0381000, "unsupported_vertex_load", 0); // OFFEN
    bad(0, 0xe0382001, "unsupported_vertex_load", 0); // nonzero offset
    bad(1, 0x80010100, "unsupported_vertex_binding", 0); // descriptor
    bad(1, 0x80000101, "unsupported_vertex_binding", 0); // index
    bad(2, 0xbf8c3f71, "missing_vertex_wait", 2);
    bad(3, 0x7e000280, "unsupported_vertex_destination", 3); // v0
    bad(3, 0x7e080280, "unsupported_vertex_destination", 3); // v4
    bad(3, 0x7e100280, "unsupported_vertex_destination", 3); // v8
    bad(4, 0x7e0a02f2, "unsupported_vertex_destination", 4); // overwrite
    bad(4, 0x7e0c0280, "unsupported_vertex_move", 4); // second zero
    bad(4, 0x7e0c0281, "unsupported_vertex_move", 4); // integer 1
    bad(5, 0xf80000cf, "unsupported_vertex_export", 5); // no DONE
    bad(6, 0x05060201, "unsupported_vertex_routing", 5); // z,w swapped
    bad(6, 0x06050200, "unsupported_vertex_routing", 5); // index as float
    bad(7, 0xf800020f, "unsupported_vertex_export", 7); // wrong mask
    bad(8, 0x00000703, "unsupported_vertex_routing", 7); // uninitialized
    bad(8, 0x00010403, "unsupported_vertex_routing", 7); // nonzero unused source
    bad(9, 0xbf820000, "missing_vertex_end", 9);

    std::vector<Word> padded(shader.begin(), shader.end());
    padded.resize(256, 0xbf9f0000);
    check(emit_vertex(decode_vertex(padded)) == source, "padding changed shader");
    padded.back() = 0xbf820000;
    rejects(padded, "vertex_trailing_code", 255);
    padded.push_back(0);
    rejects(padded, "vertex_word_limit", 256);
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
