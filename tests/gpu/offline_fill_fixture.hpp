#pragma once
#include "gpu/submission.hpp"
#include <cstring>

namespace ps5::gpu::fill_fixture {
constexpr Address program = 0x3300000000, target = 0x2100080000, source = 0x1000060000;

inline SubmissionCapture fixture(bool image) {
    SubmissionCapture c{Origin::generated, 1, 3, 0x3000, {}, {}, {}, {}};
    c.commands = {0x1000, {
        0xc0037600, 0x207, image ? 8u : 64u, image ? 8u : 1u, 1,
        0xc0027600, 0x20c, Word(program >> 8), Word(program >> 40),
        0xc0027600, 0x212, image ? 0x402c0080u : 0x402c0040u, image ? 0xb98u : 0x90u}};
    auto& commands = c.commands.words;
    if (image) commands.insert(commands.end(), {
        0xc00c7600, 0x240, Word(target >> 8), 5u << 20, 0, 0xd1800204, 0, 0x700000, 0, 0});
    else commands.insert(commands.end(), {
        0xc0087600, 0x240, Word(target), (4u << 16) | Word(target >> 32), 192, 0x14204});
    commands.insert(commands.end(), {
        Word(source), (16u << 16) | Word(source >> 32), 1, 0x4dfac,
        0xc0031500, image ? 1u : 3u, 1, 1, 0x41});

    Resource header{0x8000, std::vector<uint8_t>(320)};
    auto put = [&](size_t pos, auto x) { std::memcpy(header.bytes.data()+pos, &x, sizeof(x)); };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, program);
    put(32, header.address + 152);
    put(64, 320u);
    put(68, 160u);
    header.bytes[92] = 2;
    put(152, std::array<Word,4>{0x20c, Word(program >> 8), 0x20d, Word(program >> 40)});

    // Generated GFX1030 programs use s20 as the scalar destination.
    // Issue the load first and change VGPR allocation in both kernels.
    std::vector<Word> ops{image ? 0xf4200504u : 0xf4200502u, 0xfa000000};
    if (image) ops.insert(ops.end(), {
        0xd7460002, 0x0405060d, 0xd7460001, 0x0401060c,
        0x7e06020e, 0xbf8cc07f, 0x7e000214, 0xf0200128, 0x00000001});
    else ops.insert(ops.end(), {
        0xd7460003, 0x04010c08, 0xbf8cc07f, 0x7e040214, 0xe0102000, 0x80000203});
    ops.push_back(0xbf810000);
    Resource code{program, std::vector<uint8_t>(160, 0xcc)};
    std::memcpy(code.bytes.data(), ops.data(), ops.size()*4);
    Resource input{source, {0x42, 0, 0, 0}};
    if (!image) input.bytes = {0x49, 0xa7, 0xbc, 0x03};
    c.resources = {header, code, input, {target, std::vector<uint8_t>(image ? 65536 : 768, 0x5a)}};
    return c;
}

}
