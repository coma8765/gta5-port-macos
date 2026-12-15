#include "gpu/shader/pixel.hpp"
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

// Assemble tests/gpu/pixel.s with llvm-mc -triple=amdgcn -mcpu=gfx1030 -show-encoding.
static constexpr std::array<Word, 9> half_rgb{
    0xf0800f08, 0x00400200, 0xbf8c3f70,
    0x100404f0, 0x100606f0, 0x100808f0,
    0xf800180f, 0x05040302, 0xbf810000
};

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void rejects(std::span<const Word> words, std::string_view reason, std::size_t pc) {
    try {
        decode_pixel(words);
    } catch (const Error& e) {
        check(e.stage && std::string_view(e.stage) == "fragment", "wrong stage");
        check(e.reason == reason && e.offset == pc, "wrong diagnostic");
        check(pc < words.size() ? e.operation == words[pc] : !e.operation, "wrong opcode");
        return;
    }
    throw std::runtime_error("invalid program accepted");
}

int main() try {
    auto code = half_rgb;
    const auto program = decode_pixel(code);
    code.fill(0);
    const auto source = emit_pixel(program);
    check(source.find("image.sample(state, in.uv)") != std::string::npos, "missing image_sample");
    check(program.math().size() == 3 && program.mrt0().offset == 6, "incorrect boundaries");
    for (Word i = 0; i < 3; ++i) {
        auto op = program.math()[i];
        check(op.op == PixelOp::multiply && op.offset == 3 + i && op.input == i &&
              op.literal_bits == 0x3f000000, "incorrect operand");
    }
    check(program.mrt0().rgba == std::array<Word, 4>{4, 5, 6, 3}, "wrong export");

    Word chain[]{
        0xf0800f08, 0x00400200, 0xbf8c0000,
        0x100c04ff, 0x3e800000, // v_mul_f32_e32 v6, 0.25, v2
        0x06040cff, 0x3e800000, // v_add_f32_e32 v2, 0.25, v6
        0x100e08f2,             // v_mul_f32_e32 v7, 1.0, v4 (dead)
        0xf800180f, 0x05020304, // exp mrt0 v4, v3, v2, v5 done vm
        0xbf810000, 0xbf9f0000
    };
    auto swizzle = emit_pixel(decode_pixel(chain));
    check(swizzle.find(" + f4;") != std::string::npos &&
          swizzle.find("return float4(texel.b, texel.g, f5, texel.a)") != std::string::npos &&
          swizzle.find("float f6") == std::string::npos, "incorrect dependency or dead code");
    rejects(std::span(chain).first(4), "truncated_shader", 3);
    chain[7] = 0x100e0ef2;
    rejects(chain, "unsupported_pixel_input", 7); // dead code must validate too
    chain[4] = 0x7fc00000;
    rejects(chain, "unsupported_pixel_literal", 3);

    constexpr std::size_t pcs[]{0, 0, 2, 3, 4, 5, 6, 6, 8};
    for (std::size_t i = 0; i < half_rgb.size(); ++i)
        rejects(std::span(half_rgb).first(i), "truncated_shader", pcs[i]);
    auto bad = [&](std::size_t i, Word word, std::string_view reason, std::size_t pc) {
        auto copy = half_rgb;
        copy[i] = word;
        rejects(copy, reason, pc);
    };
    bad(0, 0xf0800708, "unsupported_pixel_sample", 0); // dmask
    bad(1, 0x00410200, "unsupported_pixel_binding", 0); // texture
    bad(1, 0x00600200, "unsupported_pixel_binding", 0); // sampler
    bad(1, 0x00400201, "unsupported_pixel_binding", 0); // coordinates
    bad(2, 0xbf8c3f71, "missing_pixel_wait", 2);
    bad(3, 0x10040400, "unsupported_pixel_operand", 3);
    bad(3, 0xbf820000, "unsupported_pixel_opcode", 3);
    bad(6, 0xf800180e, "unsupported_pixel_opcode", 6);
    bad(7, 0x06040302, "unsupported_pixel_input", 6);
    bad(8, 0xbf800000, "missing_pixel_end", 8);
    std::vector<Word> words(half_rgb.begin(), half_rgb.end());
    words.push_back(0xbf820000);
    rejects(words, "pixel_trailing_code", 9);
    words.resize(257);
    rejects(words, "pixel_word_limit", 256);
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
