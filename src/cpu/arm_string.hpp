#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

namespace ps5::cpu::detail {
struct StringResult {
    uint32_t flags;
    unsigned bits, mode;

    unsigned index() const {
        if (!bits) return mode & 1 ? 8 : 16;
        return mode & 64 ? std::bit_width(bits) - 1 : std::countr_zero(bits);
    }
    std::array<uint8_t, 16> mask() const {
        std::array<uint8_t, 16> result{};
        if (mode & 64) {
            for (unsigned i = 0; i < 16; ++i)
                result[i] = 0u - ((bits >> (i >> (mode & 1))) & 1);
        } else {
            result[0] = uint8_t(bits);
            result[1] = uint8_t(bits >> 8);
        }
        return result;
    }
};

// Intel SDM Vol. 2B §4.1. One result bit per element of the right input.
// Snapshot both operands before a possible write to an aliased XMM0.
template<bool Explicit = false>
inline StringResult string_compare(unsigned mode, const void* lhs, const void* rhs,
                                   uint32_t flags, uint32_t eax = 0, uint32_t edx = 0) {
    auto compare = [&]<class T>() -> StringResult {
        constexpr unsigned count = 16 / sizeof(T);
        std::array<T, count> a, b;
        std::memcpy(a.data(), lhs, 16);
        std::memcpy(b.data(), rhs, 16);
        auto length = [&](const auto& lanes, uint32_t n) -> unsigned {
            // Unsigned magnitude handles INT32_MIN without signed overflow.
            if constexpr (Explicit) return std::min(count, std::min(n, 0u - n));
            unsigned i = 0;
            while (i < count && lanes[i]) ++i;
            return i;
        };
        const unsigned na = length(a, eax), nb = length(b, edx);
        auto match = [&](unsigned j) {
            switch (mode & 12) {
            case 0: // Equal any
                if (j < nb)
                    for (unsigned i = 0; i < na; ++i)
                        if (a[i] == b[j]) return true;
                return false;
            case 4: // Only complete range pairs participate.
                if (j < nb)
                    for (unsigned i = 1; i < na; i += 2)
                        if (a[i-1] <= b[j] && b[j] <= a[i]) return true;
                return false;
            case 8: // Equal each treats two invalid elements as equal.
                return j < na ? j < nb && a[j] == b[j] : j >= nb;
            default: // Equal ordered permits partial matches at the register boundary.
                for (unsigned i = 0; i < na && i+j < count; ++i)
                    if (i+j >= nb || a[i] != b[i+j]) return false;
                return true;
            }
        };
        unsigned bits = 0;
        for (unsigned j = 0; j < count; ++j) bits |= unsigned(match(j)) << j;
        // Masked negative polarity complements only valid right-hand lanes.
        if (mode & 16) bits ^= (1u << (mode & 32 ? nb : count)) - 1;
        const auto result = (flags & ~0x8d5u) | (bits != 0) | ((bits & 1) << 11)
                          | ((na < count) << 7) | ((nb < count) << 6);
        return {result, bits, mode};
    };
    switch (mode & 3) {
    case 0: return compare.template operator()<uint8_t>();
    case 1: return compare.template operator()<uint16_t>();
    case 2: return compare.template operator()<int8_t>();
    default: return compare.template operator()<int16_t>();
    }
}
}

namespace ps5::cpu::arm_native::fp {
template<unsigned Mode>
inline auto string_compare(const auto& m, unsigned a, unsigned b, uint32_t flags, auto... lengths) {
    static_assert(sizeof...(lengths) == 0 || sizeof...(lengths) == 2);
    return detail::string_compare<sizeof...(lengths) == 2>(
        Mode, m.xmm + 16*a, m.xmm + 16*b, flags, lengths...);
}
}
