#pragma once
#include "gpu/scalar_views.hpp"
#include "gpu/vertex_views.hpp"

#include <bit>
#include <cmath>
#include <cstring>

namespace ps5::gpu {
// Inputs to the primitive shader's fixed SH layout. Keep the register
// snapshot alive and borrow the resource list and its byte storage.
// Independent lookups let a probe report which dependencies were captured.
class PrimitiveViews {
    CommandEvent draw;
    std::span<const Snapshot> memory;
    FramePolicy policy;

    Address pointer(Word low) const {
        const Address lo = draw.require(low);
        const Address address = lo | (Address(draw.require(low + 1)) << 32);
        if (!address || address >> 48 || address % sizeof(Word))
            throw Error{"invalid_primitive_pointer", draw.offset, address, 0, "resource"};
        return address;
    }

    template<std::size_t N>
    std::array<Word, N> read(Address address) const {
        static_assert(std::endian::native == std::endian::little);
        const auto bytes = resource_range(address, N * sizeof(Word), memory);
        std::array<Word, N> result;
        std::memcpy(result.data(), bytes.data(), bytes.size());
        return result;
    }

    Float4Buffer constant(Word first) const {
        std::array<Word, 4> descriptor;
        for (Word i = 0; i < descriptor.size(); ++i) descriptor[i] = draw.require(first + i);
        return Float4Buffer(descriptor, 1);
    }

public:
    PrimitiveViews(const CommandEvent& command, std::span<const Snapshot> resources,
                   FramePolicy frame_policy = FramePolicy::profiled)
        : draw(command), memory(resources), policy(frame_policy) {
        const auto valid = policy == FramePolicy::generic ? generic_draw_range : typed_vertex_range;
        if (draw.kind != CommandKind::draw || !valid(draw.count, draw.first_vertex()))
            throw Error{"unsupported_draw", draw.offset};
    }

    Address vertex_descriptor_address() const { return pointer(0x2c94); }

    // Inspect the two adjacent V#s without assuming the shader selects them.
    BufferView vertices() const {
        const auto words = read<8>(pointer(0x2c94));
        return resolve_vertex_attributes(words, memory, draw.count, draw.first_vertex(), policy);
    }

    // These lookups require only register state. A capture producer can
    // identify the active loads before the pointed-to bytes are available.
    Address selectors_address() const {
        const auto address = pointer(0x2c96);
        check_resource_range(address, 2 * sizeof(Word));
        return address;
    }
    Float4Buffer viewport_buffer() const { return constant(0x2c8c); }
    Float4Buffer dimensions_buffer() const { return constant(0x2c90); }

    std::array<Word, 2> selectors() const {
        const auto address = selectors_address();
        const auto pair = read<2>(address);
        // Both records use the per-vertex index. Reject any format,
        // offset, index-source or reserved bits rather than masking them.
        if (pair != std::array<Word, 2>{0, 1})
            throw Error{"unsupported_primitive_selectors", 0, address, 8, "resource"};
        return pair;
    }

    // Fetches used for rendering must validate both selector words first.
    BufferView checked_vertices() const {
        selectors();
        return vertices();
    }

    std::array<float, 2> viewport() const {
        const auto view = viewport_buffer();
        const auto size = std::bit_cast<std::array<float, 2>>(view.load<2>(0, memory));
        // The shader multiplies by the reciprocal. Keep both the input
        // and reciprocal positive and normal across GPU denormal modes.
        for (float v : size)
            if (!std::isnormal(v) || v <= 0 || !std::isnormal(1.0f / v))
                throw Error{"invalid_primitive_viewport", 0, view.address(), 8, "resource"};
        return size;
    }

    std::array<int32_t, 2> dimensions() const {
        // The second scalar load uses the same V# encoding but feeds a
        // signed integer conversion. Preserve its bits through the load.
        const auto view = dimensions_buffer();
        const auto size = std::bit_cast<std::array<int32_t, 2>>(view.load<2>(0, memory));
        if (size[0] <= 0 || size[1] <= 0)
            throw Error{"invalid_primitive_dimensions", 0, view.address(), 8, "resource"};
        return size;
    }
};
}
