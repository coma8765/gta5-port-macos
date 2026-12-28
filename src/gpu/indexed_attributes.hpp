#pragma once
#include "gpu/buffer_view.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <span>

namespace ps5::gpu {
enum class AttributeMetadata { strict, scoped_padding };

struct IndexedAttributes {
    Address uniform{}, table{}, metadata{}, stream{}, selected_address{};
    std::size_t selected_bytes{};
    Word stride{}, capacity{}, first{}, last{};
    std::array<Word, 4> offsets{};
    Word stream_id{};
};

// Capture only. The caller supplies effective triangle-list indices and SH
// 0x8c..0x93 for the nonlegacy primitive route (AnyPS5 7251c7a8,
// DrawDecode.cpp:127-132,188). A fetch may replace all earlier snapshots.
template<class Fetch, class Matrix = std::nullptr_t>
IndexedAttributes resolve_indexed_attributes(std::span<const Word> user,
                                             std::span<const Word> indices, Fetch&& fetch,
                                             AttributeMetadata policy = AttributeMetadata::strict,
                                             Matrix matrix = nullptr) {
    static_assert(std::endian::native == std::endian::little);
    if (indices.empty() || indices.size() % 3 || indices.size() > generic_vertex_budget)
        throw Error{"invalid_attribute_indices", 0, 0, indices.size_bytes(), "resource"};
    if (user.size() != 8 || (user[1] >> 16) != 16 || user[2] != 4 || user[3] != 0x4dfac)
        throw Error{"invalid_attribute_uniform", 0, 0, user.size_bytes(), "resource"};

    IndexedAttributes out;
    const auto [minimum, maximum] = std::minmax_element(indices.begin(), indices.end());
    out.first = *minimum;
    out.last = *maximum;
    out.uniform = user[0] | (Address(user[1] & 0xffff) << 32);
    out.table = user[4] | (Address(user[5]) << 32);
    out.metadata = user[6] | (Address(user[7]) << 32);
    auto check = [](Address address, std::size_t bytes) {
        if (!address || address % 4)
            throw Error{"invalid_attribute_address", 0, address, bytes, "resource"};
        check_resource_range(address, bytes);
    };
    check(out.uniform, 64);
    check(out.table, 16);
    check(out.metadata, 16);
    auto read = [&](Address address, std::size_t bytes) {
        const std::span<const uint8_t> data = fetch(address, bytes);
        if (data.size() != bytes)
            throw Error{"missing_range", 0, address, bytes, "resource"};
        return data;
    };
    auto quad = [&](Address address) {
        std::array<Word, 4> words;
        std::memcpy(words.data(), read(address, sizeof(words)).data(), sizeof(words));
        return words;
    };

    // Scalar loads select one V# per attribute via bits 0..4. Only the
    // shared, per-vertex stream is qualified. Bits 5..6 choose component
    // selectors, 7..13 the format, 14..25 the byte offset. Bit 26 would
    // switch to per-instance indexing. The scoped vertex programs extract
    // just one bit at 26 (S_BFE_U32 0x1001a), leaving 27..31 unused.
    const Word forbidden = policy == AttributeMetadata::scoped_padding ? (1u << 26) : 0xfc000000u;
    const auto meta = quad(out.metadata);
    constexpr Word formats[]{77, 64, 64, 56}; // float4, float2, float2, unorm8x4
    constexpr Word selectors[]{3, 1, 1, 3};
    constexpr Word offsets[]{0, 16, 24, 32};
    out.stream_id = meta[0] & 31;
    for (std::size_t i = 0; i < meta.size(); ++i) {
        out.offsets[i] = (meta[i] >> 14) & 4095;
        if ((meta[i] & 31) != out.stream_id || ((meta[i] >> 5) & 3) != selectors[i] ||
            ((meta[i] >> 7) & 127) != formats[i] || out.offsets[i] != offsets[i] || (meta[i] & forbidden))
            throw Error{"invalid_attribute_metadata", i, out.metadata, 16, "resource"};
    }

    const Address descriptor = out.table + 16 * out.stream_id;
    check(descriptor, 16);
    const auto v = quad(descriptor);
    out.stream = v[0] | (Address(v[1] & 0xffff) << 32);
    out.stride = v[1] >> 16;
    out.capacity = v[2];
    if (out.stride != 40 || v[3] != 0x5204 || out.last >= out.capacity)
        throw Error{"invalid_attribute_stream", 0, descriptor, 16, "resource"};
    check(out.stream, Address(out.capacity) * out.stride);
    out.selected_address = out.stream + Address(out.first) * out.stride;
    out.selected_bytes = (Address(out.last) - out.first + 1) * out.stride;
    check(out.selected_address, out.selected_bytes);
    if constexpr (std::is_same_v<Matrix,std::nullptr_t>) read(out.uniform, 64);
    else if (matrix(out.uniform).size() != 64)
        throw Error{"missing_range", 0, out.uniform, 64, "resource"};
    read(out.selected_address, out.selected_bytes);
    return out;
}
}
