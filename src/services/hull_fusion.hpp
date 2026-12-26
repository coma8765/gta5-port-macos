#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::services {
// AnyPS5 7251c7a8 libSceAgc/Misc/src/ShaderFusion.cpp:372–406.
// Both images are registered, relocated headers. The caller verifies the
// half types and stage bits, and publishes the header and scratch together.
inline std::vector<uint8_t> fused_hull_registers(std::span<const uint8_t> front, uint64_t front_address,
                                                 std::span<const uint8_t> back, uint64_t back_address) {
    static_assert(std::endian::native == std::endian::little);
    struct Register { uint32_t offset, value; };
    static_assert(sizeof(Register) == 8);
    auto read = []<class T>(std::span<const uint8_t> image, size_t at, T value) {
        std::memcpy(&value, image.data() + at, sizeof(value));
        return value;
    };
    auto registers = [&](std::span<const uint8_t> image, uint64_t base) {
        constexpr uint64_t end = 1ull << 48;
        if (image.size() < 96 || image.size() > 65536 || !base || base % 8 || base > end - image.size() ||
            read(image, 0, uint32_t{}) != 0x34333231 || read(image, 4, uint32_t{}) != 0x18 ||
            read(image, 64, uint32_t{}) != image.size())
            throw std::runtime_error("invalid_hull_header");
        const auto code = read(image, 16, uint64_t{});
        const auto bytes = read(image, 68, uint32_t{});
        if (!code || code % 256 || !bytes || bytes % 4 || bytes > (4u << 20) || code > end - bytes)
            throw std::runtime_error("invalid_hull_code");
        const auto address = read(image, 32, uint64_t{});
        const auto size = image[92] * sizeof(Register);
        if (!size || address % 4 || address < base + 96 || address > base + image.size() ||
            size > base + image.size() - address)
            throw std::runtime_error("invalid_hull_register_range");
        std::vector<Register> result(image[92]);
        std::memcpy(result.data(), image.data() + (address - base), size);
        return result;
    };
    const auto source = registers(front, front_address);
    auto fused = registers(back, back_address);
    auto find = [](auto& entries, uint32_t offset, unsigned occurrence = 0) -> auto& {
        for (auto& entry : entries) {
            if (entry.offset != offset) continue;
            if (!occurrence) return entry.value;
            --occurrence;
        }
        throw std::runtime_error("missing_hull_register");
    };
    // The checksum has two ordered writes. Other fields select the first
    // occurrence, leaving any later writes and the back-half order intact.
    for (unsigned i = 0; i < 2; ++i) find(fused, 0x100, i) = find(source, 0x100, i);
    const auto front1 = find(source, 0x10a), front2 = find(source, 0x10b);
    auto& back1 = find(fused, 0x10a);
    auto& back2 = find(fused, 0x10b);
    const auto vgprs = [](uint32_t rsrc1) { return ((rsrc1 & 63u) + 1u) * 4u; };
    const auto front_total = vgprs(front1) + (front2 >> 28) * 8u;
    const auto back_total = vgprs(back1) + (back2 >> 28) * 8u;
    const auto peak = std::max(front_total, back_total);
    const auto shared = std::max(vgprs(front1), vgprs(back1)) >= peak
        ? 0u : (peak - std::min(front_total, back_total) + 7u) / 64u;
    for (const auto mask : {0x3fu, 0x30000000u})
        back1 = (back1 & ~mask) | std::max(front1 & mask, back1 & mask);
    back2 = (back2 & 0x07ffffc1u) | (front2 & 0x0800003eu) | ((shared & 15u) << 28);

    const auto code = read(front, 16, uint64_t{});
    find(fused, 0x148) = uint32_t(code >> 8);
    auto& high = find(fused, 0x149);
    high = (high & 0xffffff00u) | uint32_t(code >> 40);
    std::vector<uint8_t> scratch(fused.size() * sizeof(Register));
    std::memcpy(scratch.data(), fused.data(), scratch.size());
    return scratch;
}
}
