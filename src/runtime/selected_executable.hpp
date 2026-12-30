#pragma once

#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ps5::runtime {
inline bool cold_selection_enabled() {
    const char* option = std::getenv("PS5_EXPERIMENT_ARM_COLD");
    return option && std::string_view(option) == "1";
}

inline bool static_selection_enabled() {
    const char* option = std::getenv("PS5_EXPERIMENT_ARM_STATIC");
    return option && std::string_view(option) == "1";
}

// Selection precedes the worker's first-touch defaults. Pin by default,
// retaining the explicit cold-off inspection control unless static is on.
inline bool pin_selected_executable() {
    return !std::getenv("PS5_EXPERIMENT_ARM_COLD") || cold_selection_enabled() || static_selection_enabled();
}

inline std::string source_sha256(const auto& bytes) {
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest;
    if (bytes.size() > UINT32_MAX) throw std::runtime_error("image_limit");
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (auto b : digest) {
        result += digits[b >> 4];
        result += digits[b & 15];
    }
    return result;
}

// The picker pins the entry bytes, independent of compatibility routing or title
// metadata. Consume this single-worker assertion before spawning qualification.
inline std::string take_selected_executable() {
    if (!pin_selected_executable()) return {};
    constexpr auto key = "PS5_SELECTED_EXECUTABLE_SHA256";
    const char* digest = std::getenv(key);
    if (!digest) return {};
    std::string expected(digest);
    ::unsetenv(key);
    return expected;
}

inline void verify_selected_executable(const auto& bytes, std::string_view expected) {
    if (!expected.empty() && source_sha256(bytes) != expected)
        throw std::runtime_error("selected_executable_changed");
}
}
