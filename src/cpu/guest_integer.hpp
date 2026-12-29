#pragma once
#include <bit>
#include <cstdint>
#include <type_traits>

namespace ps5::cpu::integer {
// The grant must cover the entire writable operand, even on CAS mismatch.
// Keep both fences there too, since the failed CAS itself is only a load.
template<class Word, class Update>
inline bool locked_update(uint64_t address, uint8_t* host, Word& value, Update update) {
    if constexpr (__atomic_always_lock_free(sizeof(Word), nullptr)) {
        if (!host || ((address | reinterpret_cast<uintptr_t>(host)) & (sizeof(Word) - 1))) return false;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        value = update(reinterpret_cast<Word*>(host), value);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return true;
    }
    return false;
}

// A true return reports completion. The old memory value in expected
// distinguishes a match from a mismatch, including both halves of CMPXCHG16B.
template<class Word>
inline bool locked_cmpxchg(uint64_t address, uint8_t* host, Word& expected, std::type_identity_t<Word> desired) {
    return locked_update(address, host, expected, [desired](Word* p, Word old) {
        __atomic_compare_exchange_n(p, &old, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return old;
    });
}

// A memory XCHG is locked even without an explicit LOCK prefix.
template<class Word>
inline bool locked_xchg(uint64_t address, uint8_t* host, Word& value) {
    return locked_update(address, host, value, [](Word* p, Word rhs) {
        return __atomic_exchange_n(p, rhs, __ATOMIC_SEQ_CST);
    });
}

enum class Fetch { add, sub, bit_and, bit_or, bit_xor };

template<Fetch op, class Word>
inline bool locked_fetch(uint64_t address, uint8_t* host, Word& value) {
    return locked_update(address, host, value, [](Word* p, Word rhs) {
        if constexpr (op == Fetch::add) return __atomic_fetch_add(p, rhs, __ATOMIC_SEQ_CST);
        if constexpr (op == Fetch::sub) return __atomic_fetch_sub(p, rhs, __ATOMIC_SEQ_CST);
        if constexpr (op == Fetch::bit_and) return __atomic_fetch_and(p, rhs, __ATOMIC_SEQ_CST);
        if constexpr (op == Fetch::bit_or) return __atomic_fetch_or(p, rhs, __ATOMIC_SEQ_CST);
        if constexpr (op == Fetch::bit_xor) return __atomic_fetch_xor(p, rhs, __ATOMIC_SEQ_CST);
    });
}

constexpr uint64_t mask(unsigned bits) { return UINT64_MAX >> (64 - bits); }
constexpr uint64_t sext(uint64_t v, unsigned bits) {
    const auto sign = uint64_t{1} << (bits - 1);
    return ((v & mask(bits)) ^ sign) - sign;
}

inline uint64_t pext(uint64_t value, uint64_t select) {
    uint64_t result = 0;
    // Pack the selected bits in increasing order, skipping runs of zeros.
    for (uint64_t bit = 1; select; select &= select - 1, bit <<= 1)
        if (value & (select & -select)) result |= bit;
    return result;
}

inline uint64_t logic(uint32_t& flags, uint64_t value, unsigned bits) {
    value &= mask(bits);
    flags = (flags & ~0x8d5u) | (value ? 0 : 64) |
            (std::popcount(uint8_t(value)) % 2 ? 0 : 4) | ((value >> (bits-1)) << 7);
    return value;
}
inline uint64_t add(uint32_t& flags, uint64_t a, uint64_t b, unsigned bits, bool sub = false, bool keepCarry = false) {
    a &= mask(bits);
    b &= mask(bits);
    const auto carry = flags & 1;
    const auto v = logic(flags, sub ? a-b : a+b, bits);
    const auto overflow = (sub ? a^b : ~(a^b)) & (a^v);
    flags |= (keepCarry ? carry : (sub ? a<b : v<a)) | ((a^b^v) & 16) |
             (((overflow >> (bits-1)) & 1) << 11);
    return v;
}
inline bool cond(uint32_t flags, unsigned cc) {
    const bool cf = flags & 1, zf = flags & 64, sf = flags & 128, of = flags & 2048;
    const bool tests[] = {of, cf, zf, cf || zf, sf, bool(flags & 4), sf != of, zf || (sf != of)};
    return tests[cc >> 1] != bool(cc & 1);
}
}
