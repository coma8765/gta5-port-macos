#pragma once
#include "arm_legacy.hpp"

#if defined(__aarch64__)
namespace ps5::cpu::arm_native::fp {
// Snapshot all source bytes before the destination write, including when
// source and destination name the same XMM register.
template<unsigned Size, unsigned Offset, bool Merge>
inline void legacy_load(auto& m, unsigned d, const void* src) {
    static_assert(Offset + Size <= 16);
    auto result = Merge ? vld1q_u8(m.xmm + 16*d) : vdupq_n_u8(0);
    std::memcpy(reinterpret_cast<uint8_t*>(&result) + Offset, src, Size);
    legacy_put(m, d, result);
}

template<unsigned Length, unsigned Start>
inline void legacy_insertq(auto& m, unsigned d, unsigned s) {
    static_assert(Length && Length + Start <= 64);
    constexpr uint64_t mask = (UINT64_MAX >> (64 - Length)) << Start;
    // Keep the architecturally undefined high qword unchanged.
    legacy_write(m, d, (qword(m, d) & ~mask) | ((qword(m, s) << Start) & mask));
}
}
#endif
