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

inline constexpr std::string_view scoped_copy_2d_key =
    "86911c73412351b0fa064b919161f40e85035f5956dce3d95780ea5a4388b60e";
inline constexpr std::string_view scoped_copy_array_key =
    "589f5fe3b7d8ea84098d460280118247d68041b14d3462d08e783cb5b31693f7";

inline bool scoped_copy_kernel(std::span<const uint8_t> code) {
    return (code.size() == 336 && scoped_shader_key(code) == scoped_copy_2d_key) ||
           (code.size() == 384 && scoped_shader_key(code) == scoped_copy_array_key);
}
}
