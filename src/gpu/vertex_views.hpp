#pragma once
#include "gpu/vertex_range.hpp"

#include <bit>
#include <cstring>

namespace ps5::gpu {
// The upload checked by Stream 1 (#147, #148) establishes the shape only.
// Keep a copy of both complete V#s and borrow the six interleaved records.
class VertexViews {
    using Descriptors = std::array<std::array<Word, 4>, 2>;
    friend VertexViews resolve_vertex_views(Address, std::span<const Snapshot>);
    friend BufferView resolve_vertex_attributes(std::span<const Word>, std::span<const Snapshot>, Word, Word,
                                                FramePolicy);
    VertexViews(Address base, Descriptors descriptors, std::span<const uint8_t> data)
        : address(base), words(descriptors), bytes(data) {}

    static VertexViews resolve(const Descriptors& words, std::span<const Snapshot> resources,
                               Address descriptors, Word count, Word first = 0,
                               FramePolicy policy = FramePolicy::profiled) {
        std::array<Word, 8> flat{};
        std::copy(words[0].begin(), words[0].end(), flat.begin());
        std::copy(words[1].begin(), words[1].end(), flat.begin() + 4);
        const auto plan = plan_vertex_range(flat, count, first, policy, descriptors);
        return {plan.selected_address, words, resource_range(plan.selected_address, plan.selected_bytes, resources)};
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
    return VertexViews::resolve(words, resources, descriptors, 6, 0, FramePolicy::profiled);
}

// Direct SH bindings supply the two V#s. Expose only the active range
// so execution can resolve current writer versions for the fetched fields.
inline BufferView resolve_vertex_attributes(std::span<const Word> eight_words,
                                            std::span<const Snapshot> resources, Word count = 6,
                                            Word first = 0,
                                            FramePolicy policy = FramePolicy::profiled) {
    if (eight_words.size() != 8)
        throw Error{"invalid_vertex_descriptors", 0, 0, eight_words.size_bytes(), "resource"};
    VertexViews::Descriptors words;
    std::memcpy(words.data(), eight_words.data(), sizeof(words));
    const auto pair = VertexViews::resolve(words, resources, 0, count, first, policy);
    pair.check_attributes();
    return {pair.address, 32, count, pair.bytes};
}
}
