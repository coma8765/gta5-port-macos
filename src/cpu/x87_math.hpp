#pragma once
#include "x87_state.hpp"
#include <utility>

namespace ps5::cpu::x87::math {
using Wide = __uint128_t;
constexpr uint64_t leading = uint64_t{1} << 63;
constexpr int bias = 16383;

// Normalize each finite nonzero operand, including subnormals. A signed
// exponent avoids intermediate range loss at both ends of the x87 format.
struct Finite {
    uint64_t significand;
    int exponent;
    bool negative;

    explicit Finite(Value v) : significand(v.significand), exponent(v.sign_exponent & 0x7fff), negative(v.sign_exponent >> 15) {
        const int shift = std::countl_zero(significand);
        significand <<= shift;
        exponent = (exponent ? exponent : 1) - bias - shift;
    }
};

inline Value make(bool negative, unsigned exponent, uint64_t significand = leading) {
    return {significand, uint16_t((negative ? 0x8000 : 0) | exponent)};
}

// Bits shifted past the low end still affect directed rounding and ties.
inline Wide align(Wide x, unsigned shift) {
    if (!shift) return x;
    if (shift >= 128) return x != 0;
    return (x >> shift) | ((x << (128 - shift)) != 0);
}

inline bool increment(unsigned rc, bool negative, bool odd, uint64_t tail) {
    if (!rc) return tail > leading || (tail == leading && odd);
    return tail && rc == (negative ? 1u : 2u);
}

inline unsigned discard(const State& s) {
    const auto pc = (s.cw >> 8) & 3;
    return !pc ? 40 : pc == 2 ? 11 : 0;
}

// mag has weight 2^(exponent-127) per unit. Normalize before rounding once
// to 24, 53 or 64 significant bits. Register destinations receive a wrapped
// exponent on unmasked overflow/underflow (Intel SDM vol. 1, section 8.5).
inline Value pack(State& s, bool negative, int exponent, Wide mag, unsigned cut = 0) {
    if (!mag) return make(negative, 0, 0);
    const auto hi = uint64_t(mag >> 64);
    const auto shift = hi ? std::countl_zero(hi) : 64 + std::countl_zero(uint64_t(mag));
    mag <<= shift;
    exponent -= shift;
    const auto rc = (s.cw >> 10) & 3;
    const bool tiny = exponent < 1 - bias;
    if (tiny) {
        // Detect tininess at the requested precision with an unbounded
        // exponent. A carry here is already normal before gradual underflow.
        if (exponent == -bias) {
            const auto bits = align(mag, cut);
            if (uint64_t(bits >> 64) == UINT64_MAX >> cut && increment(rc, negative, true, uint64_t(bits))) {
                s.sw |= c1;
                s.raise(precision);
                return make(negative, 1);
            }
        }
        if (s.cw & underflow) {
            mag = align(mag, 1 - bias - exponent);
            exponent = 1 - bias;
        } else {
            s.raise(underflow);
            while (exponent < 1 - bias) exponent += 24576;
        }
    }
    mag = align(mag, cut);
    const auto tail = uint64_t(mag);
    auto significand = uint64_t(mag >> 64) << cut;
    if (increment(rc, negative, (significand >> cut) & 1, tail)) {
        s.sw |= c1;
        significand += uint64_t{1} << cut;
        if (!significand) {
            significand = leading;
            ++exponent;
        }
    }
    if (exponent > bias) {
        if (s.cw & overflow) {
            s.raise(overflow | precision);
            if (rc == 3 || rc == (negative ? 2 : 1))
                return make(negative, 0x7ffe, UINT64_MAX << cut);
            s.sw |= c1;
            return make(negative, 0x7fff);
        }
        s.raise(overflow);
        while (exponent > bias) exponent -= 24576;
    }
    if (tail) s.raise(precision | (tiny ? underflow : 0));
    return make(negative, significand < leading ? 0 : exponent + bias, significand);
}

inline Value add(State& s, Value x, Value y) {
    if (is_zero(x) && is_zero(y)) {
        if (x.sign_exponent == y.sign_exponent) return x;
        return make(((s.cw >> 10) & 3) == 1, 0, 0);
    }
    if (is_zero(x)) std::swap(x, y);
    Finite a(x);
    if (is_zero(y)) return pack(s, a.negative, a.exponent, Wide(a.significand) << 64, discard(s));
    Finite b(y);
    if (a.exponent < b.exponent || (a.exponent == b.exponent && a.significand < b.significand)) std::swap(a, b);
    // Leave one carry bit and enough low bits for exact cancellation.
    const Wide large = Wide(a.significand) << 63;
    const Wide small = align(Wide(b.significand) << 63, a.exponent - b.exponent);
    const Wide mag = a.negative == b.negative ? large + small : large - small;
    const bool sign = mag ? a.negative : ((s.cw >> 10) & 3) == 1;
    return pack(s, sign, a.exponent + 1, mag, discard(s));
}

inline Value product(State& s, Value x, Value y, bool divide) {
    const bool sign = (x.sign_exponent ^ y.sign_exponent) >> 15;
    if (is_inf(x) || (divide ? is_zero(y) : is_inf(y))) return make(sign, 0x7fff);
    if (is_zero(x) || (divide ? is_inf(y) : is_zero(y))) return make(sign, 0, 0);
    const Finite a(x), b(y);
    if (!divide)
        return pack(s, sign, a.exponent + b.exponent + 1, Wide(a.significand) * b.significand, discard(s));
    const int extra = a.significand < b.significand;
    const Wide num = Wide(a.significand) << (63 + extra);
    const Wide quotient = num / b.significand;
    const Wide twice = (num % b.significand) * 2;
    const uint64_t tail = (twice >= b.significand ? leading : 0) | (twice && twice != b.significand);
    return pack(s, sign, a.exponent - b.exponent - extra, (quotient << 64) | tail, discard(s));
}

inline Value square_root(State& s, Value x) {
    if (is_zero(x) || is_inf(x)) return x;
    const Finite a(x);
    const Wide radicand = Wide(a.significand) << (63 + (a.exponent & 1));
    uint64_t root = 0;
    for (uint64_t bit = leading; bit; bit >>= 1) {
        const auto trial = root | bit;
        if (Wide(trial) * trial <= radicand) root = trial;
    }
    // The midpoint squared is root^2 + root + 1/4. An integer radicand
    // cannot be an exact tie at extended precision.
    const auto rem = radicand - Wide(root) * root;
    const uint64_t tail = (rem > root ? leading : 0) | (rem != 0);
    return pack(s, false, a.exponent >> 1, (Wide(root) << 64) | tail, discard(s));
}

inline Value integral(State& s, Value x) {
    if (is_zero(x) || is_inf(x)) return x;
    const Finite a(x);
    if (a.exponent >= 63) return x;
    const auto value = align(Wide(a.significand) << 64, 63 - a.exponent);
    auto whole = uint64_t(value >> 64);
    if (uint64_t(value)) s.raise(precision);
    if (increment((s.cw >> 10) & 3, a.negative, whole & 1, uint64_t(value))) {
        s.sw |= c1;
        ++whole;
    }
    return pack(s, a.negative, 63, Wide(whole) << 64);
}

inline Value scale(State& s, Value x, Value y) {
    if (is_inf(y)) return y.sign_exponent >> 15 ? make(x.sign_exponent >> 15, 0, 0) : make(x.sign_exponent >> 15, 0x7fff);
    if (is_zero(x) || is_inf(x) || is_zero(y)) return x;
    const Finite a(x), b(y);
    // Truncate ST(1) regardless of RC. Larger shifts are already beyond
    // the distance between the smallest subnormal and the largest finite.
    const int n = b.exponent < 0 ? 0 : b.exponent >= 16 ? 65536 : int(b.significand >> (63 - b.exponent));
    return pack(s, a.negative, a.exponent + (b.negative ? -n : n), Wide(a.significand) << 64);
}

inline Value remainder(State& s, Value x, Value y) {
    s.sw &= ~(c0 | c1 | c2 | c3);
    if (is_inf(y) || is_zero(x)) return x;
    const Finite a(x), b(y);
    const int diff = a.exponent - b.exponent;
    if (diff < -1) return x;
    // FPREM1 reduces by 32..63 bits per partial step. The last step
    // rounds the quotient to nearest-even irrespective of RC and PC.
    const int n = diff >= 64 ? 32 + (diff & 31) : diff < 0 ? 0 : diff;
    const Wide num = Wide(a.significand) << n;
    const Wide den = Wide(b.significand) << (diff < 0);
    Wide residual = num % den;
    bool sign = a.negative;
    if (diff >= 64) {
        s.sw |= c2;
    } else {
        auto q = num / den;
        if (2 * residual > den || (2 * residual == den && (q & 1))) {
            ++q;
            residual = den - residual;
            sign = !sign;
        }
        s.sw |= (q & 4 ? c0 : 0) | (q & 2 ? c3 : 0) | (q & 1 ? c1 : 0);
    }
    return pack(s, sign, a.exponent - n, residual << 64);
}

// Prefer a quiet NaN to a signaling one. Within a class, use the larger
// significand and resolve identical payloads in favor of the positive sign.
inline Value nan_result(Value a, Value b) {
    if (!is_nan(b)) return quiet(a);
    if (!is_nan(a)) return quiet(b);
    if (a.significand != b.significand) return quiet(a.significand > b.significand ? a : b);
    return quiet(a.sign_exponent < b.sign_exponent ? a : b);
}

inline Value memory_operand(uint8_t opcode, const uint8_t* p, bool& tiny) {
    if (opcode == 0xde) return from_int(read_field<int16_t>(p));
    if (opcode == 0xda) return from_int(read_field<int32_t>(p));
    if (opcode == 0xd8) {
        const auto raw = read_field<uint32_t>(p);
        tiny = (raw << 1) && (raw << 1) < 0x01000000u;
        return from_f32(raw);
    }
    const auto raw = read_field<uint64_t>(p);
    tiny = (raw << 1) && (raw << 1) < (1ull << 53);
    return from_f64(raw);
}
} // namespace ps5::cpu::x87::math

namespace ps5::cpu::x87 {
// Memory operands have already been read at the architectural width. The
// D8, DC and DE register groups share source order for each ModRM selector.
// DC/DE change the destination, and DE pops after writing that destination.
inline bool arithmetic(State& s, uint8_t opcode, uint8_t modrm, const uint8_t* mem) {
    const bool reg = modrm >= 0xc0;
    const bool special = opcode == 0xd9;
    const unsigned op = special ? modrm : (modrm >> 3) & 7;
    if (special) {
        if (op != 0xe0 && op != 0xe1 && op != 0xf4 && op != 0xf5 &&
            op != 0xfa && op != 0xfc && op != 0xfd) return false;
    } else if (op == 2 || op == 3 || (!reg && !mem) ||
               !(opcode == 0xd8 || opcode == 0xdc || (opcode == 0xde && (reg || op == 0)) ||
                 (opcode == 0xda && !reg && op == 4))) return false;

    const unsigned i = special ? unsigned(op == 0xfd || op == 0xf5) : modrm & 7;
    const unsigned dest = reg && !special && opcode != 0xd8 ? i : 0;
    const bool extract = op == 0xf4;
    auto commit = [&](Value result) {
        s.set(dest, result);
        if (reg && opcode == 0xde) s.pop();
        if (extract) s.push(result);
        return true;
    };
    s.sw &= ~c1;
    const bool full = extract && !s.empty(7);
    if (full || s.empty() || (reg && s.empty(i)))
        return s.stack_fault(full) || commit(indefinite);
    Value x = s.st();
    if (op == 0xe0) return commit(neg(x));
    if (op == 0xe1) return commit({x.significand, uint16_t(x.sign_exponent & 0x7fff)});

    bool tiny = false;
    Value y = !reg ? math::memory_operand(opcode, mem, tiny) : special && !i ? zero : s.st(i);
    if (unsupported(x) || unsupported(y)) return s.raise(invalid) || commit(indefinite);
    if (is_nan(x) || is_nan(y)) {
        if ((is_snan(x) || is_snan(y)) && s.raise(invalid)) return true;
        return commit(math::nan_result(x, y));
    }
    if (op == 5 || op == 7) std::swap(x, y);
    if (op == 4 || op == 5) y = neg(y);
    if (((op == 0 || op == 4 || op == 5) && is_inf(x) && is_inf(y) && x.sign_exponent != y.sign_exponent) ||
        (op == 1 && ((is_inf(x) && is_zero(y)) || (is_zero(x) && is_inf(y)))) ||
        ((op == 6 || op == 7) && ((is_inf(x) && is_inf(y)) || (is_zero(x) && is_zero(y)))) ||
        (op == 0xfa && (x.sign_exponent >> 15) && !is_zero(x)) ||
        (op == 0xf5 && (is_inf(x) || is_zero(y))) ||
        (op == 0xfd && is_inf(y) && (y.sign_exponent >> 15 ? is_inf(x) : is_zero(x))))
        return s.raise(invalid) || commit(indefinite);

    // Unmasked operand exceptions suppress the result and any pop. Result
    // exceptions instead deliver a rounded register value and remain pending.
    if (((op == 6 || op == 7) && is_zero(y) && !is_inf(x)) || (extract && is_zero(x))) {
        if (s.raise(divzero)) return true;
    } else if ((tiny || is_denormal(x) || is_denormal(y)) && s.raise(denormal)) return true;
    switch (op) {
    case 0: case 4: case 5:
        return commit(is_inf(x) ? x : is_inf(y) ? y : math::add(s, x, y));
    case 1: case 6: case 7:
        return commit(math::product(s, x, y, op != 1));
    case 0xf4: {
        Value exponent;
        if (is_zero(x) || is_inf(x)) exponent = math::make(is_zero(x), 0x7fff);
        else {
            const math::Finite a(x);
            exponent = from_int(a.exponent);
            x = math::make(a.negative, math::bias, a.significand);
        }
        s.set(0, exponent);
        s.push(x);
        return true;
    }
    case 0xf5: return commit(math::remainder(s, x, y));
    case 0xfa: return commit(math::square_root(s, x));
    case 0xfc: return commit(math::integral(s, x));
    default: return commit(math::scale(s, x, y));
    }
}
}
