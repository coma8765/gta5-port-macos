#pragma once
#include "x87_math.hpp"
#include <stdexcept>

// The two dispatchers share the arithmetic core. Keep explicit expectations
// for precision and exceptions instead of using that core as its own oracle.
inline void check_x87_math() {
    using namespace ps5::cpu::x87;
    constexpr uint64_t bit = 1ull << 63;
    auto trial = [](unsigned code, Value x, Value y, unsigned cw = 0x37f) {
        State s;
        s.cw = cw;
        s.push(y);
        s.push(x);
        if (!arithmetic(s, code >> 8, code & 255, nullptr))
            throw std::runtime_error("x87 arithmetic decode");
        return s;
    };
    // Distinguish both subtraction orders before popping, including the
    // low bit of an extended value which would vanish in binary64.
    const Value extra{bit + 1, 0x3fff}, ulp{bit, 0x3fc0};
    auto s = trial(0xdee1, extra, one);
    if (s.top() != 7 || s.st() != ulp || s.tags != 0x3fff ||
        trial(0xdee9, extra, one).st() != neg(ulp))
        throw std::runtime_error("x87 subtract order or pop");
    s = trial(0xdef1, one, from_int(3));
    if (s.top() != 7 || s.st() != Value{0xaaaaaaaaaaaaaaabull, 0x3ffd} ||
        (s.sw & 0x23f) != (precision | c1))
        throw std::runtime_error("x87 rounded divide and pop");
    // Just above a tie. Dropping the remainder rounds one unit too low.
    s = trial(0xd8f1, from_int(3), extra);
    if (s.st() != Value{0xbfffffffffffffffull, 0x4000} || !(s.sw & c1))
        throw std::runtime_error("x87 division sticky bit");
    if (trial(0xd9fa, from_int(2), zero).st() != Value{0xb504f333f9de6484ull, 0x3fff})
        throw std::runtime_error("x87 extended square root");

    for (unsigned rc = 0; rc < 4; ++rc) {
        const auto cw = 0x37fu | (rc << 10);
        s = trial(0xd9fc, {0xe000000000000000ull, 0xc000}, zero, cw); // -3.5
        if (s.st() != from_int(rc < 2 ? -4 : -3) || !(s.sw & precision) || bool(s.sw & c1) != (rc < 2))
            throw std::runtime_error("x87 FRNDINT direction");
        for (auto [pc, cut] : {std::pair{0u, 40u}, std::pair{2u, 11u}, std::pair{3u, 0u}}) {
            // 1 + half a unit in the selected precision. A tie stays even.
            s = trial(0xd8c1, one, {bit, uint16_t(0x3fff + cut - 64)}, (cw & ~0x300u) | (pc << 8));
            const auto up = rc == 2;
            if (s.st() != Value{bit + (uint64_t(up) << cut), 0x3fff} ||
                (s.sw & 0x23f) != (precision | (up ? c1 : 0)))
                throw std::runtime_error("x87 precision control");
        }
    }

    s = trial(0xd9f4, from_int(-12), zero);
    if (s.top() != 5 || s.st() != Value{0xc000000000000000ull, 0xbfff} || s.st(1) != from_int(3) ||
        !arithmetic(s, 0xd9, 0xfd, nullptr) || s.st() != from_int(-12))
        throw std::runtime_error("x87 FXTRACT and FSCALE round trip");
    s = trial(0xd9f5, from_int(7), from_int(2));
    if (s.st() != neg(one) || (s.sw & (c0 | c1 | c2 | c3)) != c0)
        throw std::runtime_error("x87 nearest-even remainder quotient");
    s = trial(0xd9f5, {bit, 0x405e}, from_int(3)); // 2^95
    if (!(s.sw & c2) || !arithmetic(s, 0xd9, 0xf5, nullptr) || (s.sw & c2) || s.st() != neg(one))
        throw std::runtime_error("x87 partial remainder");

    s = trial(0xd8c9, {bit, 0x7ffe}, from_int(2));
    if (!is_inf(s.st()) || (s.sw & 63) != (overflow | precision))
        throw std::runtime_error("x87 masked overflow");
    s = trial(0xd8c9, {bit, 0x7ffe}, from_int(2), 0x37f & ~overflow);
    if (!s.pending() || s.st() != Value{bit, 0x1fff} || (s.sw & 63) != overflow)
        throw std::runtime_error("x87 wrapped positive exponent");
    s = trial(0xd8f1, {1, 0}, from_int(2));
    if (s.st() != zero || (s.sw & 63) != (denormal | underflow | precision))
        throw std::runtime_error("x87 tiny inexact result");
    // The same value rounds to minimum normal both ways. At full precision
    // it was still tiny before rounding to the subnormal grid.
    for (unsigned cw : {0x37fu, 0x27fu}) {
        s = trial(0xd8c9, {bit, 1}, {~0ull, 0x3ffe}, cw);
        if (s.st() != Value{bit, 1} || (s.sw & 63) != (precision | (cw == 0x37f ? underflow : 0)))
            throw std::runtime_error("x87 tininess at minimum normal");
    }
    s = trial(0xdef1, one, zero, 0x37f & ~divzero);
    if (!s.pending() || s.top() != 6 || s.st() != one || s.st(1) != zero || (s.sw & 63) != divzero)
        throw std::runtime_error("x87 unmasked division must suppress pop");
    s = trial(0xd9fa, neg(one), zero);
    if (s.st() != indefinite || (s.sw & 63) != invalid)
        throw std::runtime_error("x87 invalid square root");
    s = {};
    s.push(one);
    if (!arithmetic(s, 0xde, 0xc1, nullptr) || s.top() || s.st() != indefinite || (s.sw & 0x27f) != 0x41)
        throw std::runtime_error("x87 masked arithmetic stack underflow");
}
