#include "gpu/shader/masked.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
// tests/gpu/masked.s assembled with llvm-mc-19 for GFX10.3 wave64.
constexpr std::array<Word, masked_words> shader{
    0xbfa00002, 0xbefc030c, 0xbe90047e, 0xbefe0a7e, 0xc8200400,
    0xc8240500, 0xc8210401, 0xc8250501, 0xf0800f08, 0x00400408,
    0xbf8c3f70, 0x7c0408f9, 0x06869280, 0x7c040cf2, 0x7c040af9,
    0x068694f2, 0x87ea126a, 0x87ea6a14, 0x8a906a10, 0xbf840013,
    0xbefe0a10, 0xc8280000, 0xc82c0100, 0xc8300200, 0xc8340300,
    0xc8290001, 0xc82d0101, 0xc8310201, 0xc8350301, 0x10081504,
    0x100a1705, 0x100c1906, 0x100e1b07, 0x5e100b04, 0x5e120f06,
    0xbefe0410, 0xf8001c0f, 0x00000908, 0xbf810000, 0xbefe0480,
    0xf8001c00, 0x00000000, 0xbf810000,
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("wrong masked program");
}

void reject(std::span<const Word> code, std::size_t offset) {
    try {
        decode_masked(code);
    } catch (const Error& e) {
        if (e.offset != offset || !e.stage || std::string_view(e.stage) != "fragment") throw;
        if (offset < code.size()) check(e.operation == code[offset]);
        else check(!e.operation);
        return;
    }
    throw std::runtime_error("accepted malformed masked program");
}

void valid() {
    const auto program = decode_masked(shader);
    check(program.key() == std::array<Word, 3>{0, 1, 1});
    const auto& color = program.products();
    check(color.resource_sgpr() == 0 && color.sampler_sgpr() == 8 && color.m0_sgpr() == 12);
    check(color.vgpr_count() == 14 && color.sample_offset() == 8);
    for (unsigned i = 0; i < 2; ++i)
        check(color.uv()[i].channel == i && color.uv()[i].offset == 6+i);
    for (unsigned i = 0; i < 4; ++i) {
        const auto p = color.rgba()[i];
        check(p.sampled == i && p.input.channel == i && p.input.attribute == 0);
        check(p.offset == 29+i && p.input.offset == 25+i);
    }
    // SDWA, VCC and SDWA compare R, B and G respectively.
    for (unsigned rgb = 0; rgb < 8; ++rgb) {
        auto code = shader;
        for (unsigned i = 0; i < 3; ++i) {
            constexpr unsigned positions[]{12, 15, 13};
            auto& cmp = code[positions[i]];
            cmp = (cmp & ~255u) | ((rgb >> i) & 1 ? 0xf2 : 0x80);
        }
        const auto key = decode_masked(code).key();
        for (unsigned i = 0; i < 3; ++i) check(key[i] == ((rgb >> i) & 1));
    }
    // M0 already holds its parameter when EXEC is saved. After IMAGE_SAMPLE
    // both descriptors are dead and their registers can hold compare masks.
    auto code = shader;
    code[2] = 0xbe8c047e;
    code[12] = 0x06868080;
    code[15] = 0x068688f2;
    code[16] = 0x87ea006a;
    code[17] = 0x87ea6a08;
    code[18] = 0x8a8c6a0c;
    code[20] = 0xbefe0a0c;
    code[35] = 0xbefe040c;
    code[37] = 0x00000809; // swap exported pairs
    check(decode_masked(code).products().rgba()[0].sampled == 2);
}

void invalid() {
    for (unsigned i = 0; i < shader.size(); ++i) reject(std::span(shader).first(i), i);
    std::vector<Word> longer(shader.begin(), shader.end());
    longer.push_back(0);
    reject(longer, shader.size());
    auto bad = [&](unsigned pc, Word word, unsigned offset) {
        auto code = shader;
        code[pc] = word;
        reject(code, offset);
    };
    bad(0, 0xbfa00001, 0);
    bad(1, 0xbefc0308, 8); // M0 in sampler
    bad(2, 0xbe88047e, 2); // saved EXEC would clobber sampler
    bad(2, 0xbeea047e, 2); // saved EXEC in VCC
    bad(2, 0xbe91047e, 2); // unaligned mask
    bad(3, 0xbefe0a10, 3);
    bad(6, shader[6] ^ 0x100, 6);
    bad(8, 0xf0800708, 8);
    bad(9, 0x0040040a, 8);
    bad(10, 0xbf8c3f71, 10);
    bad(11, shader[11] ^ 0x200, 11); // compare G twice
    bad(12, shader[12] ^ 0x10000, 12); // source selection
    bad(12, 0x06869080, 12); // compare clobbers saved EXEC
    bad(12, 0x0686ea80, 12); // compare into VCC
    bad(13, 0x7c040cf0, 13); // 0.5
    bad(13, 0x7c040ef2, 13); // alpha
    bad(14, shader[14] ^ 0x20000, 14);
    bad(15, 0x068692f2, 15); // two live compares share one pair
    for (unsigned i : {16, 17, 18, 20, 35, 36, 38, 39, 40, 41, 42})
        bad(i, shader[i] ^ 1, i);
    for (Word branch : {0xbf840012u, 0xbf840014u, 0xbf84ffffu, 0xbf850013u})
        bad(19, branch, 19);
    bad(21, 0xc8100000, 21); // clobber a sampled channel
    bad(25, shader[25] ^ 0x100, 25);
    bad(29, 0x1008150a, 29);
    bad(33, 0x5e100b0a, 33);
    bad(37, 0x00000900, 36);
    try {
        decode_interpolation(shader);
    } catch (const Error& e) {
        check(e.offset == 0);
        return;
    }
    throw std::runtime_error("masked program entered the straight-line decoder");
}
}

int main(int argc, char** argv) try {
    if (argc == 2) {
        std::ifstream input(argv[1], std::ios::binary);
        for (auto word : shader)
            for (unsigned i = 0; i < 4; ++i)
                check(input.get() == int((word >> (8*i)) & 255));
        check(input.get() == EOF && input.eof());
    }
    valid();
    invalid();
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
