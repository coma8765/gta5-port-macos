#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>
#include <bit>
#include <charconv>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv#L91382
inline constexpr auto sprintf_s_nid = "xEszJVGpybs";

inline bool sprintf_s_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, sprintf_s_nid);
}

// Supported sprintf_s label: 1..17 printable literal bytes, %d, one
// literal, %zu, two literals. Stop before any constraint-handler path.
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libc/src/Formatting.cpp#L1099-L1129
inline uint32_t guest_sprintf_s(cpu::GuestMemory& memory, uint64_t dst, uint64_t capacity,
                                uint64_t format, uint64_t rcx, uint64_t r8, uint64_t rax) {
    if (capacity != 32 || (rax & 0xff)) throw std::runtime_error("unsupported_label_arguments");
    constexpr size_t max_prefix = 17, suffix = 8;
    std::array<uint8_t, max_prefix + suffix + 1> bytes{};
    size_t length = 0;
    for (; length < bytes.size(); ++length) {
        if (!format || format > UINT64_MAX - length ||
            memory.read(format + length, {&bytes[length], 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("label_read_denied");
        if (!bytes[length]) break;
    }
    if (length <= suffix || length == bytes.size())
        throw std::runtime_error("unsupported_label_format");
    const auto prefix = length - suffix;
    const auto* tail = bytes.data() + prefix;
    auto literal = [](uint8_t byte) { return byte >= 0x20 && byte <= 0x7e && byte != '%'; };
    if (!std::all_of(bytes.begin(), bytes.begin() + prefix, literal) ||
        tail[0] != '%' || tail[1] != 'd' || !literal(tail[2]) ||
        tail[3] != '%' || tail[4] != 'z' || tail[5] != 'u' ||
        !literal(tail[6]) || !literal(tail[7]))
        throw std::runtime_error("unsupported_label_format");

    // SysV passes int in ECX and size_t in R8. Build the complete result
    // locally so even an oversized decimal expansion cannot partially copy.
    std::array<char, max_prefix + 11 + 1 + 20 + 2 + 1> text{};
    auto cursor = std::copy_n(bytes.data(), prefix, text.data());
    auto decimal = [&](auto number) {
        auto result = std::to_chars(cursor, text.data() + text.size(), number);
        if (result.ec != std::errc{}) throw std::runtime_error("label_overflow");
        cursor = result.ptr;
    };
    decimal(std::bit_cast<int32_t>(static_cast<uint32_t>(rcx)));
    *cursor++ = tail[2];
    decimal(r8);
    *cursor++ = tail[6];
    *cursor++ = tail[7];
    const auto size = static_cast<size_t>(cursor - text.data());
    if (size >= capacity) throw std::runtime_error("label_overflow");
    if (!dst) throw std::runtime_error("label_write_denied");
    if (dst >= format ? dst - format <= length : format - dst <= size)
        throw std::runtime_error("label_overlap");
    if (memory.write(dst, {reinterpret_cast<const uint8_t*>(text.data()), size + 1}) != cpu::CopyResult::ok)
        throw std::runtime_error("label_write_denied");
    return static_cast<uint32_t>(size);
}
}
