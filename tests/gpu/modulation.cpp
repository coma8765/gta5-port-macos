#include "gpu/shader/modulation.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
// tests/gpu/modulation.s assembled for GFX1010 wave64 with LLVM 19.
constexpr std::array<Word, modulation_words> shader{
    0xbfa00002, 0xbefc0314, 0xf4240608, 0xfa000000, 0xf4201a86,
    0xfa000570, 0xbe9a047e, 0xbefe0a7e, 0xc8200100, 0xbf8cc07f,
    0x101430f9, 0x868606f4, 0xc8240000, 0xd541000b, 0x03cc30f4,
    0xc8210101, 0x7e14550a, 0xc8250001, 0xd541000c, 0x01aa1019,
    0x101a1509, 0x06161709, 0x101818f8, 0x201a1a80, 0xd541800a,
    0x23ca170a, 0x7e166b0c, 0x1e1a1b0a, 0x10141618, 0x3e12150d,
    0xf0800f0a, 0x00400409, 0x00000008, 0xbf8c3f70, 0x5e100b04,
    0x5e120f06, 0xbefe041a, 0xf8001c0f, 0x00000908, 0xbf810000,
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("wrong modulation program");
}

void reject(std::span<const Word> code, std::size_t offset) {
    try {
        decode_modulation(code);
    } catch (const Error& e) {
        if (!e.stage || std::string_view(e.stage) != "fragment" || e.offset != offset) throw;
        if (offset < code.size()) check(e.operation == code[offset]);
        else check(!e.operation);
        return;
    }
    throw std::runtime_error("invalid modulation program accepted");
}

void valid() {
    const auto p = decode_modulation(shader);
    check(p.m0_sgpr() == 20 && p.resource_sgpr() == 0 && p.sampler_sgpr() == 8);
    check(p.vgpr_count() == 14 && p.sample_offset() == 30 && p.turns_bits() == 0x3e22f983);
    const auto a = p.parameters(), b = p.phase();
    check(a.resource_sgpr == 16 && a.byte_offset == 0 && a.words == 2 && a.offset == 2);
    check(b.resource_sgpr == 12 && b.byte_offset == 0x570 && b.words == 1 && b.offset == 4);
    check(p.uv()[0].attribute == 0 && p.uv()[0].channel == 0 && p.uv()[0].offset == 17);
    check(p.uv()[1].attribute == 0 && p.uv()[1].channel == 1 && p.uv()[1].offset == 15);

    // The M0 parameter is dead before the pair load. The second buffer
    // descriptor has already been read when its low half saves EXEC.
    auto renamed = shader;
    renamed[2] = 0xf4240508;  // s[20:21]
    renamed[6] = 0xbe8c047e;  // s[12:13]
    renamed[10] = 0x101428f9;
    renamed[14] = 0x03cc28f4;
    renamed[19] = 0x01aa1015;
    renamed[28] = 0x10141614;
    renamed[36] = 0xbefe040c;
    check(decode_modulation(renamed).vgpr_count() == 14);

    // Sample overwrites both coordinates after reading them. Pack the
    // results in place and route the new pairs to the compressed export.
    renamed[31] = 0x00400809;
    renamed[34] = 0x5e101308; // v8 = pack(v8,v9)
    renamed[35] = 0x5e12170a; // v9 = pack(v10,v11)
    check(decode_modulation(renamed).sample_offset() == 30);

    // Descriptor locations come from SMEM and MIMG, independently of the
    // physical VGPR routes and the original control's SGPR layout.
    renamed[2] = 0xf4240518; // s[48:51]
    renamed[4] = 0xf4201a9a; // s[52:55]
    renamed[31] = (10u << 21) | (8u << 16) | 0x0809;
    const auto moved = decode_modulation(renamed);
    check(moved.parameters().resource_sgpr == 48 && moved.phase().resource_sgpr == 52);
    check(moved.resource_sgpr() == 32 && moved.sampler_sgpr() == 40);
}

void invalid() {
    for (std::size_t i = 0; i < shader.size(); ++i) reject(std::span(shader).first(i), i);
    std::vector<Word> longer(shader.begin(), shader.end());
    longer.push_back(0);
    reject(longer, shader.size());
    auto bad = [&](unsigned pc, Word value, unsigned where) {
        auto copy = shader;
        copy[pc] = value;
        reject(copy, where);
    };
    bad(0, 0xbfa00001, 0);
    bad(1, 0xbefc036a, 1); // VCC
    bad(2, 0xf4240348, 2); // odd pair
    bad(2, 0xf4240308, 2); // clobbers descriptor still needed by second load
    bad(2, 0xf4240008, 2); // clobbers image
    bad(3, 0, 2); // dynamic offset
    bad(4, 0xf4201a88, 4); // alias first descriptor
    bad(4, 0xf4201ac6, 4); // VCC_HI
    bad(5, 0xfa000574, 4);
    bad(6, 0xbe98047e, 6); // pending scalar output
    bad(6, 0xbe88047e, 6); // clobbers sampler
    bad(6, 0xbeea047e, 6); // clobbers phase
    bad(7, 0xbefe0a1a, 7);
    bad(8, shader[8] ^ 0x100, 8);
    bad(9, 0xbf8c3f70, 9);
    bad(10, shader[10] ^ 0x200, 10);
    bad(11, shader[11] ^ 0x10000, 10); // partial source
    bad(12, shader[8] ^ 0x100, 15); // overwrite partial Y
    bad(13, shader[13] | 0x8000, 13); // unexpected clamp
    bad(14, shader[14] ^ 0x40000, 13); // +1 instead of -1
    bad(15, shader[15] ^ 1, 15);
    bad(16, shader[16] ^ 1, 16);
    bad(17, shader[17] ^ 1, 17);
    bad(19, shader[19] ^ 0x40000, 18); // wrong phase source
    bad(20, shader[20] ^ 0x100, 20); // SGPR in place of U
    bad(21, shader[21] ^ 1, 21);
    bad(22, shader[22] ^ 1, 22); // not inverse tau
    bad(23, shader[23] ^ 1, 23);
    bad(24, shader[24] ^ 0x8000, 24);
    bad(25, shader[25] ^ 0x20000000, 24); // missing negation
    bad(26, shader[26] ^ 1, 26);
    bad(27, shader[27] ^ 1, 27);
    bad(28, shader[28] ^ 1, 28);
    bad(29, shader[29] ^ 0x20000, 29); // implicit MAC accumulator
    bad(30, 0xf0800f08, 30); // not NSA
    bad(31, 0x0040fd09, 30); // wraps image destination
    bad(31, 0x00200409, 30); // overlapping descriptors
    bad(31, 0x00400408, 30); // unmodulated V in place of U
    bad(32, 0x108, 30);
    bad(32, 9, 30); // modulated U in both sample coordinates
    bad(33, 0xbf8c3f71, 33);
    bad(34, shader[34] ^ 1, 34);
    bad(35, shader[35] ^ 0x200, 35);
    bad(36, 0xbefe046a, 36);
    bad(37, 0xf800180f, 37);
    bad(38, 0x00000809, 37);
    bad(39, 0, 39);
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
