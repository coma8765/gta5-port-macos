#pragma once

#include "gpu/dcc.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/linear_color.hpp"
#include "gpu/shader/graphics_users.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
enum class IndexedSurfaceFormat { bgra8_unorm, rgb10a2_unorm };

namespace indexed_surface_detail {
// AnyPS5 7251c7a8 Graphics/shaders/TextureDetile.comp, standardOffset
// and standard64Extra. Thin SW_64KB_S, four bytes per element. In a
// 128x128 block, byte address bits 2..15 select x0 x1 y0 y1 y2 x2
// y3 x3 y4 x4 y5 x5 y6 x6. Single-level images have no mip tail.
inline std::size_t standard_offset(Word width, Word x, Word y) {
    const auto block = std::size_t(y / 128) * ((width + 127) / 128) + x / 128;
    Word offset = ((x & 3u) << 2) | ((y & 7u) << 4);
    for (unsigned i = 0; i < 5; ++i) offset |= ((x >> (2 + i)) & 1u) << (7 + 2*i);
    for (unsigned i = 0; i < 4; ++i) offset |= ((y >> (3 + i)) & 1u) << (8 + 2*i);
    return block * 65536 + offset;
}
}

// Input snapshots must describe the current ordered contents, including
// any earlier writes. The returned image owns tightly packed Metal rows.
class IndexedSurface {
public:
    const Address address;
    const Word width, height;
    const IndexedSurfaceFormat format;
    const std::size_t bytes;
    const Address key_address;
    const std::size_t key_bytes;
    const bool target;
    std::vector<uint8_t> linear;

private:
    // Preserve the materialized inactive texels for DCC target writeback.
    std::optional<DccLayout> dcc;
    std::vector<uint8_t> native;

    IndexedSurface(LinearColor layout, std::span<const Snapshot> memory)
        : address(layout.address), width(layout.width), height(layout.height),
          format(IndexedSurfaceFormat::bgra8_unorm), bytes(layout.bytes),
          key_address(0), key_bytes(0), target(true) {
        const auto data = resource_range(address, bytes, memory);
        linear.assign(data.begin(), data.end());
    }

    IndexedSurface(TiledSurface layout, std::span<const Snapshot> memory)
        : address(layout.address), width(layout.width), height(layout.height),
          format(IndexedSurfaceFormat::bgra8_unorm), bytes(layout.size),
          key_address(0), key_bytes(0), target(false) {
        const auto data = resource_range(address, bytes, memory);
        detile(data, [&](Word x, Word y) {
            return indexed_surface_detail::standard_offset(width, x, y);
        });
    }

    IndexedSurface(DccLayout layout, std::span<const Snapshot> memory)
        : address(layout.address), width(layout.width), height(layout.height),
          format(IndexedSurfaceFormat::rgb10a2_unorm), bytes(layout.bytes),
          key_address(layout.key_address), key_bytes(layout.key_bytes), target(layout.render_target),
          dcc(layout) {
        const auto keys = resource_range(key_address, key_bytes, memory);
        const auto color = resource_range(address, bytes, memory);
        auto data = dcc_materialize_color(layout, {key_address, keys}, {address, color});
        const auto tiles = color_tiles(address, width, height, TiledPixelFormat::rgb10a2_unorm);
        detile(data, [&](Word x, Word y) { return guest_surface_offset(tiles, x, y); });
        if (target) native = std::move(data);
    }

    void detile(std::span<const uint8_t> data, auto&& offset) {
        linear.resize(std::size_t(width) * height * 4);
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x)
                std::memcpy(linear.data() + (std::size_t(y) * width + x) * 4,
                            data.data() + offset(x,y), 4);
    }

    friend IndexedSurface indexed_target(const IndexedDrawStep&, std::span<const Snapshot>, Word);
    friend IndexedSurface indexed_texture(std::span<const Word,8>, std::span<const Snapshot>);
    friend std::vector<Resource> indexed_writeback(const IndexedSurface&, std::span<const uint8_t>);
};

inline IndexedSurface indexed_target(const IndexedDrawStep& draw, std::span<const Snapshot> memory,
                                     Word slot = 0) try {
    if (slot >= 8) throw Error{"invalid_indexed_target_slot", 0};
    auto get = [&](Word reg) { return register_value(draw.registers, 0xa000 + reg); };
    const auto info = get(0x31c + 15 * slot);
    if (info == 0x8828) return {linear_bgra_target_from_cx(get, slot), memory};
    if (info == 0x10008024) return {dcc_target_layout_from_cx(get, slot), memory};
    throw Error{"unsupported_indexed_target", 0};
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline IndexedSurface indexed_texture(std::span<const Word,8> d, std::span<const Snapshot> memory) {
    if (d[3] == 0x91b00fac) return {dcc_sampled_layout(d), memory};
    if ((d[1] & ~0xc00000ffu) != (56u << 20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0x90900f2e || d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_texture", 0};
    // BGRA selectors are carried by the host format. color_tiles supplies
    // the common 32-bit 64 KiB block extent only, not the R_X equation.
    const auto tiles = rgba_tiles((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
                                  1 + (d[1] >> 30) + ((d[2] & 4095) << 2), 1 + (d[2] >> 14));
    return {tiles, memory};
}

// Only for shader bindings proven to use a direct T# at fragment s[0:7].
inline IndexedSurface indexed_texture(const IndexedDrawStep& draw, std::span<const Snapshot> memory) try {
    const auto users = graphics_users(draw, false);
    if (users.words.size() < 8) throw Error{"short_indexed_texture_descriptor", 0};
    return indexed_texture(std::span(users.words).first<8>(), memory);
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline bool indexed_surfaces_overlap(const IndexedSurface& a, const IndexedSurface& b) {
    const auto overlaps = [&](Address base, std::size_t size) {
        return size && ((base < b.address + b.bytes && b.address < base + size) ||
            (b.key_bytes && base < b.key_address + b.key_bytes && b.key_address < base + size));
    };
    return overlaps(a.address, a.bytes) || overlaps(a.key_address, a.key_bytes);
}

// Stage both resources together. The caller publishes them atomically only
// once rendering succeeded. No mutation of the input capture or snapshots.
inline std::vector<Resource> indexed_writeback(const IndexedSurface& target, std::span<const uint8_t> linear) {
    if (!target.target || linear.size() != std::size_t(target.width) * target.height * 4)
        throw Error{"invalid_indexed_writeback", 0, target.address, linear.size(), "resource"};
    std::vector<Resource> out;
    if (!target.dcc) {
        out.push_back({target.address, {linear.begin(), linear.end()}});
        return out;
    }
    const auto& layout = *target.dcc;
    const auto tiles = color_tiles(layout.address, layout.width, layout.height, TiledPixelFormat::rgb10a2_unorm);
    auto data = target.native;
    write_guest_surface(tiles, linear, data);
    auto keys = dcc_output_keys(layout, {layout.address, data});
    out.push_back({layout.address, std::move(data)});
    out.push_back({layout.key_address, std::move(keys)});
    return out;
}
}
