#pragma once

#include "checkpoint/archive.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace ps5::runtime::live_profile {
// Specializations match the complete registered allocation. Entry point,
// stage and ownership are independently validated by the caller.
inline std::string scoped_shader_key(std::span<const uint8_t> bytes) {
    checkpoint::Hash hash;
    hash.add(bytes.data(), bytes.size());
    std::string key;
    key.reserve(64);
    constexpr std::string_view hex = "0123456789abcdef";
    for (auto v : hash.finish()) {
        key += hex[v >> 4];
        key += hex[v & 15];
    }
    return key;
}
}
