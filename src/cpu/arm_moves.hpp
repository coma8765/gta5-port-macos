#pragma once
#include "arm_fp.hpp"

namespace ps5::cpu::arm_native::fp {
// A graph proof grants RAM, but alignment still uses the guest address.
// Check both banks before publishing any load or store.
template<bool Wide, bool Write, bool Aligned>
inline bool transfer(auto& m, auto addr, unsigned reg) {
    constexpr unsigned width = Wide ? 32 : 16;
    if (Aligned && (uint64_t(addr) & (width - 1))) return false;
    auto* p = m.template ram<Write>(addr, width);
    if (!p) return false;
    if constexpr (Write) store<Wide>(m, p, reg);
    else load<Wide>(m, reg, p);
    return true;
}

template<unsigned Size>
inline uint64_t lane(const auto& m, unsigned src, unsigned index) {
    uint64_t result{};
    std::memcpy(&result, m.xmm + 16 * src + Size * index, Size);
    return result;
}

template<unsigned Size>
inline void insert_lane(auto& m, unsigned d, unsigned l, uint64_t bits, unsigned index) {
    copy<false>(m, d, l);
    std::memcpy(m.xmm + 16 * d + Size * index, &bits, Size);
}

template<unsigned Size, bool Wide>
inline void broadcast(auto& m, unsigned d, uint64_t bits) {
    static_assert(Size == 1 || Size == 4 || Size == 8);
    if constexpr (Size == 1) bits = uint8_t(bits) * 0x0101010101010101ULL;
    if constexpr (Size == 4) bits = uint32_t(bits) * 0x100000001ULL;
    const uint64_t result[]{bits, bits, bits, bits};
    load<Wide>(m, d, reinterpret_cast<const uint8_t*>(result));
}

#if defined(__aarch64__)
template<bool High>
inline void insert_half(auto& m, unsigned d, unsigned l, unsigned s) {
    const auto half = vld1q_u8(m.xmm + 16*s);
    if constexpr (High) put_ymm(m, d, vld1q_u8(m.xmm + 16*l), half);
    else put_ymm(m, d, half, vld1q_u8(m.high + 16*l));
}
#endif

inline bool vaesimc(auto& m, unsigned d, unsigned s) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_AES)
    put_xmm(m, d, vaesimcq_u8(vld1q_u8(m.xmm + 16*s)));
    return true;
#else
    return false;
#endif
}
}
