#pragma once
#include "gpu/submission.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace ps5::gpu {
inline constexpr size_t indexed_range_count_limit = 4096;
inline constexpr size_t indexed_range_payload_limit = 128u << 20;
inline constexpr size_t indexed_ranges_limit = indexed_range_payload_limit + 16 + 32 * indexed_range_count_limit;

// Validate the PS5S base capture before extending it with ranges.bin.
// Unresolved records remain diagnostics only and never authorize reads.
inline std::vector<BufferRange> append_indexed_ranges(SubmissionCapture& capture, std::span<const uint8_t> data) {
    auto require = [](bool ok, const char* reason) {
        if (!ok) throw Error{reason, 0, 0, 0, "stream"};
    };
    require(data.size() <= indexed_ranges_limit, "invalid_capture_file_size");
    auto next = [&] {
        require(data.size() >= 8, "truncated_capture_range");
        uint64_t n{};
        for (int i = 0; i < 8; ++i) n |= uint64_t(data[i]) << (8*i);
        data = data.subspan(8);
        return n;
    };
    const auto count = next(), missing = next();
    require(count <= indexed_range_count_limit && missing <= indexed_range_count_limit, "too_many_capture_ranges");
    std::map<Address, Address> occupied;
    auto insert = [&](Address start, size_t size) {
        if (!size) return;
        require(size-1 <= UINT64_MAX-start, "capture_range_overflow");
        auto end = start + (size-1);
        auto it = occupied.lower_bound(start);
        require((it == occupied.end() || it->first > end) &&
                (it == occupied.begin() || std::prev(it)->second < start), "overlapping_capture_ranges");
        occupied.emplace(start, end);
    };
    for (auto* b : {&capture.commands, &capture.vertex, &capture.fragment})
        insert(b->address, b->words.size()*4);
    for (auto& b : capture.resources) insert(b.address, b.bytes.size());
    std::vector<Resource> pending;
    pending.reserve(count);
    size_t remaining = indexed_range_payload_limit;
    for (size_t i = 0; i < count; ++i) {
        auto base = next(), size = next();
        require(size && size <= remaining && size <= data.size(), "invalid_capture_range");
        insert(base, size);
        pending.push_back({base, std::vector<uint8_t>(data.begin(), data.begin()+size)});
        data = data.subspan(size);
        remaining -= size;
    }
    std::vector<BufferRange> unresolved;
    for (size_t i = 0; i < missing; ++i) unresolved.push_back({next(), next()});
    require(data.empty(), "trailing_capture_range");

    // Resource moves cannot throw. Reserve before publishing the first range.
    capture.resources.reserve(capture.resources.size() + pending.size());
    for (auto& r : pending) capture.resources.push_back(std::move(r));
    return unresolved;
}

// Even the child command buffers may live entirely in ranges.bin.
// Hash these framed bytes with both lengths encoded as little-endian uint64_t.
inline std::vector<uint8_t> indexed_identity(std::span<const uint8_t> frame, std::span<const uint8_t> ranges) {
    if (frame.size() > max_submission_bytes || ranges.size() > indexed_ranges_limit)
        throw Error{"invalid_capture_file_size", 0, 0, 0, "stream"};
    std::vector<uint8_t> bytes{'P','S','5','I','1'};
    bytes.reserve(21 + frame.size() + ranges.size());
    auto append = [&](std::span<const uint8_t> part) {
        for (unsigned i = 0; i != 8; ++i) bytes.push_back(uint8_t(uint64_t(part.size()) >> (8*i)));
        bytes.insert(bytes.end(), part.begin(), part.end());
    };
    append(frame);
    append(ranges);
    return bytes;
}

struct IndexedIdentityParts {
    std::span<const uint8_t> frame, ranges;
};

// Borrow the exact hashed bytes. The caller supplies the framing mode and
// owns the storage. PS5S and range payload validation remain separate.
inline IndexedIdentityParts indexed_identity_parts(std::span<const uint8_t> bytes, bool extended) {
    if (!extended) {
        if (bytes.size() > max_submission_bytes)
            throw Error{"invalid_capture_file_size",0,0,0,"stream"};
        return {bytes,{}};
    }
    constexpr uint8_t magic[]{'P','S','5','I','1'};
    if (bytes.size() < sizeof(magic) || !std::equal(bytes.begin(),bytes.begin()+sizeof(magic),magic))
        throw Error{"invalid_indexed_identity",0,0,0,"stream"};
    bytes = bytes.subspan(sizeof(magic));
    auto take = [&](size_t limit) {
        if (bytes.size() < 8) throw Error{"truncated_indexed_identity",0,0,0,"stream"};
        uint64_t size{};
        for (unsigned i = 0; i < 8; ++i) size |= uint64_t(bytes[i]) << (8*i);
        bytes = bytes.subspan(8);
        if (size > limit) throw Error{"invalid_capture_file_size",0,0,0,"stream"};
        if (size > bytes.size()) throw Error{"truncated_indexed_identity",0,0,0,"stream"};
        auto part = bytes.first(size);
        bytes = bytes.subspan(size);
        return part;
    };
    const auto frame = take(max_submission_bytes);
    const auto ranges = take(indexed_ranges_limit);
    if (!bytes.empty()) throw Error{"trailing_indexed_identity",0,0,0,"stream"};
    return {frame,ranges};
}
}
