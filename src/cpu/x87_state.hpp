#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

namespace ps5::cpu::x87 {
// The significand includes the explicit integer bit. Neither m80 nor
// FXSAVE slots share the host's long double layout on Apple silicon.
struct Value {
    uint64_t significand{};
    uint16_t sign_exponent{};
    bool operator==(const Value&) const = default;
};
inline constexpr Value zero{}, one{1ull << 63, 0x3fff}, indefinite{0xc000000000000000ull, 0xffff};
inline constexpr unsigned invalid = 1, denormal = 2, divzero = 4, overflow = 8, underflow = 16, precision = 32;
inline constexpr unsigned c0 = 0x100, c1 = 0x200, c2 = 0x400, c3 = 0x4000;

// Guest fields may be unaligned. The guest and ARM64
// host are little-endian. Do not overlay the host's register structures.
template<class T>
inline T read_field(const uint8_t* p) {
    T value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}
template<class T>
inline void write_field(uint8_t* p, T value) {
    std::memcpy(p, &value, sizeof(value));
}

inline Value load80(const uint8_t* p) {
    Value v;
    std::memcpy(&v.significand, p, 8);
    std::memcpy(&v.sign_exponent, p + 8, 2);
    return v;
}
inline void store80(uint8_t* p, Value v) {
    std::memcpy(p, &v.significand, 8);
    std::memcpy(p + 8, &v.sign_exponent, 2);
}
inline bool is_zero(Value v) { return !(v.sign_exponent & 0x7fff) && !v.significand; }
inline bool is_denormal(Value v) { return !(v.sign_exponent & 0x7fff) && v.significand; }
inline bool unsupported(Value v) { return (v.sign_exponent & 0x7fff) && !(v.significand >> 63); }
inline bool is_inf(Value v) { return (v.sign_exponent & 0x7fff) == 0x7fff && v.significand == (1ull << 63); }
inline bool is_nan(Value v) { return (v.sign_exponent & 0x7fff) == 0x7fff && v.significand > (1ull << 63); }
inline bool is_snan(Value v) { return is_nan(v) && !(v.significand & (1ull << 62)); }
inline Value quiet(Value v) { v.significand |= 1ull << 62; return v; }
inline Value neg(Value v) { v.sign_exponent ^= 0x8000; return v; }
inline unsigned tag(Value v) {
    if (is_zero(v)) return 1;
    return is_denormal(v) || unsupported(v) || (v.sign_exponent & 0x7fff) == 0x7fff ? 2 : 0;
}

struct State {
    // Tags use physical indices. ST(i) and FXSAVE slots are rotated by TOP.
    std::array<Value, 8> regs{};
    uint16_t cw{0x37f}, sw{}, tags{0xffff}, fop{};
    uint64_t ip{}, dp{};
    uint16_t cs{}, ds{};
    bool operator==(const State&) const = default;
    unsigned top() const { return (sw >> 11) & 7; }
    unsigned index(unsigned i) const { return (top() + i) & 7; }
    const Value& st(unsigned i = 0) const { return regs[index(i)]; }
    Value& st(unsigned i = 0) { return regs[index(i)]; }
    bool empty(unsigned i = 0) const { return ((tags >> (2 * index(i))) & 3) == 3; }
    void set(unsigned i, Value v) {
        const unsigned shift = 2 * index(i);
        regs[index(i)] = v;
        tags = (tags & ~(3u << shift)) | (tag(v) << shift);
    }
    bool pending() const { return sw & ~cw & 63; }
    bool raise(unsigned flags) {
        sw |= flags;
        if (!(flags & ~cw & 63)) return false;
        sw |= 0x8080;
        return true;
    }
    bool stack_fault(bool full) {
        sw = (sw & ~c1) | 0x40 | (full ? c1 : 0);
        return raise(invalid);
    }
    bool push(Value v) {
        if (!empty(7)) {
            if (stack_fault(true)) return false;
            v = indefinite;
        }
        sw = (sw & ~0x3800u) | (index(7) << 11);
        set(0, v);
        return true;
    }
    void pop() {
        tags |= 3u << (2 * top());
        sw = (sw & ~0x3800u) | (index(1) << 11);
    }
};

// Widen without a host floating-point conversion, preserving signaling NaNs.
inline Value from_int(int64_t x) {
    if (!x) return zero;
    const auto mag = x < 0 ? 0 - uint64_t(x) : uint64_t(x);
    const auto shift = std::countl_zero(mag);
    return {mag << shift, uint16_t((x < 0 ? 0x8000 : 0) | (0x3fff + 63 - shift))};
}
template<unsigned Fraction, unsigned Bias>
inline Value widen(uint64_t bits) {
    constexpr unsigned max_exp = Bias * 2 + 1;
    const auto e = unsigned(bits >> Fraction) & max_exp;
    const auto sign = uint16_t((bits >> Fraction) > max_exp ? 0x8000 : 0);
    const auto fraction = (bits & ((1ull << Fraction) - 1)) << (63 - Fraction);
    if (!e) {
        if (!fraction) return {0, sign};
        const auto shift = std::countl_zero(fraction);
        return {fraction << shift, uint16_t(sign | (0x4000 - Bias - shift))};
    }
    return {fraction | (1ull << 63), uint16_t(sign | (e == max_exp ? 0x7fff : 0x3fff + e - Bias))};
}
inline Value from_f32(uint32_t bits) { return widen<23, 127>(bits); }
inline Value from_f64(uint64_t bits) { return widen<52, 1023>(bits); }
inline int compare(Value a, Value b) {
    if (is_zero(a) && is_zero(b)) return 0;
    if ((a.sign_exponent ^ b.sign_exponent) & 0x8000) return a.sign_exponent & 0x8000 ? -1 : 1;
    // Pseudo-denormals have the same magnitude as exponent 1.
    const auto ae = (a.sign_exponent & 0x7fff) ? a.sign_exponent & 0x7fff : 1;
    const auto be = (b.sign_exponent & 0x7fff) ? b.sign_exponent & 0x7fff : 1;
    const int order = ae == be ? (a.significand > b.significand) - (a.significand < b.significand) : ae > be ? 1 : -1;
    return a.sign_exponent & 0x8000 ? -order : order;
}
}
