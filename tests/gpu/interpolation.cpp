#include "gpu/shader/interpolation.hpp"
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

// llvm-mc-19 -triple=amdgcn -mcpu=gfx1030 -show-encoding tests/gpu/interpolation.s
static constexpr std::array<Word, 29> shader{
    0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e,
    0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
    0xf0800f08, 0x00400408,
    0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201, 0xc82d0101, 0xc8010301,
    0xbf8c3f70,
    0x1008090a, 0x100a1705, 0x100c1906, 0x100e0f00,
    0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000
};

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void rejects(std::span<const Word> words, std::string_view reason, std::size_t pc) {
    try {
        decode_interpolation(words);
    } catch (const Error& e) {
        check(e.stage && std::string_view(e.stage) == "fragment", "wrong stage");
        if (e.reason != reason || e.offset != pc) throw;
        check(pc < words.size() ? e.operation == words[pc] : !e.operation, "wrong opcode");
        return;
    }
    throw std::runtime_error("invalid program accepted");
}

int main() try {
    auto code = shader;
    const auto program = decode_interpolation(code);
    code.fill(0);
    check(program.resource_sgpr() == 0 && program.sampler_sgpr() == 8 &&
          program.m0_sgpr() == 12 && program.vgpr_count() == 13, "incorrect registers");
    check(program.sample_offset() == 10, "wrong sample offset");
    for (Word i = 0; i < 2; ++i) {
        auto coord = program.uv()[i];
        check(coord.channel == i && coord.attribute == 1 && coord.offset == 9 - i, "wrong UV");
    }
    constexpr unsigned p2[]{14, 16, 15, 17};
    for (Word i = 0; i < 4; ++i) {
        auto value = program.rgba()[i];
        check(value.input.attribute == 0 && value.input.channel == i &&
              value.input.offset == p2[i] && value.sampled == i &&
              value.offset == 19 + i, "wrong product");
    }

    // Rename descriptors, P1/P2 temporary v12 and packed export v8.
    code = shader;
    code[1] = 0xbefc0302;
    code[11] = 0x00c40408; // s[16:23], s[24:27]
    code[6] = 0xcbfc0200;
    code[15] = 0xcbfd0201;
    code[21] = 0x100dff06;
    code[24] = 0x5e200b04;
    code[27] = 0x00000910;
    auto renamed = decode_interpolation(code);
    check(renamed.resource_sgpr() == 16 && renamed.sampler_sgpr() == 24 &&
          renamed.m0_sgpr() == 2 && renamed.vgpr_count() == 256 &&
          renamed.rgba()[2].input.channel == 2, "incorrect register renaming");

    // Move IMAGE_SAMPLE past three more interpolations. Swap U/V, mix
    // channel sources, swap low/high halves, then swap exported pairs.
    code = shader;
    std::rotate(code.begin() + 10, code.begin() + 12, code.begin() + 15);
    for (auto pc : {4, 5, 8, 9}) code[pc] ^= 0x100;
    code[19] = 0x10080b0a; // v4 = color.r * texel.g
    code[20] = 0x100a1905; // v5 = texel.g * color.b
    code[24] = 0x5e100905; // low v5, high v4
    code[27] = 0x00000809;
    auto routed = decode_interpolation(code);
    check(routed.sample_offset() == 13 && routed.uv()[0].channel == 1 &&
          routed.uv()[1].channel == 0, "wrong coordinate routing");
    constexpr unsigned sampled[]{2, 3, 1, 1}, colors[]{2, 3, 2, 0};
    for (Word i = 0; i < 4; ++i)
        check(routed.rgba()[i].input.channel == colors[i] && routed.rgba()[i].sampled == sampled[i],
              "wrong packed routing");

    for (std::size_t i = 0; i < shader.size(); ++i)
        rejects(std::span(shader).first(i), "truncated_shader", (i == 11 || i == 27) ? i - 1 : i);
    auto bad = [&](std::size_t i, Word word, std::string_view reason) {
        auto copy = shader;
        copy[i] = word;
        rejects(copy, reason, (i == 11 || i == 27) ? i - 1 : i);
    };
    bad(0, 0xbf800000, "unsupported_prefetch");
    bad(1, 0xbefc036a, "unsupported_interpolation_m0");
    bad(2, 0xbeea047f, "missing_exec_save");
    bad(3, 0xbefe0a6a, "missing_wqm");
    bad(4, 0xc8220400, "unsupported_interpolation_opcode");
    bad(4, 0xc8200600, "unsupported_interpolation_attribute");
    bad(4, 0xc8200401, "invalid_interpolation_p1");
    bad(5, 0xc8200500, "invalid_interpolation_p1"); // partial overwritten
    bad(8, 0xc8250401, "invalid_interpolation_p2"); // mismatched attr
    bad(9, 0xc8210400, "invalid_interpolation_p2"); // wrong barycentric
    code = shader;
    std::swap(code[12], code[13]); // P1 reads v0 after overwrite
    rejects(code, "invalid_interpolation_p1", 13);
    bad(10, 0xf0800708, "unsupported_interpolation_opcode");
    for (auto operands : {0x004004ff, 0x0040fd08, 0x04400408, 0x00590408,
                          0x03600408, 0x00200408, 0x00600408})
        bad(11, operands, "unsupported_interpolation_binding");
    bad(11, 0x00400407, "invalid_interpolation_uv");
    bad(11, 0x00400a08, "overwritten_interpolation");
    bad(12, 0xc8100100, "pending_interpolation_write");
    bad(18, 0xbf8c3f71, "missing_interpolation_wait");
    bad(19, 0x1008080a, "unsupported_interpolation_math"); // SGPR
    bad(19, 0x10080908, "invalid_interpolation_product"); // UV
    bad(20, 0x100a1704, "invalid_interpolation_product"); // stale sample
    bad(23, 0x5e120f0b, "invalid_interpolation_pack");
    bad(25, 0xbefe0400, "missing_exec_restore");
    bad(26, 0xf800180f, "unsupported_interpolation_export");
    bad(27, 0x00010908, "unsupported_interpolation_export");
    bad(27, 0x00000907, "invalid_interpolation_export");
    bad(28, 0xbf800000, "missing_interpolation_end");
    std::vector<Word> words(shader.begin(), shader.end());
    words.push_back(0);
    rejects(words, "interpolation_trailing_code", 29);
    words.resize(max_interpolation_words + 1);
    rejects(words, "interpolation_word_limit", max_interpolation_words);
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
