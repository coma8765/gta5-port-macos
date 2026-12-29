#pragma once
#include "arm_legacy.hpp"

#if defined(__aarch64__)
namespace ps5::cpu::arm_native::fp {
// Share the 128-bit packed kernels but expose only the legacy bank.
// map_halves<false> finds this overload instead of clearing YMMH.
template<class Model>
struct LegacyXmm {
    Model& model;
    const uint8_t* xmm = model.xmm;

    friend void put_xmm(LegacyXmm& view, unsigned d, uint8x16_t value) {
        legacy_put(view.model, d, value);
    }
};

inline uint8x16_t psubusb(uint8x16_t a, uint8x16_t b) { return vqsubq_u8(a, b); }
inline uint8x16_t pmaxub(uint8x16_t a, uint8x16_t b) { return vmaxq_u8(a, b); }
inline uint8x16_t paddsb(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s8(vqaddq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b)));
}
inline uint8x16_t paddsw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s16(vqaddq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
inline uint8x16_t psubsb(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s8(vqsubq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b)));
}

inline uint8x16_t pmaddubsw(uint8x16_t a, uint8x16_t b) {
    // Each unsigned-by-signed byte product fits a signed word. Saturate
    // only the pairwise sums, keeping even and odd products in lane order.
    const auto y = vreinterpretq_s8_u8(b);
    const auto lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(a))), vmovl_s8(vget_low_s8(y)));
    const auto hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_high_u8(a)), vmovl_high_s8(y));
    return vreinterpretq_u8_s16(vqaddq_s16(vuzp1q_s16(lo, hi), vuzp2q_s16(lo, hi)));
}
}
#endif
