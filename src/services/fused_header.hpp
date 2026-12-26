#pragma once

#include "services/geometry_fusion.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::services {
namespace fused_header_detail {
using Bytes = std::span<const uint8_t>;
constexpr size_t fixed = 96, max_header = 64 * 1024, max_code = 4 * 1024 * 1024;
constexpr uint64_t limit = 1ull << 48;

inline void require(bool valid) {
    if (!valid) throw std::runtime_error("invalid_fused_header");
}

template<class T>
inline T get(Bytes image, size_t pos) {
    require(pos <= image.size() && sizeof(T) <= image.size() - pos);
    T value;
    std::memcpy(&value, image.data() + pos, sizeof(value));
    return value;
}

inline bool separate(uint64_t a, size_t n, uint64_t b, size_t m) {
    return a < b ? b - a >= n : a - b >= m;
}

// SceShaders.hpp, AnyPS5 7251c7a8. All pointers in each registered half
// are guest addresses. Resolve even nested arrays within that half only.
struct Half {
    Bytes sh, cx, specials, inputs, outputs, user;
    std::array<Bytes, 5> arrays{};
    uint64_t code;
    uint32_t size;

    Half(Bytes image, uint64_t base, uint8_t type) {
        require(image.size() >= fixed && image.size() <= max_header && base && !(base % 8) &&
                base <= limit - image.size() && image[90] == type &&
                get<uint32_t>(image, 0) == 0x34333231 && get<uint32_t>(image, 4) == 0x18 &&
                get<uint32_t>(image, 64) == image.size());
        code = get<uint64_t>(image, 16);
        size = get<uint32_t>(image, 68);
        require(size && size <= max_code && !(size % 4) && code && !(code % 256) &&
                code <= limit - size && separate(base, image.size(), code, size));

        struct Section { size_t start, bytes; };
        std::array<Section, 11> sections{};
        size_t used = 0;
        auto resolve = [&](uint64_t address, uint64_t bytes, size_t alignment) -> Bytes {
            if (!address && !bytes) return {};
            require(address >= base + fixed && address <= base + image.size() && !(address % alignment));
            const size_t start = address - base;
            require(bytes <= image.size() - start);
            if (!bytes) return {};
            for (size_t i = 0; i < used; ++i)
                require(separate(start, bytes, sections[i].start, sections[i].bytes));
            sections[used++] = {start, size_t(bytes)};
            return image.subspan(start, bytes);
        };
        sh = resolve(get<uint64_t>(image, 32), image[92] * 8u, 4);
        cx = resolve(get<uint64_t>(image, 24), image[91] * 8u, 4);
        specials = resolve(get<uint64_t>(image, 40), get<uint16_t>(image, 88), 4);
        inputs = resolve(get<uint64_t>(image, 48), get<uint32_t>(image, 80) * 4ull, 4);
        outputs = resolve(get<uint64_t>(image, 56), get<uint16_t>(image, 86) * 4u, 4);
        if (const auto address = get<uint64_t>(image, 8)) {
            user = resolve(address, 56, 8);
            for (size_t i = 0; i < arrays.size(); ++i)
                arrays[i] = resolve(get<uint64_t>(user, 8*i), get<uint16_t>(user, 44+2*i) * 2u, 2);
        }
    }

    size_t reg(uint32_t offset) const {
        size_t pos = sh.size();
        for (size_t i = 0; i < sh.size(); i += 8) {
            if (get<uint32_t>(sh, i) != offset) continue;
            require(pos == sh.size());
            pos = i;
        }
        require(pos < sh.size());
        return pos;
    }
    uint32_t value(uint32_t offset) const { return get<uint32_t>(sh, reg(offset) + 4); }
    uint64_t entry(uint32_t lo) const {
        require(reg(lo+1) == reg(lo) + 8);
        return (uint64_t(value(lo)) << 8) | (uint64_t(value(lo+1) & 255) << 40);
    }
};
}

// AnyPS5 ShaderFusion.cpp ComputeGeometryLayout / BuildFusedProgram.
// Return the complete registered image, before the caller copies its SH
// table to guest scratch. Code storage and header storage may be separate.
inline std::vector<uint8_t> fused_geometry_header(std::span<const uint8_t> front, uint64_t front_address,
        std::span<const uint8_t> back, uint64_t back_address, uint64_t header_address,
        uint64_t code_address, uint32_t code_bytes, size_t back_offset) {
    using namespace fused_header_detail;
    static_assert(std::endian::native == std::endian::little);
    const Half first(front, front_address, 4), last(back, back_address, 6);
    require(!((get<uint32_t>(first.specials, 12) ^ get<uint32_t>(last.specials, 12)) & (1u << 22)));
    require(header_address && !(header_address % 8) && header_address <= limit - fixed &&
            code_address && !(code_address % 256) && code_bytes <= max_code &&
            code_address <= limit - code_bytes && !(back_offset % 256) && back_offset <= code_bytes);
    const auto constants = get<uint32_t>(front, 72) * 16ull;
    require(constants <= first.size && back_offset <= ((first.size - constants + 255) & ~255ull));
    const auto tail = constants ? ((last.size + 15u) & ~15u) + constants : last.size;
    require(code_bytes - back_offset == tail);
    // GsBack already has a relocated GS pair, while its ES pair is a
    // relative program offset until the image becomes a complete GS.
    const auto gs = last.entry(0x88), es = last.entry(0xc8);
    require(gs >= last.code && gs - last.code < last.size && (!es || es < back_offset));
    const auto resources = fuse_geometry_resources(first.value(0x8a), first.value(0x8b),
                                                    last.value(0x8a), last.value(0x8b));
    std::vector<uint8_t> image(back.begin(), back.begin() + fixed);
    auto put = [&](size_t pos, auto value) {
        require(pos <= image.size() && sizeof(value) <= image.size() - pos);
        std::memcpy(image.data() + pos, &value, sizeof(value));
    };
    auto append = [&](size_t field, Bytes bytes, size_t alignment) {
        const size_t start = (image.size() + alignment - 1) & ~(alignment - 1);
        require(start <= max_header && bytes.size() <= max_header - start &&
                header_address <= limit - start - bytes.size());
        put(field, bytes.empty() ? uint64_t{} : header_address + start);
        image.resize(start);
        if (!bytes.empty()) image.insert(image.end(), bytes.begin(), bytes.end());
        return start;
    };
    const auto sh = append(32, last.sh, 4);
    append(24, last.cx, 4);
    append(40, last.specials, 4);
    append(48, first.inputs, 4);
    append(56, last.outputs, 4);
    const auto user = append(8, last.user, 8);
    if (!last.user.empty())
        for (size_t i = 0; i < last.arrays.size(); ++i)
            append(user + i*8, last.arrays[i], 2);
    require(separate(header_address, image.size(), code_address, code_bytes));
    put(16, code_address);
    put(64, uint32_t(image.size()));
    put(68, code_bytes);
    put(80, get<uint32_t>(front, 80));
    put(84, std::max(get<uint16_t>(front, 84), get<uint16_t>(back, 84)));
    image[90] = 2;
    auto patch = [&](uint32_t lo, uint64_t address) {
        const auto pos = sh + last.reg(lo);
        put(pos + 4, uint32_t(address >> 8));
        put(pos + 12, (last.value(lo + 1) & 0xffffff00u) | uint32_t(address >> 40));
    };
    patch(0x88, code_address + back_offset);
    patch(0xc8, code_address + es);
    put(sh + last.reg(0x8a) + 4, resources[0]);
    put(sh + last.reg(0x8b) + 4, resources[1]);
    return image;
}
}
