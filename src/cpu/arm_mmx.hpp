#pragma once
#include "arm_sse_packed.hpp"
#include "arm_x87.hpp"

#if defined(__aarch64__)
namespace ps5::cpu::arm_native::fp {
template<unsigned Size>
inline uint64_t mmx_read(const uint8_t* p) {
    static_assert(Size == 4 || Size == 8);
    uint64_t bits{};
    std::memcpy(&bits, p, Size);
    return bits;
}

template<unsigned Op>
inline uint64_t mmx_binary(uint64_t x, uint64_t y) {
    const auto a = vreinterpret_u8_u64(vcreate_u64(x)), b = vreinterpret_u8_u64(vcreate_u64(y));
    const auto aw = vreinterpret_u16_u8(a), bw = vreinterpret_u16_u8(b);
    const auto ad = vreinterpret_u32_u8(a), bd = vreinterpret_u32_u8(b);
    if constexpr (Op == 0xef) return x ^ y;
    else if constexpr (Op == 0xfd) return std::bit_cast<uint64_t>(vadd_u16(aw, bw));
    else if constexpr (Op == 0xf9) return std::bit_cast<uint64_t>(vsub_u16(aw, bw));
    else if constexpr (Op == 0x60) return std::bit_cast<uint64_t>(vzip1_u8(a, b));
    else if constexpr (Op == 0x68) return std::bit_cast<uint64_t>(vzip2_u8(a, b));
    else if constexpr (Op == 0x61) return std::bit_cast<uint64_t>(vzip1_u16(aw, bw));
    else if constexpr (Op == 0x69) return std::bit_cast<uint64_t>(vzip2_u16(aw, bw));
    else if constexpr (Op == 0x62) return std::bit_cast<uint64_t>(vzip1_u32(ad, bd));
    else if constexpr (Op == 0x6a) return std::bit_cast<uint64_t>(vzip2_u32(ad, bd));
    else if constexpr (Op == 0x67)
        return std::bit_cast<uint64_t>(vqmovun_s16(vreinterpretq_s16_u16(vcombine_u16(aw, bw))));
    else {
        // These products and saturated adds are independent within each
        // 64-bit half, so use the existing packed kernel and keep its low half.
        const auto l = vcombine_u8(a, a), r = vcombine_u8(b, b);
        uint8x16_t result;
        if constexpr (Op == 0xd5) result = vpmullw(l, r);
        else if constexpr (Op == 0xe5) result = word_product<false>(l, r);
        else if constexpr (Op == 0xed) result = paddsw(l, r);
        else if constexpr (Op == 0x3804) result = pmaddubsw(l, r);
        else static_assert(Op == 0x3804);
        return std::bit_cast<uint64_t>(vget_low_u8(result));
    }
}

template<bool Arithmetic, unsigned Count>
inline uint64_t mmx_shift(uint64_t x) {
    if constexpr (Arithmetic) {
        const auto v = vreinterpret_s16_u64(vcreate_u64(x));
        return std::bit_cast<uint64_t>(vshl_s16(v, vdup_n_s16(-int(std::min(Count, 16u)))));
    } else if constexpr (Count < 64) return x >> Count;
    else return 0;
}
}
#endif
