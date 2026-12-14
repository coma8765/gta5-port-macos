#pragma once
#include "gpu/buffer_view.hpp"

#include <bit>
#include <cstring>

namespace ps5::gpu {
// The upload checked by Stream 1 (#147, #148) establishes the shape only.
// Keep a copy of both complete V#s and borrow the six interleaved records.
class VertexViews {
    using Descriptors = std::array<std::array<Word, 4>, 2>;
    friend VertexViews resolve_vertex_views(Address, std::span<const Snapshot>);
    VertexViews(Address base, Descriptors descriptors, std::span<const uint8_t> data)
        : address(base), words(descriptors), bytes(data) {}

public:
    const Address address;
    const Descriptors words;
    const std::span<const uint8_t> bytes;

    // Opt in to the generated XYUV contract for one view only. The indexed
    // fetch consumes 16 bytes per record, with no conversion or swizzling.
    std::array<uint8_t, 96> xyuv(std::size_t view) const {
        if (view >= words.size()) throw Error{"invalid_vertex_view", 0, address, 0, "resource"};
        const auto& d = words[view];
        const auto base = address + view * 16;
        if (base % 4) throw Error{"unaligned_buffer", view * 4, base, 0, "resource"};
        if (d[1] & 0xc0000000)
            throw Error{"unsupported_vertex_control", view * 4 + 1, base, 0, "resource"};
        if (d[3] != 0x01014fac)
            throw Error{"unsupported_vertex_control", view * 4 + 3, base, 0, "resource"};
        std::array<uint8_t, 96> packed;
        for (std::size_t i = 0; i < 6; ++i)
            std::copy_n(bytes.data() + i * 32 + view * 16, 16, packed.data() + i * 16);
        return packed;
    }
};

inline VertexViews resolve_vertex_views(Address descriptors, std::span<const Snapshot> resources) {
    static_assert(std::endian::native == std::endian::little);
    constexpr std::size_t size = 32;
    const auto raw = resource_range(descriptors, size, resources);
    // Accept a separately captured descriptor pair only, never an inferred
    // location within a larger block of opaque user data.
    const auto it = std::ranges::find(resources, descriptors, &Snapshot::address);
    if (!descriptors || descriptors % 4 || it == resources.end() || it->data.size() != size)
        throw Error{"invalid_vertex_descriptors", 0, descriptors, size, "resource"};

    VertexViews::Descriptors words;
    static_assert(sizeof(words) == size);
    std::memcpy(words.data(), raw.data(), size);
    auto address = [](const auto& d){ return (Address(d[1] & 0xffff) << 32) | d[0]; };
    const auto base = address(words[0]);
    for (std::size_t i = 0; i < words.size(); ++i) {
        const auto& d = words[i];
        if (!base || address(d) != base + i * 16 || ((d[1] >> 16) & 0x3fff) != 32 || d[2] != 6)
            throw Error{"invalid_vertex_shape", i * 4, descriptors + i * 16, 16, "resource"};
    }
    // Both views share one allocation. The second fetch ends at byte 192,
    // so a full stride after the last second-half fetch is not required.
    return {base, words, resource_range(base, 6 * 32, resources)};
}
}
