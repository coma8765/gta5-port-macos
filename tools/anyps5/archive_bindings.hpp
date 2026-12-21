#pragma once
#include "gpu/scalar_views.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace archive_graphics {
// S_BUFFER_LOAD from a direct, four-SGPR V#. Offset and width are bytes.
// The caller supplies the contiguous initialized stage user-data prefix.
struct Read { unsigned sgpr, offset, bytes; };
struct Bound { unsigned slot; std::span<const uint8_t> data; };

struct MetalStage {
    std::string source;
    std::vector<Read> reads;
};

// Keep snapshot storage alive and unchanged until Metal has consumed it.
// Bind each descriptor once at its SGPR base. Retain the prefix because the
// translated load uses its original byte offset relative to the descriptor.
inline std::vector<Bound> bind(std::span<const Read> reads,
                               std::span<const uint32_t> user_data,
                               std::span<const ps5::gpu::Snapshot> memory) {
    using namespace ps5::gpu;
    constexpr unsigned user_words = 32;
    std::array<std::size_t, user_words> ends{};
    for (const auto [slot, offset, bytes] : reads) {
        if (slot % 2 || slot > user_words - 4 || slot + 4 > user_data.size())
            throw Error{"invalid_scalar_descriptor_slot", slot, 0, 0, "resource"};
        const auto descriptor = user_data.subspan(slot, 4);
        const Float4Buffer view(descriptor, descriptor[2]);
        if (bytes != 4 && bytes != 8 && bytes != 16 && bytes != 32 && bytes != 64)
            throw Error{"invalid_scalar_load_width", slot, view.address(), bytes, "resource"};
        if (offset % 4)
            throw Error{"unaligned_buffer", slot, view.address()+offset, bytes, "resource"};
        if (offset > view.size_bytes() || bytes > view.size_bytes()-offset)
            throw Error{"buffer_bounds", slot, view.address(), bytes, "resource"};
        ends[slot] = std::max(ends[slot], std::size_t(offset)+bytes);
    }

    std::vector<Bound> bindings;
    for (unsigned slot = 0; slot < user_words; ++slot) {
        if (!ends[slot]) continue;
        const Float4Buffer view(user_data.subspan(slot, 4), user_data[slot+2]);
        bindings.push_back({slot, resource_range(view.address(), ends[slot], memory)});
    }
    return bindings;
}
}
