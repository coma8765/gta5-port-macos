#pragma once

#include "gpu/indexed_queue.hpp"
#include "gpu/tiled.hpp"
#include <cstring>

namespace ps5::gpu {
// AnyPS5 7251c7a8 Graphics/src/{GuestTextureResource,State,DccMetadata}.cpp.
// One pipe-aligned R64KBX surface, one slice, one mip, packed RGB10A2
// UNORM with alpha in the high bits. The geometry decoders check that ABI.
class DccLayout {
    static std::size_t key_count(TiledSurface surface) {
        // DccKeyCount: one key per 256 color bytes, rounded out to complete
        // 512x512 metadata blocks on both axes for four-byte elements.
        const std::size_t columns = (surface.width + 511) / 512;
        const std::size_t rows = (surface.height + 511) / 512;
        return std::max(surface.size / 256, columns * rows * 4096);
    }

    DccLayout(TiledSurface surface, Address keys, bool target)
        : address(surface.address), bytes(surface.size), key_address(keys),
          key_bytes(key_count(surface)), width(surface.width), height(surface.height),
          render_target(target) {
        check_resource_range(keys, key_bytes);
        if (!keys || (keys < address + bytes && address < keys + key_bytes))
            throw Error{"invalid_dcc_range", 0, keys, key_bytes, "resource"};
    }

    friend DccLayout dcc_sampled_layout(std::span<const Word,8>);
    template<class Get> friend DccLayout dcc_target_layout_from_cx(Get&&, Word);

public:
    const Address address;
    const std::size_t bytes;
    const Address key_address;
    const std::size_t key_bytes;
    const Word width, height;
    const bool render_target;
};

inline DccLayout dcc_sampled_layout(std::span<const Word,8> image) {
    const auto surface = packed_dcc_image_geometry(image);
    // T# META_DATA_ADDRESS is a 40-bit address in 256-byte units.
    const Address keys = (Address(image[7]) << 16) | (Address(image[6] >> 24) << 8);
    return {surface, keys, false};
}

// get(relative CX offset) returns optional<Word>. Even a zero extension
// must come from actual register state.
template<class Get>
inline DccLayout dcc_target_layout_from_cx(Get&& get, Word slot) {
    if (slot >= 8) throw Error{"invalid_dcc_slot", 0};
    const auto surface = packed_dcc_target_from_cx(get, slot);
    const auto low = get(0x325 + slot * 0xf);
    const auto high = get(0x3a8 + slot);
    if (!low || !high || *high > 255) throw Error{"invalid_dcc_address", 0};
    return {surface, (Address(*high) << 40) | (Address(*low) << 8), true};
}

template<class Get>
inline DccLayout dcc_target_layout_from_cx(Get&& get) {
    return dcc_target_layout_from_cx(get, 0);
}

inline DccLayout dcc_target_layout(const IndexedDrawStep& draw, Word slot = 0) try {
    return dcc_target_layout_from_cx([&](Word reg) {
        return register_value(draw.registers, 0xa000 + reg);
    }, slot);
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

namespace dcc_detail {
inline uint8_t uniform_key(const DccLayout& layout, Snapshot keys) {
    if (keys.address != layout.key_address || keys.data.size() != layout.key_bytes)
        throw Error{"invalid_dcc_snapshot", 0, keys.address, keys.data.size(), "resource"};
    const auto key = keys.data.front();
    if (!std::ranges::all_of(keys.data, [key](auto byte) { return byte == key; }))
        throw Error{"mixed_dcc_keys", 0, keys.address, keys.data.size(), "resource"};
    return key;
}

inline std::optional<Word> clear_texel(uint8_t key, Snapshot keys) {
    if (key == 0xff) return std::nullopt;
    if (key & 0x3f) throw Error{"unsupported_dcc_key", 0, keys.address, keys.data.size(), "resource"};
    const float rgb = (key & 0x80) ? 1.f : 0.f;
    return pack_rgb10a2({rgb, rgb, rgb, (key & 0x40) ? 1.f : 0.f});
}
}

// ByteKeys / FillDccClear. The caller supplies owned, current metadata
// after pending writes. Only an all-FF result authorizes reading raw color.
// Mixed, register-based and per-block clears require additional evidence.
inline std::optional<Word> dcc_clear_texel(const DccLayout& layout, Snapshot keys) {
    return dcc_detail::clear_texel(dcc_detail::uniform_key(layout, keys), keys);
}

// AnyPS5 DccMetadata.cpp ExpandSingleBlocks. A uniform ClearSingle
// key plane does not imply a uniform color. Each physical 256-byte
// block has its own first texel. Materialize before detiling, including
// color padding, without extending the color span to match key padding.
inline std::vector<uint8_t> dcc_materialize_color(const DccLayout& layout, Snapshot keys,
                                                  Snapshot color) {
    constexpr std::size_t block = 256;
    const auto key = dcc_detail::uniform_key(layout, keys);
    if (color.address != layout.address || color.data.size() != layout.bytes ||
        layout.bytes % block || layout.bytes / block > layout.key_bytes)
        throw Error{"invalid_dcc_color", 0, color.address, color.data.size(), "resource"};
    if (key == 0xff) return {color.data.begin(), color.data.end()};
    std::array<uint8_t, 4> constant{};
    if (key != 0x10) {
        const Word value = *dcc_detail::clear_texel(key, keys);
        for (unsigned i = 0; i < 4; ++i) constant[i] = uint8_t(value >> (8 * i));
    }
    std::vector<uint8_t> result(layout.bytes);
    for (std::size_t i = 0; i < layout.bytes; i += block) {
        auto* dst = result.data() + i;
        std::memcpy(dst, key == 0x10 ? color.data.data() + i : constant.data(), 4);
        for (std::size_t n = 4; n < block; n *= 2) std::memcpy(dst + n, dst, n);
    }
    return result;
}

// MarkDccUncompressed. Call only after successful rendering or explicit
// materialization, including any preserved padding. Stage these keys and
// the exact same guest color allocation in a single ordered publication.
inline std::vector<uint8_t> dcc_output_keys(const DccLayout& layout, Snapshot materialized) {
    if (!layout.render_target || materialized.address != layout.address ||
        materialized.data.size() != layout.bytes)
        throw Error{"invalid_dcc_output", 0, materialized.address, materialized.data.size(), "resource"};
    return std::vector<uint8_t>(layout.key_bytes, 0xff);
}
}
