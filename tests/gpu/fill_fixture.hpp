#pragma once
#include "gpu/submission.hpp"
#include <cstring>

namespace fill_fixture {
using namespace ps5::gpu;
constexpr Address code = 0x123456780000, a = 0x234567800000, b = a + 0x100000;
using Value = std::array<Word, 4>;
constexpr Value first{0x7fc01234, 0xffffffff, 2, 3}, second{5, 6, 7, 0x80000000};

inline void program(SubmissionCapture& capture, Address entry, bool swap) {
    Resource header{entry + 0x1000, std::vector<uint8_t>(304)};
    auto put = [&](size_t offset, auto value) {
        std::memcpy(header.bytes.data() + offset, &value, sizeof(value));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, entry);
    put(32, header.address + 152);
    put(64, 304u);
    put(68, 240u);
    header.bytes[92] = 2;
    put(152, Value{0x20c, Word(entry >> 8), 0x20d, Word(entry >> 40)});
    // LLVM GFX1010 tests/gpu/fill.s. Optionally exchange X and W sources.
    std::array<Word, 9> words{0xd7460001, 0x04010c08, 0x7e0c0206, 0x7e080204, 0x7e0e0207,
                              0x7e0a0205, 0xe01c2000, 0x80000401, 0xbf810000};
    if (swap) {
        words[3] = 0x7e080207;
        words[4] = 0x7e0e0204;
    }
    Resource shader{entry, std::vector<uint8_t>(240, 0xcd)};
    std::memcpy(shader.bytes.data(), words.data(), sizeof(words));
    capture.resources.push_back(std::move(header));
    capture.resources.push_back(std::move(shader));
}

inline void dispatch(SubmissionCapture& capture, Address entry, Address dst, Word count, Value value) {
    auto& w = capture.commands.words;
    w.insert(w.end(), {
        0xc0037600, 0x207, 64, 1, 1,
        0xc0027600, 0x20c, Word(entry >> 8), Word(entry >> 40),
        0xc0027600, 0x212, 0x402c0041, 0x90,
        0xc0087600, 0x240, Word(dst), Word(dst >> 32) | 0x100000, count, 0x4bfac,
        value[0], value[1], value[2], value[3],
        0xc0031500, count, 1, 1, 0x61});
}

constexpr Address alternate = code + 0x20000;
inline SubmissionCapture start() {
    SubmissionCapture capture{Origin::generated, 2, 1, 0x4000};
    capture.commands = {0x100000000, {0xc0001200, 0, 0xc004105c, 1, 0, 1, 0, 0}};
    program(capture, code, false);
    program(capture, alternate, true);
    return capture;
}

inline void draw(SubmissionCapture& capture) {
    auto& w = capture.commands.words;
    w.insert(w.end(), {0xc0012d00, 6, 2});
}
}
