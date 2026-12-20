#pragma once
#include "ps5/cpu.hpp"

#include <bit>
#include <cerrno>
#include <cmath>
#include <string_view>
#include <type_traits>

namespace ps5::services {
// ps5rs libc.txt. Pairs are double/float: modf, frexp, ldexp.
inline constexpr std::array<std::string_view, 6> scoped_split_nids{
    "0WMHDb5Dt94", "3+UPM-9E6xY", "kA-TdiOCsaY", "aaDMGGkXFxo", "JrwFIMzKNr0", "kn0yiYeExgA"
};

// AnyPS5 7251c7a8 libc/src/Math.cpp. XMM0 holds x, RDI holds the
// output pointer or signed int exponent. Follow the finite host math policy.
template<class T>
inline T scoped_split(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r, T x) {
    static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
    static_assert(std::endian::native == std::endian::little && sizeof(int) == 4);
    constexpr size_t lane = std::is_same_v<T, float> ? 1 : 0;
    if (!std::isfinite(x)) throw std::runtime_error("unsupported_split_math_arguments");
    auto store = [&](auto value) {
        using Bytes = std::array<uint8_t, sizeof(value)>;
        if (!r.rdi || r.rdi > UINT64_MAX - (sizeof(value) - 1) ||
            memory.write(r.rdi, std::bit_cast<Bytes>(value)) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_split_write_denied");
    };
    if (nid == scoped_split_nids[lane]) {
        T whole{};
        const T fraction = std::modf(x, &whole);
        store(whole);
        return fraction;
    }
    if (nid == scoped_split_nids[2 + lane]) {
        int exponent{};
        const T fraction = std::frexp(x, &exponent);
        store(exponent);
        return fraction;
    }
    if (nid == scoped_split_nids[4 + lane]) {
        const int saved = errno;
        const T result = std::ldexp(x, static_cast<int32_t>(r.rdi));
        errno = saved;
        if (!std::isfinite(result)) throw std::runtime_error("unsupported_split_math_result");
        return result;
    }
    throw std::runtime_error("unsupported_split_math_nid");
}
}
