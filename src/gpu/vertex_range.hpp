#pragma once
#include "gpu/buffer_view.hpp"

#include <array>

namespace ps5::gpu {
struct VertexRange {
    std::array<Word, 8> descriptors{};
    Address descriptor_address{};
    Address base{};
    Word capacity{};
    Word first{};
    Word count{};
    Address selected_address{};
    std::size_t selected_bytes{};
};

// Plan the two complete V# descriptors before any vertex bytes are read.
// Profiled mode retains the historical fixed stream contract; generic mode
// trusts only the positive capacity encoded by both canonical descriptors.
inline VertexRange plan_vertex_range(std::span<const Word> words, Word count, Word first,
                                     FramePolicy policy = FramePolicy::profiled,
                                     Address descriptor_address = 0) {
    if (words.size() != 8)
        throw Error{"invalid_vertex_descriptors", 0, descriptor_address, words.size_bytes(), "resource"};
    constexpr Word controls[]{0x0004dfac, 0x00038fac};
    const auto address = [](const Word* d) {
        return Address(d[0]) | (Address(d[1] & 0xffff) << 32);
    };
    const auto base = address(words.data());
    if (!base || (policy == FramePolicy::generic && base % 4) || address(words.data() + 4) != base + 16)
        throw Error{"invalid_vertex_shape", 0, descriptor_address, 0, "resource"};
    const Word capacity = words[2];
    if (!capacity)
        throw Error{"invalid_vertex_shape", 8, descriptor_address, 0, "resource"};
    for (std::size_t i = 0; i != 2; ++i) {
        const auto* d = words.data() + i * 4;
        const bool invalid = policy == FramePolicy::generic
            ? ((d[1] & 0xc0000000u) || (d[1] >> 16) != 32 || d[2] != capacity || d[3] != controls[i])
            : (((d[1] >> 16) & 0x3fffu) != 32 || d[2] != capacity);
        if (invalid)
            throw Error{"invalid_vertex_shape", i * 4, descriptor_address + i * 16, 16, "resource"};
    }
    if (policy == FramePolicy::profiled) {
        constexpr Word stream_capacity = 300 * 8192 / 32;
        if (!typed_vertex_range(count, first) || capacity != (count == 6 ? 6 : stream_capacity))
            throw Error{"invalid_vertex_shape", 0, descriptor_address, 0, "resource"};
    }
    if (!generic_draw_range(count, first) || first > capacity || count > capacity - first)
        throw Error{"invalid_vertex_shape", 0, descriptor_address, 0, "resource"};
    const Address allocation_bytes = Address(capacity) * 32;
    check_resource_range(base, allocation_bytes);
    const Address selected_bytes = Address(count) * 32;
    const Address selected = base + Address(first) * 32;
    check_resource_range(selected, selected_bytes);
    return {std::array<Word, 8>{words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]},
            descriptor_address, base, capacity, first, count, selected, std::size_t(selected_bytes)};
}
}
