#pragma once

#include <string>

namespace ps5::gpu {
// One V_CVT_PKRTZ_F16_F32 lane widened directly for a compressed color
// export. Callers must prove finite normalized input [0, 1] and compile
// without fast math. This does not model arbitrary half bit patterns.
inline std::string emit_half_rtz() {
    return R"(
inline float guest_half_rtz(float x) {
    uint bits = as_type<uint>(x);
    uint exponent = (bits >> 23) & 255u;
    // Below 2^-24 there is no nonzero binary16 value toward zero.
    if (exponent < 103u) return as_type<float>(bits & 0x80000000u);

    // Normal halves keep ten fraction bits. Subnormals have a fixed
    // 2^-24 spacing, losing one further bit per exponent below -14.
    // Leave the result in binary32 so no native half operation can
    // flush a subnormal or round the discarded bits to nearest.
    uint discard = 13u + (113u - min(exponent, 113u));
    return as_type<float>(bits & (0xffffffffu << discard));
}
)";
}
}
