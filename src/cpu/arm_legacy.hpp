#pragma once
#include "arm_packed.hpp"

#if defined(__aarch64__)
namespace ps5::cpu::arm_native::fp {
// Legacy SSE writes only XMM. The high half belongs to the existing YMM.
inline void legacy_put(auto& m, unsigned d, uint8x16_t value) {
    vst1q_u8(m.xmm + 16*d, value);
    m.modified |= 1u << d;
}
}
#endif
