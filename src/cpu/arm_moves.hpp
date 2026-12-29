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

inline void zero_upper(auto& m) {
    std::memset(m.high, 0, 16 * 16);
    m.modified = 0xffff;
}

inline void duplicate_wide(auto& m, unsigned d, auto src) {
    auto words = lanes<32, uint64_t>(m, src);
    words[1] = words[0];
    words[3] = words[2];
    load<true>(m, d, reinterpret_cast<const uint8_t*>(words.data()));
}

template<unsigned Size, bool Wide>
inline void broadcast(auto& m, unsigned d, uint64_t bits) {
    static_assert(Size == 1 || Size == 2 || Size == 4 || Size == 8);
    if constexpr (Size == 1) bits = uint8_t(bits) * 0x0101010101010101ULL;
    if constexpr (Size == 2) bits = uint16_t(bits) * 0x0001000100010001ULL;
    if constexpr (Size == 4) bits = uint32_t(bits) * 0x100000001ULL;
    const uint64_t result[]{bits, bits, bits, bits};
    load<Wide>(m, d, reinterpret_cast<const uint8_t*>(result));
}

#if defined(__aarch64__)
inline void broadcast_half(auto& m, unsigned d, const uint8_t* p) {
    const auto half = vld1q_u8(p);
    put_ymm(m, d, half, half);
}

template<bool High>
inline void insert_half(auto& m, unsigned d, unsigned l, auto src) {
    const auto bytes = lanes<16, uint8_t>(m, src);
    const auto half = vld1q_u8(bytes.data());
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
