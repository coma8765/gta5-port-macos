#pragma once
#include "services/libc_binding.hpp"

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libc.txt#L1877
inline constexpr auto srand_nid = "VPbJwTCgME0";
inline constexpr auto rand_nid = "cpCOXWMgha0";
inline bool rand_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, rand_nid);
}

inline bool srand_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, srand_nid);
}

// One sequence per session, shared by its serialized guest threads.
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/docs/dev/debt/libc.md#L122
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libc/src/Math.cpp#L6295-L6312
class Random {
    uint64_t state_ = 1;

public:
    template<class A> void checkpoint(A& ar) { ar(state_); }

    void seed(uint32_t value) { state_ = value; }

    uint64_t next() {
        state_ = state_ * 0x5851f42d4c957f2dULL + 1;
        return (state_ >> 32) & 0x3fffffff;
    }
};
}
