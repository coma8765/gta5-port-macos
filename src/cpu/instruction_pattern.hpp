#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>
#include <initializer_list>

namespace ps5::cpu {
template<size_t N> struct Pattern {
    std::array<uint8_t, N> code{};
    unsigned cursor{};
    constexpr void emit(std::initializer_list<uint8_t> instruction) {
        for (auto byte : instruction) code.at(cursor++) = byte;
    }
    constexpr void word(int32_t value) {
        for (auto byte : std::bit_cast<std::array<uint8_t, 4>>(value)) code.at(cursor++) = byte;
    }
    constexpr void branch(unsigned target) { word(int32_t(target) - int32_t(cursor + 4)); }
};
}
