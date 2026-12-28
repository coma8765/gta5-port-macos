#pragma once

#include "gpu/indexed_vertex_fetch.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The caller authenticates both shader binaries, decodes the selected
// interval and validates the PS textures and constants.
// The banks include inherited queue scissors and direct index-type writes.
inline uint64_t validate_offscreen_quad(const std::map<uint32_t,uint32_t>& cx,
                                         const std::map<uint32_t,uint32_t>& sh,
                                         const std::map<uint32_t,uint32_t>& uc,
                                         const gpu::DrawPacket& index, auto&& read,
                                         uint32_t width, uint32_t height) {
    static_assert(std::endian::native == std::endian::little);
    using W = uint32_t;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_offscreen_quad");
    };
    auto get = [&](const auto& bank, W reg) {
        const auto found = bank.find(reg);
        require(found != bank.end());
        return found->second;
    };
    auto c = [&](W reg) { return get(cx, reg); };
    auto s = [&](W reg) { return get(sh, reg); };
    auto pointer = [&](W reg) { return s(reg) | (uint64_t(s(reg + 1)) << 32); };

    // AnyPS5 7251c7a8 Graphics/src/{State,ColorTargetLayout}.cpp.
    // Linear R16G16_SFLOAT, one sample, no compression or masks. Match
    // CB_COLOR0_ATTRIB2 to mip zero. Full 128x128 tiles have no padding.
    const W dims = c(0x3b0);
    require(!(dims >> 28) && width == 1 + (dims >> 14) && height == 1 + (dims & 0x3fff));
    require(width >= 128 && height >= 128 && std::has_single_bit(width) && std::has_single_bit(height));
    require(c(0x390) < 256 && !c(0x31b) && c(0x31c) == 0x40714 && !c(0x31d) &&
            c(0x31e) == 0x48 && c(0x3b8) == 0x4dc00000);
    const auto target = (uint64_t(c(0x318)) << 8) | (uint64_t(c(0x390)) << 40);
    constexpr uint64_t end = uint64_t{1} << 48;
    const uint64_t bytes = uint64_t(width) * height * 4;
    require(target && target <= end - bytes && !c(0x31f) && !c(0x398) &&
            !c(0x321) && !c(0x3a0) && !c(0x325) && !c(0x3a8) && !c(0x323) && !c(0x324));
    // Only slot zero, no blending, depth/stencil tests, culling or restart.
    require(c(0x8e) == 15 && c(0x8f) == 15 && c(0x1e0) == 0x20010001 &&
            !c(0x200) && !c(0x201) && c(0x203) == 0x10 && c(0x204) == 0x1080000 &&
            c(0x205) == 0x240 && !c(0x207) && c(0x292) == 2 && !c(0x2f8));
    require(get(uc,0x242) == 4 && !get(uc,0x24a) && !get(uc,0x262));
    // Exactly one interpolated attribute, XY linear center, compressed MRT0.
    require(!c(0x191) && c(0x1b3) == 0x20 && c(0x1b4) == 0x20 &&
            c(0x1b6) == 1 && c(0x1b8) == 0x1000000 && c(0x1c2) == 1 &&
            c(0x1c3) == 4 && !c(0x1c4) && c(0x1c5) == 4);
    require(s(0x8a) == 0x622c00c2 && s(0x8b) == 0x30010 &&
            s(0xa) == 0x22c0141 && s(0xb) == 0x3c);
    const W extent = (height << 16) | width;
    require(!c(0xc) && c(0xd) == extent && !c(0x94) && c(0x95) == extent && !c(0x80));
    for (W reg : {0x81u, 0x90u}) {
        const W br = c(reg+1);
        require(!(c(reg) & 0x7fffffffu) && !(br & 0x80008000u) &&
                (br & 0x7fffu) >= width && (br >> 16) >= height);
    }
    const float w = float(width), h = float(height);
    const std::array viewport{w*0.5f,w*0.5f,-h*0.5f,h*0.5f,1.f,0.f};
    for (W i = 0; i < viewport.size(); ++i)
        require(c(0x10f+i) == std::bit_cast<W>(viewport[i]));

    auto fetch = [&]<typename T>(uint64_t address, T& result) {
        require(address && address <= end - sizeof(T) && !(address % alignof(T)) &&
                (address + sizeof(T) <= target || address >= target + bytes));
        const auto owned = read(address, sizeof(T));
        require(owned.size() == sizeof(T));
        std::memcpy(&result, owned.data(), sizeof(T));
    };
    // Only this evaluator needs a full quad. Prove its exact geometry
    // using the selected bytes, including any nonzero first index.
    constexpr std::array<W,6> corners{0,1,2,2,1,3};
    require(index.instances == 1 && index.count == corners.size() &&
            !index.automatic && !index.predicated && !index.initiator);
    auto check_indices = [&]<class T>() {
        std::array<T,corners.size()> selected{};
        require(index.width == sizeof(T) && index.bytes == sizeof(selected));
        fetch(index.address, selected);
        for (size_t i = 0; i < selected.size(); ++i) require(selected[i] == corners[i]);
    };
    switch (get(uc,0x243)) {
    case 0x400: check_indices.template operator()<uint16_t>(); break;
    case 0x401: check_indices.template operator()<uint32_t>(); break;
    case 0x402: check_indices.template operator()<uint8_t>(); break;
    default: require(false);
    }

    // VS reads three float4s. Power-of-two dimensions and reciprocals
    // cancel exactly before mapping to clip space. UV passes through.
    require((s(0x8d) >> 16) == 16 && s(0x8e) == 3 && s(0x8f) == 0x4dfac);
    std::array<W,12> constants{};
    fetch(pointer(0x8c) & (end-1), constants);
    constexpr W one = 0x3f800000;
    const std::array<float,12> transform{w,h,0,0,1,1,0,0,1.f/w,1.f/h,1,1};
    require(constants == std::bit_cast<decltype(constants)>(transform));
    // The verified VS reads two consecutive selectors. Each independently
    // selects a V# and an offset. Only bit 26 selects instance indexing.
    std::array<W,2> metadata{};
    fetch(pointer(0x92), metadata);
    const auto table = pointer(0x90);
    require(table && table < end);
    W previous = 32;
    std::array<W,4> buffer{};
    for (W attr : metadata) {
        require(!(attr & (1u << 26)));
        const W slot = attr & 31;
        if (slot != previous) fetch(table + 16 * slot, buffer);
        previous = slot;
        // Reader::format selects the original V# when the seven format
        // bits are zero, regardless of the component selector bits.
        if (!((attr >> 7) & 127)) attr &= ~(3u << 5);
        gpu::IndexedVertexFetch view{};
        try {
            view = gpu::decode_indexed_vertex_fetch(attr,buffer,0,3,1,0);
        } catch (const gpu::Error&) {
            throw std::runtime_error("unsupported_offscreen_quad");
        }
        // BUFFER_LOAD_FORMAT_XY consumes exactly two float32 lanes from
        // RG32F, RGB32F or RGBA32F. The decoder bounds the full format.
        const W format = view.descriptor[3];
        require(format == 0x4022c || format == 0x4a3ac || format == 0x4dfac);
        for (W i = 0; i < 4; ++i) {
            const std::array<W,2> corner{i & 1 ? 0u : one, i & 2 ? 0u : one};
            std::array<W,2> xy{};
            fetch(view.address + i*view.stride, xy);
            require(xy == corner);
        }
    }
    return target;
}
}
