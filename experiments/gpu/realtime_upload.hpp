#pragma once
#include <cstddef>

namespace ps5::gpu::realtime_detail {
// The first byte fetched is binding + first_vertex * stride. The binding
// itself must be aligned, but the unfetched prefix needs no private storage.
// next is bounded by the 4 MiB arena; the caller checks the final extent.
constexpr std::size_t upload_offset(std::size_t next, std::size_t prefix) {
    constexpr std::size_t alignment = 256;
    const auto minimum = next > prefix ? next - prefix : 0;
    return (minimum + alignment - 1) & ~(alignment - 1);
}
}
