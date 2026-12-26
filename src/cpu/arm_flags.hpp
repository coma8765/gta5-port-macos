#pragma once
#include "guest_integer.hpp"

namespace ps5::cpu::integer {
// Only the six arithmetic flags change in native blocks. Keep NZCV in
// host positions (C means x86 carry or borrow), AF at bit 4 and the
// uncounted parity byte at bits 8..15. Other bits stay with the dispatcher.
struct ArmFlags {
    static constexpr uint32_t mask = 0x8d5;
    static constexpr uint32_t n = 1u << 31, z = 1u << 30, c = 1u << 29, v = 1u << 28;
    uint32_t word;

    // Partial updates and unusual operations use the ordinary x86 layout.
    [[gnu::always_inline]] ArmFlags(uint32_t f) : word(((f & 0xc0) << 24) | ((f & 1) << 29) |
        ((f & 0x800) << 17) | (f & 16) | ((~f & 4) << 6)) {}
    [[gnu::always_inline]] bool parity() const { return std::popcount(uint8_t(word >> 8)) % 2 == 0; }
    // An old graph or region with a uint32_t local must fail to compile
    // rather than silently decoding flags on every entry. Regenerate it.
    [[gnu::always_inline]] explicit operator uint32_t() const {
        return ((word >> 24) & 0xc0) | ((word >> 29) & 1) |
               ((word >> 17) & 0x800) | (word & 16) | (parity() ? 4u : 0u);
    }
    [[gnu::always_inline]] uint32_t operator&(uint32_t bits) const { return uint32_t(*this) & bits; }
    [[gnu::always_inline]] void operator|=(uint32_t bits) { *this = uint32_t(*this) | bits; }
};

inline uint64_t logic(ArmFlags& flags, uint64_t value, unsigned bits) {
    value &= mask(bits);
    flags.word = (uint32_t(uint8_t(value)) << 8) | (value ? 0 : ArmFlags::z) |
                 (uint32_t(value >> (bits - 1)) << 31);
    return value;
}

inline uint64_t add(ArmFlags& flags, uint64_t a, uint64_t b, unsigned bits,
                    bool sub = false, bool keepCarry = false) {
#if defined(__aarch64__)
    if (bits == 32 || bits == 64) {
        const auto result = (sub ? a - b : a + b) & mask(bits);
        uint32_t status;
        // Snapshot the flags from this exact operation. ARM subtraction
        // sets C for no borrow. The result is separate so overwritten status can disappear.
        if (bits == 64) {
            if (sub) asm("subs xzr, %1, %2\n\tmrs %x0, nzcv" : "=r"(status) : "r"(a), "r"(b) : "cc");
            else asm("adds xzr, %1, %2\n\tmrs %x0, nzcv" : "=r"(status) : "r"(a), "r"(b) : "cc");
        } else {
            if (sub) asm("subs wzr, %w1, %w2\n\tmrs %x0, nzcv" : "=r"(status) : "r"(a), "r"(b) : "cc");
            else asm("adds wzr, %w1, %w2\n\tmrs %x0, nzcv" : "=r"(status) : "r"(a), "r"(b) : "cc");
        }
        if (keepCarry) status = (status & ~ArmFlags::c) | (flags.word & ArmFlags::c);
        else if (sub) status ^= ArmFlags::c;
        flags.word = status | ((a ^ b ^ result) & 16) | (uint32_t(uint8_t(result)) << 8);
        return result;
    }
#endif
    uint32_t f = uint32_t(flags);
    uint64_t result;
    [[clang::always_inline]] result = add(f, a, b, bits, sub, keepCarry);
    flags = f;
    return result;
}

inline bool cond(ArmFlags flags, unsigned cc) {
    const auto f = flags.word;
    const bool cf = f & ArmFlags::c, zf = f & ArmFlags::z;
    const bool sf = f & ArmFlags::n, of = f & ArmFlags::v;
    const bool tests[] = {of, cf, zf, cf || zf, sf, flags.parity(), sf != of, zf || (sf != of)};
    return tests[cc >> 1] != bool(cc & 1);
}
}
