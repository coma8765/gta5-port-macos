#pragma once
#include <bit>
#include <cstdint>

namespace ps5::cpu::integer {
template<class Word>
inline Word* atomic_word(uint64_t address, uint8_t* host) {
    if (!__atomic_always_lock_free(sizeof(Word), nullptr) || !host ||
        ((address | reinterpret_cast<uintptr_t>(host)) & (sizeof(Word) - 1))) return nullptr;
    return reinterpret_cast<Word*>(host);
}

// The caller supplies a full writable RAM grant, including on mismatch.
// A false return means refusal. Otherwise expected holds the old memory
// value, whether the comparison succeeded or failed.
template<class Word>
inline bool locked_cmpxchg(uint64_t address, uint8_t* host, Word& expected, uint64_t desired) {
    auto* p = atomic_word<Word>(address, host);
    if (!p) return false;
    // LOCK is a full barrier even on mismatch, where CAS is only a load.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_compare_exchange_n(p, &expected, Word(desired), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

// A memory XCHG is locked even without an explicit LOCK prefix.
inline bool locked_xchg(uint64_t address, uint8_t* host, uint32_t& value) {
    auto* p = atomic_word<uint32_t>(address, host);
    if (!p) return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    value = __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

constexpr uint64_t mask(unsigned bits) { return UINT64_MAX >> (64 - bits); }
constexpr uint64_t sext(uint64_t v, unsigned bits) {
    const auto sign = uint64_t{1} << (bits - 1);
    return ((v & mask(bits)) ^ sign) - sign;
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
