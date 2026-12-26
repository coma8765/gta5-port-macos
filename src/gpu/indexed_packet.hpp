#pragma once

#include "gpu/commands.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace ps5::gpu {
// The caller selects the byte interval and owns the cumulative queue budget.
// Decode little-endian elements without assuming aligned snapshot storage.
inline std::vector<Word> effective_indices(std::span<const uint8_t> selected,
                                           Word width, Word vertex_base) {
    if (width != 1 && width != 2 && width != 4)
        throw Error{"invalid_index_width", 0};
    if (selected.empty() || selected.size() % width)
        throw Error{"invalid_index_extent", 0};
    const auto count = selected.size() / width;
    if (count > generic_vertex_budget) throw Error{"index_limit", 0};
    std::vector<Word> result(count);
    for (auto& index : result) {
        Word value = selected[0];
        if (width >= 2) value |= Word(selected[1]) << 8;
        if (width == 4) value |= (Word(selected[2]) << 16) | (Word(selected[3]) << 24);
        if (value > UINT32_MAX - vertex_base) throw Error{"index_overflow", 0};
        index = value + vertex_base;
        selected = selected.subspan(width);
    }
    return result;
}

// Offsets are dwords relative to the supplied command span. Capacity, first
// and count are indices. The selected byte range starts at address.
struct IndexedPacket {
    std::size_t draw_offset, next_offset;
    Address base, address;
    Word capacity, first, count, width;
    uint64_t bytes;
    Word instances{1};
    // DRAW_INDEX_AUTO consumes consecutive vertex IDs. There is no
    // guest index allocation, element width or selected byte range.
    bool automatic{};
};

// Decode a self-contained indexed sequence. Never borrow an index
// type or base from an earlier draw. Topology, resource ownership and the
// budget for consuming the selected bytes are checked by the caller.
inline constexpr std::optional<IndexedPacket> decode_indexed_packet(
        std::span<const Word> words, std::size_t at = 0) noexcept {
    constexpr std::size_t length = 15;
    if (at > words.size() || words.size() - at < length) return std::nullopt;
    const auto p = words.subspan(at, length);
    if (p[0] != 0xc0002f00 || !p[1] ||                // NUM_INSTANCES
        p[2] != 0xc0012600 || p[5] != 0xc0001300 ||       // INDEX_BASE, INDEX_BUFFER_SIZE
        p[7] != 0xc0017a00 || p[8] != 0x20000243 ||       // VGT_INDEX_TYPE
        (p[9] != 0x400 && p[9] != 0x401) ||
        p[10] != 0xc0033500 || p[11] != p[13] || p[14])  // DRAW_INDEX_OFFSET_2
        return std::nullopt;

    const Address base = p[3] | (Address(p[4]) << 32);
    const Word width = p[9] == 0x400 ? 2 : 4;
    const Word capacity = p[6], first = p[12], count = p[13];
    constexpr Address limit = Address{1} << 48;
    if (!base || base % width || base > limit - uint64_t(capacity) * width ||
        !count || first > capacity || count > capacity - first)
        return std::nullopt;
    return IndexedPacket{at + 10, at + length, base, base + uint64_t(first) * width,
                         capacity, first, count, width, uint64_t(count) * width, p[1]};
}

// Only queue consumers support automatic draws. Callers that require a
// guest index buffer continue to use decode_indexed_packet exclusively.
inline constexpr std::optional<IndexedPacket> decode_queue_draw_packet(
        std::span<const Word> words, std::size_t at = 0) noexcept {
    if (auto indexed = decode_indexed_packet(words, at)) return indexed;
    constexpr std::size_t length = 8;
    if (at > words.size() || words.size() - at < length) return std::nullopt;
    const auto p = words.subspan(at, length);
    if (p[0] != 0xc0002f00 || !p[1] ||                       // NUM_INSTANCES
        p[2] != 0xc0017a00 || p[3] != 0x20000243 ||           // VGT_INDEX_TYPE
        (p[4] != 0x400 && p[4] != 0x401) ||
        p[5] != 0xc0012d00 || !p[6] || p[7] != 2)            // DRAW_INDEX_AUTO
        return std::nullopt;
    return IndexedPacket{.draw_offset=at+5, .next_offset=at+length,
                         .count=p[6], .instances=p[1], .automatic=true};
}
}
