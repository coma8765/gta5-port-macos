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

template<vex128::Op Op>
inline bool legacy_crypto(auto& m, unsigned d, auto rhs, unsigned imm) {
#if defined(__ARM_FEATURE_AES)
    if (!vex128::guest.supports(Op)) return false;
    const auto a = vld1q_u8(m.xmm + 16*d);
    legacy_put(m, d, vex128::apply(Op, a, bank_operand(m.xmm, 0, rhs), imm));
    return true;
#else
    return false;
#endif
}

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
}
#endif
