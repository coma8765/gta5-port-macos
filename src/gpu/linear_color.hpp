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
enum class Plane { bgra, data, r8, r32 };

// AnyPS5 7251c7a8 ColorTargetLayout.cpp, SW_LINEAR. Only dense rows
// whose active bytes already satisfy the 256-byte pitch alignment.
inline LinearColor dense_extent(Address base, Word width, Word height, Plane plane) {
    // Both dimensions are 14-bit inclusive maxima in the register fields.
    const auto pitch = std::size_t(width) * (plane == Plane::r8 ? 1 : 4);
    const auto bytes = pitch * height;
    if (!base || pitch % 256 || base > (Address{1} << 48) - bytes)
        throw Error{plane == Plane::bgra ? "invalid_linear_bgra_extent" :
                    plane == Plane::r32 ? "invalid_linear_r32_extent" :
                    plane == Plane::r8 ? "invalid_linear_r8_extent" : "invalid_linear_data_extent",
                    0, base, bytes, "resource"};
    return {base, width, height, bytes};
}

// GuestTextureResource.cpp and TextureFormat.cpp. One slice, one mip,
// no metadata. PERF_MOD does not affect storage. Match format, dimension,
// swizzle mode and selectors together even for aliases of the same bytes.
inline LinearColor image(std::span<const Word, 8> d, Plane plane) {
    const Word format = d[1] & ~0xc00000ffu;
    const bool valid = plane == Plane::bgra ?
        (format == (56u << 20) && d[3] == 0xd0000f2e) :
        plane == Plane::r8 ? (format == (1u << 20) && d[3] == 0x90000204) :
        plane == Plane::r32 ? (format == (22u << 20) && d[3] == 0x90000204) :
        ((format == (29u << 20) && d[3] == 0xd000022c) ||  // RG16_FLOAT, array
         (format == (22u << 20) && d[3] == 0xd0000204) ||  // R32_FLOAT, array
         (format == (27u << 20) && d[3] == 0x9000022c));   // RG16_UINT, 2D
    if (!valid || (d[2] & ~0x0fffcfffu) ||
        d[4] || (d[5] & ~0x00700000u) || d[6] || d[7])
        throw Error{plane == Plane::bgra ? "unsupported_linear_bgra_image" :
                    plane == Plane::r32 ? "unsupported_linear_r32_image" :
                    plane == Plane::r8 ? "unsupported_linear_r8_image" : "unsupported_linear_data_image", 0};
    return dense_extent((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
                        1 + (d[1] >> 30) + ((d[2] & 4095) << 2), 1 + (d[2] >> 14), plane);
}

// State.cpp DecodeColorBuffer. Linear, single sample and slice, no
// fast-clear or compression. BGRA8 UNORM, R8 UNORM or RG16_FLOAT.
inline LinearColor target(auto&& get, Word slot, Plane plane) {
    const bool bgra = plane == Plane::bgra, r8 = plane == Plane::r8;
    const Word info = bgra ? 0x8828u : r8 ? 0x8004u : 0x40714u;
    const auto unsupported = bgra ? "unsupported_linear_bgra_target" :
                             r8 ? "unsupported_linear_r8_target" : "unsupported_linear_rg16_target";
    if (slot >= 8) throw Error{unsupported, 0};
    const Word stride = 0xf * slot;
    auto read = [&](Word reg) -> Word {
        const std::optional<Word> value = get(reg);
        if (!value) throw Error{bgra ? "missing_linear_bgra_register" :
                                r8 ? "missing_linear_r8_register" : "missing_linear_rg16_register", 0};
        return *value;
    };
    const Word high = read(0x390 + slot), dims = read(0x3b0 + slot);
    if (high > 255 || dims >> 28 || read(0x31b + stride) ||
        read(0x31c + stride) != info || read(0x31d + stride) ||
        read(0x31e + stride) != 0x48 || read(0x3b8 + slot) != 0x4dc00000)
        throw Error{unsupported, 0};
    return dense_extent((Address(read(0x318 + stride)) << 8) | (Address(high) << 40),
                        1 + (dims >> 14), 1 + (dims & 16383), plane);
}
}

inline LinearColor linear_bgra_image(std::span<const Word, 8> d) {
    return linear_detail::image(d, linear_detail::Plane::bgra);
}

inline LinearColor linear_r8_image(std::span<const Word, 8> d) {
    return linear_detail::image(d, linear_detail::Plane::r8);
}

// AnyPS5 7251c7a8 TextureFormat.cpp maps format 22 to R32_SFLOAT.
// This sampled 2D view is distinct from the compute array descriptor.
inline LinearColor linear_r32_image(std::span<const Word, 8> d) {
    return linear_detail::image(d, linear_detail::Plane::r32);
}

inline LinearColor linear_data_image(std::span<const Word, 8> d) {
    return linear_detail::image(d, linear_detail::Plane::data);
}

inline LinearColor linear_bgra_target_from_cx(auto&& get, Word slot = 0) {
    return linear_detail::target(get, slot, linear_detail::Plane::bgra);
}

inline LinearColor linear_rg16_target_from_cx(auto&& get, Word slot = 0) {
    return linear_detail::target(get, slot, linear_detail::Plane::data);
}

inline LinearColor linear_r8_target_from_cx(auto&& get, Word slot = 0) {
    return linear_detail::target(get, slot, linear_detail::Plane::r8);
}
}
