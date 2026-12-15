#pragma once
#include "observed_fixture.hpp"
#include <algorithm>
#include <stdexcept>

namespace ordered_fixture {
using namespace ps5::gpu;
constexpr Address a = 0x200000000, b = a + 0x100000;

inline void barrier(WordBuffer& buffer) {
    auto& words = buffer.words;
    const Address at = buffer.address + words.size() * sizeof(Word);
    const Address label = (at + 16 + 11) & ~Address{7};
    const Word lo = Word(label), hi = Word(label >> 32);
    words.insert(words.end(), {
        0xc0004600, 0x410, 0xc0004600, 46, 0xc0081000, 0,0,0,0,0,0,0,0,0,
        0xc0033700, 0x100200, lo, hi, 0,
        0xc0064900, 0x52d, 0x20010000, lo, hi, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi, lo,
        0xc0053c00, 0x13, lo, hi, 1, 0xffffffff, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x80000000, ((lo & 255) + 287) / 256, 0,
        Word(label >> 8), Word(label >> 40), 0x19, 0x9000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320});
}

struct Frame {
    SubmissionCapture capture = observed_fixture();
    size_t first{}, dispatch{}, middle{}, last{};

    explicit Frame(Word initial = 0xff0000ff, Word overwrite = 0xffff0000,
                   bool release = true, bool acquire = true, bool unrelated = false) {
        // A -> B, clear A, B -> left half of A, A -> B. The terminal
        // texture carries data produced on both sides of the overwrite.
        auto set = [&](Address table, Word reg, Word value) {
            auto it = std::ranges::find(capture.resources, table, &Resource::address);
            if (it == capture.resources.end()) throw std::runtime_error("missing table");
            for (size_t i = 0; i + 8 <= it->bytes.size(); i += 8) {
                Word key;
                std::memcpy(&key, it->bytes.data()+i, 4);
                if (key == reg) {
                    std::memcpy(it->bytes.data()+i+4, &value, 4);
                    return;
                }
            }
            throw std::runtime_error("missing generated register");
        };
        set(0x34000, 0x318, Word(a >> 8));
        set(0x34000, 0x95, (180 << 16) | 160);
        set(0x36000, 0xc, Word(a >> 8));
        set(0x37000, 0x318, Word(b >> 8));

        auto& words = capture.commands.words;
        const auto original = words;
        constexpr size_t prefix = 8, run = 28;
        if (words.at(prefix+19) != 0xff0000ff || words.at(prefix+23) != 0xc0031500)
            throw std::runtime_error("bad fill fixture");
        words.resize(prefix + 2*run);
        std::fill_n(words.begin()+prefix+19, 4, initial);
        auto cursor = original.cbegin() + prefix + 4*run;
        auto draw = [&](bool sync) {
            if (sync) barrier(capture.commands);
            const auto start = std::find(cursor, original.end(), 0xc0036300u);
            if (original.end()-start < 18 || start[15] != 0xc0012d00)
                throw std::runtime_error("bad draw fixture");
            cursor = start+18;
            words.insert(words.end(), start, cursor);
            return words.size()-3;
        };
        first = draw(true);
        if (unrelated) {
            // The original third destination is disjoint from A and B.
            words.insert(words.end(), original.begin()+prefix+2*run, original.begin()+prefix+3*run);
        }
        if (release) barrier(capture.commands);
        dispatch = words.size()+23;
        words.insert(words.end(), original.begin()+prefix, original.begin()+prefix+run);
        std::fill_n(words.begin()+dispatch-4, 4, overwrite);
        middle = draw(acquire);
        last = draw(true);
    }
};
}
