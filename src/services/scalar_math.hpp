#pragma once

#include "services/libc_binding.hpp"
#include <cmath>
#include <stdexcept>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto fmodf_nid = "88Vv-AzHVj8";
inline bool fmodf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, fmodf_nid);
}

inline float guest_fmodf(float value, float divisor) {
    if (!std::isfinite(value) || !std::isfinite(divisor) || !divisor)
        throw std::runtime_error("unsupported_fmodf_arguments");
    return std::fmod(value, divisor);
}
}
