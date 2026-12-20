#pragma once
#include "gpu/commands.hpp"
#include <algorithm>

namespace ps5::gpu {
// The view borrows one contiguous snapshot. Keep its storage alive until
// the consumer has copied the bytes or finished using them.
struct BufferView {
    Address address;
    Word stride;
    Word records;
    std::span<const uint8_t> bytes;
};

inline void check_resource_range(Address base, Address size) {
    constexpr Address limit = Address{1} << 48;
    if (!size || base >= limit || size > limit - base || size > SIZE_MAX)
        throw Error{"buffer_overflow", 0, base, 0, "resource"};
}

// A resource must resolve to one unambiguous allocation. Adjacent snapshots
// do not establish allocation identity or ownership across their boundary.
inline std::span<const uint8_t> find_resource_range(Address base, Address size,
                                                std::span<const Snapshot> resources) {
    check_resource_range(base, size);
    // A complete view plus a partial alias would make the data dependent on
    // snapshot order. Reject ambiguity even if the complete view comes first.
    std::span<const uint8_t> bytes;
    std::size_t intersections = 0;
    for (const auto& [address, data] : resources) {
        if (data.empty()) continue;
        if (data.size() - 1 > UINT64_MAX - address)
            throw Error{"range_overflow", 0, address, data.size(), "resource"};
        const Address last = address + (data.size() - 1);
        if (last < base || address >= base + size) continue;
        ++intersections;
        if (address <= base && last >= base + size - 1)
            bytes = data.subspan(base - address, size);
    }
    if (!bytes.empty() && intersections > 1) throw Error{"overlapping_snapshot", 0, base, bytes.size(), "resource"};
    return bytes;
}

inline std::span<const uint8_t> resource_range(Address base, Address size,
                                                std::span<const Snapshot> resources) {
    const auto bytes = find_resource_range(base, size, resources);
    if (bytes.empty()) throw Error{"missing_range", 0, base, std::size_t(size), "resource"};
    return bytes;
}

struct BufferExtent {
    Address address;
    Word stride;
    Word records;
    std::size_t size;
};

// AMD RDNA 2 ISA, §§8.1.5/8.1.8 (table 37) and the buffer/image format table.
// https://www.amd.com/content/dam/amd/en/documents/radeon-tech-docs/instruction-set-architectures/rdna2-shader-instruction-set-architecture.pdf
// Indexed MUBUF DWORD, zero offset, one access per consecutive lane from 0.
// Errors use descriptor-relative word offsets.
inline BufferExtent describe_buffer(std::span<const Word> descriptor, Word lanes) {
    if (descriptor.size() != 4)
        throw Error{"invalid_buffer_descriptor", std::min<std::size_t>(4, descriptor.size()), 0, 0, "resource"};
    const Address base = descriptor[0] | (Address(descriptor[1] & 0xffff) << 32);
    if (base % 4) throw Error{"unaligned_buffer", 0, base, 0, "resource"};
    const Word stride = descriptor[1] >> 16;
    // Both swizzle bits must be zero. Stride zero denotes a byte count.
    if (!stride || stride >= 0x4000 || stride % 4)
        throw Error{"unsupported_buffer_stride", 1, base, 0, "resource"};
    const Word records = descriptor[2];
    if (!lanes || lanes > records) throw Error{"buffer_bounds", 2, base, 0, "resource"};

    // RGBA selectors, 32_UINT, resource level 1, structured bounds check.
    // Require a canonical encoding even for fields ignored by DWORD.
    constexpr Word control = 0xfac | (20 << 12) | (1 << 24);
    if (descriptor[3] != control) throw Error{"unsupported_buffer_control", 3, base, 0, "resource"};

    const Address size = Address(stride) * records;
    check_resource_range(base, size);
    return {base, stride, records, std::size_t(size)};
}

inline BufferView resolve_buffer(std::span<const Word> descriptor,
                                 std::span<const Snapshot> resources, Word lanes) {
    const auto [base, stride, records, size] = describe_buffer(descriptor, lanes);
    return {base, stride, records, resource_range(base, size, resources)};
}
}
