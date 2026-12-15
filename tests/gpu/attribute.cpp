#include "gpu/shader/attribute.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

// Assembled from tests/gpu/attribute.s with llvm-mc-19 -mcpu=gfx1030.
static constexpr std::array<Word, 10> shader{
    0xe00c2000, 0x80000100, 0xe00c2000, 0x80010500, 0xbf8c3f70,
    0xf80008cf, 0x04030201, 0xf8000203, 0x00000605, 0xbf810000
};

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void rejects(std::span<const Word> code, std::string_view reason, std::size_t offset) {
    try {
        decode_attribute(code);
    } catch (const Error& e) {
        check(e.stage && std::string_view(e.stage) == "vertex", "wrong stage");
        check(e.reason == reason && e.offset == offset, "wrong diagnostic");
        check(offset < code.size() ? e.operation == code[offset] : !e.operation, "wrong opcode");
        return;
    }
    throw std::runtime_error("accepted malformed attribute shader");
}

int main() try {
    auto code = shader;
    const auto program = decode_attribute(code);
    code.fill(0);
    const auto source = emit_attribute(program);
    check(source.find("vertex PixelInput triangle(") != std::string::npos, "missing attribute vertex entry");
    static_assert(AttributeProgram::valid_layout(2, 16));
    static_assert(!AttributeProgram::valid_layout(1, 16)); // v8 unavailable
    static_assert(!AttributeProgram::valid_layout(2, 8));  // s[4:7] unavailable
    static_assert(!AttributeProgram::valid_layout(0x42, 16));
    static_assert(AttributeProgram::record_bytes == 20);
    static_assert(is_attribute(shader) && !is_attribute({}));
    check(!is_attribute(code), "unrecognized shader classified as attributes");
    check(program.position.format == AttributeFormat::float32x4 &&
          program.color.format == AttributeFormat::unorm8x4 &&
          program.uv() == std::array<Word, 2>{0, 1}, "wrong attribute IR");
    check(source.find("vertices + 5u * id") != std::string::npos &&
          source.find("float4(bytes) / 255.0f") != std::string::npos, "incorrect input layout");

    for (Word x = 0; x < 4; ++x) {
        for (Word y = 0; y < 4; ++y) {
            auto words = shader;
            words[8] = 5 + x + ((5 + y) << 8);
            const auto expected = std::string("return {pos, color.") + "rgba"[x] + "rgba"[y] + "};";
            check(emit_attribute(decode_attribute(words)).find(expected) != std::string::npos,
                  "incorrect PARAM0 routing");
        }
    }
    constexpr std::size_t starts[]{0, 0, 2, 2, 4, 5, 5, 7, 7, 9};
    for (std::size_t i = 0; i < shader.size(); ++i)
        rejects(std::span(shader).first(i), "truncated_shader", starts[i]);
    auto bad = [&](std::size_t index, Word word, std::string_view reason) {
        auto copy = shader;
        copy[index] = word;
        rejects(copy, reason, starts[index]);
    };
    bad(0, 0xe00c1000, "unsupported_attribute_load");
    bad(1, 0x80000101, "unsupported_attribute_binding");
    bad(2, 0xe00c2001, "unsupported_attribute_load");
    bad(3, 0x80000500, "unsupported_attribute_binding");
    bad(3, 0x80010400, "unsupported_attribute_binding");
    bad(4, 0xbf8c3f71, "missing_attribute_wait");
    bad(5, 0xf80000cf, "unsupported_attribute_position");
    bad(6, 0x05030201, "unsupported_attribute_position");
    bad(7, 0xf800020f, "unsupported_attribute_export");
    bad(8, 0x00000604, "unsupported_attribute_routing");
    bad(8, 0x00000905, "unsupported_attribute_routing");
    bad(8, 0x00010605, "unsupported_attribute_routing");
    bad(9, 0xbf820000, "missing_attribute_end");
    std::vector<Word> padded(shader.begin(), shader.end());
    padded.resize(256, 0xbf9f0000);
    check(emit_attribute(decode_attribute(padded)) == source, "padding changed code");
    padded.back() = 0xbf820000;
    rejects(padded, "attribute_trailing_code", 255);
    padded.push_back(0);
    rejects(padded, "attribute_word_limit", 256);
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
