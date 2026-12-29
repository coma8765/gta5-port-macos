#pragma once
#include "x87_stack.hpp"
#include <stdexcept>

inline void check_x87_stack() {
    using namespace ps5::cpu::x87;
    using ps5::cpu::x87::State;
    State s;
    uint32_t flags{};
    std::array<uint8_t, 10> mem{};
    auto step = [&](unsigned code, bool write = false) {
        bool store{};
        if (!stack(s, code >> 8, code & 255, mem.data(), flags, store) || store != write)
            throw std::runtime_error("x87 transfer completion");
    };

    // Raw m80 copies neither round nor quiet signaling NaNs. FLD ST(i)
    // reads before decrementing TOP, FSTP writes before incrementing it.
    constexpr Value snan{0x8000000000001234ull, 0x7fff};
    store80(mem.data(), snan);
    step(0xdb28);
    step(0xd9ee);
    step(0xd9c1);
    step(0xd9c9);
    if (s.top() != 5 || s.st() != zero || s.st(1) != snan || s.tags != 0xa7ff)
        throw std::runtime_error("x87 FLD/FXCH TOP or physical tags");
    step(0xddd9);
    if (s.top() != 6 || s.st() != zero || s.st(1) != snan)
        throw std::runtime_error("x87 FSTP ST(1) alias");
    step(0xddd8);
    mem.fill(0);
    step(0xdb38, true);
    if (load80(mem.data()) != snan || s.tags != 0xffff || s.sw)
        throw std::runtime_error("x87 raw m80 round trip");
    mem.fill(0);
    mem[0] = 1;
    s.cw &= ~denormal;
    step(0xd900);
    if (!s.pending() || s.top() != 7 || s.st() != Value{1ull << 63, 0x3f6a})
        throw std::runtime_error("x87 FLD denormal normalization and push");

    // A source one bit above an exact binary32 tie would double-round
    // through host binary64. Test all guest rounding modes directly.
    for (unsigned mode = 0; mode < 4; ++mode) {
        s = {};
        s.cw |= mode << 10;
        s.push({0x8000008000000001ull, 0x3fff});
        step(0xd910, true);
        const bool up = mode == 0 || mode == 2;
        uint32_t raw{};
        std::memcpy(&raw, mem.data(), 4);
        if (raw != 0x3f800000u + up || s.top() != 7 || (s.sw & 0x23f) != (precision | (up ? c1 : 0)))
            throw std::runtime_error("x87 FST rounding");
        s.set(0, {0xe000000000000000ull, 0xc000}); // -3.5
        step(0xdf38, true);
        int64_t n{};
        std::memcpy(&n, mem.data(), 8);
        if (n != (mode < 2 ? -4 : -3) || s.top() != 0)
            throw std::runtime_error("x87 FISTP rounding");
        s.push({0xe000000000000000ull, 0xc000});
        step(0xdd08, true);
        std::memcpy(&n, mem.data(), 8);
        if (n != -3 || (s.sw & c1)) throw std::runtime_error("x87 FISTTP truncation");
    }

    s = {};
    s.push({1ull << 63, 0x403e}); // +2^63, invalid for int64_t
    s.cw &= ~invalid;
    const auto saved = mem;
    step(0xdf38);
    if (!s.pending() || s.top() != 7 || mem != saved)
        throw std::runtime_error("x87 unmasked conversion must suppress store and pop");
    s = {};
    s.push({1ull << 63, 0x407f}); // +2^128, overflow for binary32
    s.cw &= ~overflow;
    step(0xd918);
    if (!s.pending() || s.top() != 7 || mem != saved || (s.sw & 63) != overflow)
        throw std::runtime_error("x87 unmasked overflow");
    s = {};
    s.push({1ull << 63, 0x3f69}); // +2^-150, half the smallest binary32 subnormal
    step(0xd918, true);
    if ((s.sw & 63) != (underflow | precision) || s.top() || mem[0] || mem[1] || mem[2] || mem[3])
        throw std::runtime_error("x87 masked underflow");
    s = {};
    step(0xdb38, true);
    if (s.top() != 1 || (s.sw & 0x241) != 0x41 || load80(mem.data()) != indefinite)
        throw std::runtime_error("x87 empty-stack FSTP");
    s = {};
    for (unsigned i = 0; i < 9; ++i) step(0xd9e8);
    if (s.top() != 7 || (s.sw & 0x241) != 0x241 || s.st() != indefinite)
        throw std::runtime_error("x87 full-stack FLD1");

    for (unsigned condition = 0; condition < 7; ++condition) {
        for (unsigned bits : {0u, 1u, 4u, 64u}) {
            s = {};
            s.push(one);
            s.push(zero);
            flags = bits;
            const bool move[]{bits == 1, bits == 64, bits == 1 || bits == 64, bits == 4,
                              bits != 1, bits != 64, bits != 1 && bits != 64};
            step((condition < 4 ? 0xdac1 : 0xdbc1) + 8 * (condition & 3));
            if (flags != bits || s.st() != (move[condition] ? one : zero) || s.st(1) != one || s.top() != 6)
                throw std::runtime_error("x87 FCMOV condition or stack");
        }
    }

    s = {};
    s.push(one);
    s.push({(1ull << 63) + 1, 0x3fff}); // one binary80 ULP above 1
    flags = 0xad7;
    step(0xdbe9);
    if (flags != 0x202 || s.top() != 6) throw std::runtime_error("x87 ordered FUCOMI");
    s.set(0, indefinite);
    step(0xdfe9);
    if (flags != 0x247 || (s.sw & invalid) || s.top() != 7)
        throw std::runtime_error("x87 quiet unordered FUCOMIP");
    s.push(snan);
    s.cw &= ~invalid;
    flags = 0x202;
    step(0xdfe9);
    if (flags != 0x202 || !s.pending() || s.top() != 6)
        throw std::runtime_error("x87 unmasked invalid FUCOMIP");
}
