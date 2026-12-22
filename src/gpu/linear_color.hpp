#pragma once
#include "gpu/commands.hpp"

namespace ps5::gpu {
struct LinearColor {
    Address address;
    Word width, height;
    std::size_t bytes;
    bool operator==(const LinearColor&) const = default;
};

namespace linear_detail {
// AnyPS5 7251c7a8 ColorTargetLayout.cpp, SW_LINEAR. Only dense rows
// whose active bytes already satisfy the 256-byte pitch alignment.
inline LinearColor bgra_extent(Address base, Word width, Word height) {
    const auto bytes = std::size_t(width) * height * 4;
    if (!base || width % 64 || base > (Address{1} << 48) - bytes)
        throw Error{"invalid_linear_bgra_extent", 0, base, bytes, "resource"};
    return {base, width, height, bytes};
}
}

// GuestTextureResource.cpp. One slice, one mip, format 56 with BGRA
// selectors and no metadata. PERF_MOD does not affect storage.
inline LinearColor linear_bgra_image(std::span<const Word, 8> d) {
    if ((d[1] & ~0xc00000ffu) != (56u << 20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0xd0000f2e || d[4] || (d[5] & ~0x00700000u) || d[6] || d[7])
        throw Error{"unsupported_linear_bgra_image", 0};
    return linear_detail::bgra_extent((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
                                     1 + (d[1] >> 30) + ((d[2] & 4095) << 2),
                                     1 + (d[2] >> 14));
}

// State.cpp DecodeColorBuffer. COLOR_8_8_8_8, UNORM, alternate swap,
// linear, single sample and slice, no fast-clear or compression.
inline LinearColor linear_bgra_target_from_cx(auto&& get, Word slot = 0) {
    if (slot >= 8) throw Error{"unsupported_linear_bgra_target", 0};
    const Word stride = 0xf * slot;
    auto read = [&](Word reg) -> Word {
        const std::optional<Word> value = get(reg);
        if (!value) throw Error{"missing_linear_bgra_register", 0};
        return *value;
    };
    const Word high = read(0x390 + slot), dims = read(0x3b0 + slot);
    if (high > 255 || dims >> 28 || read(0x31b + stride) ||
        read(0x31c + stride) != 0x8828 || read(0x31d + stride) ||
        read(0x31e + stride) != 0x48 || read(0x3b8 + slot) != 0x4dc00000)
        throw Error{"unsupported_linear_bgra_target", 0};
    return linear_detail::bgra_extent((Address(read(0x318 + stride)) << 8) | (Address(high) << 40),
                                     1 + (dims >> 14), 1 + (dims & 16383));
}
}
