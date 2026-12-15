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
    friend BufferView resolve_vertex_attributes(std::span<const Word>, std::span<const Snapshot>, Word, Word);
    VertexViews(Address base, Descriptors descriptors, std::span<const uint8_t> data)
        : address(base), words(descriptors), bytes(data) {}

    static VertexViews resolve(const Descriptors& words, std::span<const Snapshot> resources,
                               Address descriptors, Word count, Word first = 0) {
        // The stream advertises the unrounded allocation capacity, while
        // DRAW_INDEX_AUTO selects a bounded range of complete records.
        constexpr Word stream_capacity = 300 * 8192 / 32;
        if (!typed_vertex_range(count, first))
            throw Error{"invalid_vertex_shape", 0, descriptors, 0, "resource"};
        const Word capacity = count == 6 ? 6 : stream_capacity;
        auto address = [](const auto& d){ return (Address(d[1] & 0xffff) << 32) | d[0]; };
        const auto base = address(words[0]);
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto& d = words[i];
            if (!base || address(d) != base + i * 16 || ((d[1] >> 16) & 0x3fff) != 32 || d[2] != capacity)
                throw Error{"invalid_vertex_shape", i * 4, descriptors ? descriptors + i * 16 : 0, 16, "resource"};
        }
        // Validate address arithmetic for the advertised allocation without
        // requiring inactive records to be present in the capture.
        check_resource_range(base, capacity * 32);
        if (first > capacity || count > capacity - first)
            throw Error{"invalid_vertex_shape", 0, descriptors, 0, "resource"};
        const Address start = base + Address(first) * 32;
        return {start, words, resource_range(start, count * 32, resources)};
    }

    void check_attributes() const {
        if (address % 4) throw Error{"unaligned_buffer", 0, address, 0, "resource"};
        // GFX10 formats 77 (32_32_32_32_FLOAT) and 56 (8_8_8_8_UNORM).
        // Require the complete descriptor control words and linear addressing.
        constexpr Word controls[]{0x0004dfac, 0x00038fac};
        for (std::size_t i = 0; i < words.size(); ++i) {
            if (words[i][1] & 0xc0000000)
                throw Error{"unsupported_vertex_control", i * 4 + 1, address + i * 16, 0, "resource"};
            if (words[i][3] != controls[i])
                throw Error{"unsupported_vertex_control", i * 4 + 3, address + i * 16, 0, "resource"};
        }
    }

public:
    const Address address;
    const Descriptors words;
    const std::span<const uint8_t> bytes;

    // Six records for a packed Metal upload. Preserve all float bits and the
    // four normalized channel bytes. The last twelve bytes are not fetched.
    std::array<uint8_t, 120> attributes() const {
        check_attributes();
        std::array<uint8_t, 120> packed;
        for (std::size_t i = 0; i < 6; ++i)
            std::copy_n(bytes.data() + i * 32, 20, packed.data() + i * 20);
        return packed;
    }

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
    return VertexViews::resolve(words, resources, descriptors, 6);
}

// Direct SH bindings supply the two V#s. Expose only the active range
// so execution can resolve current writer versions for the fetched fields.
inline BufferView resolve_vertex_attributes(std::span<const Word> eight_words,
                                            std::span<const Snapshot> resources, Word count = 6,
                                            Word first = 0) {
    if (eight_words.size() != 8)
        throw Error{"invalid_vertex_descriptors", 0, 0, eight_words.size_bytes(), "resource"};
    VertexViews::Descriptors words;
    std::memcpy(words.data(), eight_words.data(), sizeof(words));
    const auto pair = VertexViews::resolve(words, resources, 0, count, first);
    pair.check_attributes();
    return {pair.address, 32, count, pair.bytes};
}
}
