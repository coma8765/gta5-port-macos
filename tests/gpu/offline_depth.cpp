#include "offline_depth.hpp"

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
struct Fixture {
    SubmissionCapture capture{Origin::generated, 1, 1, 0x5000};
    std::vector<Word> words{0xc0031068, 3, 0, 0, 0, 0xc0001000, 0, 0xc0004600, 0x2c};
    void table(Word op, std::vector<Word> pairs) {
        const auto a = Word(0x10000 + capture.resources.size() * 0x1000);
        Resource r{a, std::vector<uint8_t>(pairs.size()*4)};
        std::memcpy(r.bytes.data(), pairs.data(), r.bytes.size());
        capture.resources.push_back(std::move(r));
        words.insert(words.end(), {op, a, 0, 0x80000000, Word(pairs.size()/2)});
    }
    Fixture() {
        table(0xc0039f00, {0,0x60, 0x200,0, 0x202,0, 2,0, 0x10,0x183, 0x11,0x181,
                           0x12,0x4000, 0x14,0x4000, 0x13,0x6000, 0x15,0x6000,
                           0x1a,1, 0x1b,1, 0x1c,1, 0x1d,1});
        table(0xc0036300, {0xc8,0x300, 0xc9,0});
        table(0xc0036400, {0x242,17});
        words.insert(words.end(), {0xc0002f00, 1, 0xc0012d00, 3, 2, 0xc0011068, 2, 0,
                                   0xc0011000, 0, 0});
    }
};
void reject(auto change, bool clean = true) {
    Fixture f;
    change(f);
    try { offline_depth(f.capture, f.words, clean); }
    catch (const Error&) { return; }
    throw std::runtime_error("accepted unproven depth state");
}
}
int main() try {
    Fixture f;
    if (!offline_depth(f.capture, f.words, true).empty()) return 1;
    reject([](auto&) {}, false);
    reject([](auto& f) { f.words[1] = 1; });
    reject([](auto& f) { f.words[6] = 7; });
    reject([](auto& f) { f.words[8] = 0x2e; });
    reject([](auto& f) { f.capture.resources.pop_back(); });
    reject([](auto& f) { f.capture.resources[0].bytes[4] |= 1; }); // clear
    reject([](auto& f) { f.capture.resources[0].bytes[12] |= 2; }); // Z enabled
    reject([](auto& f) { f.capture.resources[0].bytes[20] |= 0x20; }); // CB metadata
    reject([](auto& f) { f.capture.resources[0].bytes[36] |= 4; }); // multisample
    reject([](auto& f) { f.capture.resources[0].bytes[61] ^= 1; }); // distinct Z write base
    reject([](auto& f) { f.capture.resources[1].bytes[0] = 8; }); // PS write
    reject([](auto& f) { f.words[25] = 2; });
    reject([](auto& f) { f.words[28] = 0x22; });
    reject([](auto& f) { f.words[30] = 3; });
    reject([](auto& f) { f.words[31] = 1; });
    reject([](auto& f) { f.words.resize(29); });
    reject([](auto& f) { f.words.insert(f.words.end(), {0xc0004600, 0x2c}); });
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
