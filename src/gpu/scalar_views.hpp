#pragma once
#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
// Linear GFX10.3 V# for float4 constants. Validate the declared extent
// independently of any snapshot so capture can stage just the active loads.
class Float4Buffer {
    static constexpr Address stride = 16;
    Address base;
    Word count;

public:
    Float4Buffer(std::span<const Word> descriptor, Word expected_records) {
        if (descriptor.size() != 4)
            throw Error{"invalid_buffer_descriptor", std::min<std::size_t>(4, descriptor.size()),
                        0, 0, "resource"};
        base = descriptor[0] | (Address(descriptor[1] & 0xffff) << 32);
        if (!base) throw Error{"invalid_buffer_descriptor", 0, base, 0, "resource"};
        if (base % sizeof(Word)) throw Error{"unaligned_buffer", 0, base, 0, "resource"};
        // Comparing the complete upper half also rejects cache and address swizzling.
        if (descriptor[1] >> 16 != stride)
            throw Error{"unsupported_buffer_stride", 1, base, 0, "resource"};
        count = descriptor[2];
        if (!count || count != expected_records)
            throw Error{"buffer_bounds", 2, base, 0, "resource"};
        // Format 77 (32_32_32_32_FLOAT), identity XYZW, exact control bits.
        if (descriptor[3] != 0x0004dfac)
            throw Error{"unsupported_buffer_control", 3, base, 0, "resource"};
        check_resource_range(base, stride * count);
    }

    Address address() const { return base; }
    Word records() const { return count; }
    std::size_t size_bytes() const { return stride * count; }

    // The effective S_BUFFER_LOAD offset is in bytes. The instruction
    // width is in DWORDs and can span more than one float4 record.
    template<std::size_t N>
    Address load_address(Address byte_offset) const {
        static_assert(N == 1 || N == 2 || N == 4 || N == 8 || N == 16);
        constexpr auto bytes = N * sizeof(Word);
        const auto extent = stride * count;
        if (byte_offset > extent || bytes > extent - byte_offset)
            throw Error{"buffer_bounds", 2, base, bytes, "resource"};
        if (byte_offset % sizeof(Word))
            throw Error{"unaligned_buffer", 0, base + byte_offset, bytes, "resource"};
        return base + byte_offset;
    }

    template<std::size_t N>
    std::array<Word, N> load(Address byte_offset, std::span<const Snapshot> resources) const {
        const auto start = load_address<N>(byte_offset);
        const auto bytes = resource_range(start, N * sizeof(Word), resources);
        // Scalar loads preserve raw bits, including signed zeros and NaN payloads.
        std::array<Word, N> words{};
        for (std::size_t i = 0; i < bytes.size(); ++i)
            words[i / 4] |= Word(bytes[i]) << (8 * (i % 4));
        return words;
    }
};
}
