#pragma once

#include "gpu/shader/graphics_users.hpp"
#include <algorithm>
#include <array>
#include <cstddef>

namespace ps5::gpu {
struct IndexedMeshPlan {
    Word inputPrimitive, primitivesPerGroup, verticesPerGroup;
    Word maxVertices, maxPrimitives, threadsPerGroup, ldsSizeDwords;
    Word provokingVertex, esgsItemSize, outputPrimitiveSize, verticesPerPrimitive;
};

inline bool indexed_mesh_route(const IndexedDrawStep& draw) {
    return (register_value(draw.registers,0xa2d5).value_or(0) & 0x20) != 0;
}

// AnyPS5 Draw.cpp MeshIndexBufferDescriptor. The hidden V# addresses the
// selected index bytes, rounded up to a full dword for raw shader reads.
inline std::array<Word,4> indexed_mesh_index_descriptor(const IndexedPacket& p) {
    constexpr Address limit = Address{1} << 48;
    const auto bytes = uint64_t(p.count)*p.width;
    const auto rounded = (bytes+3) & ~uint64_t{3};
    if (p.automatic || (p.width!=2 && p.width!=4) || !p.base || p.base%p.width ||
        p.base>limit-uint64_t(p.capacity)*p.width || p.first>p.capacity ||
        p.count>p.capacity-p.first || p.address!=p.base+uint64_t(p.first)*p.width ||
        !bytes || p.bytes!=bytes || rounded>UINT32_MAX || p.address>limit-rounded)
        throw Error{"invalid_mesh_draw",p.draw_offset};
    return {Word(p.address),Word(p.address>>32),Word(rounded),0x31016fac};
}

// DrawDecode.cpp InitializeMerged for a type-2 front program. The
// optional SH pointer occupies the first pair of the eight system words.
inline GraphicsUsers merged_mesh_users(const IndexedDrawStep& draw) {
    auto users = graphics_users(draw, true);
    users.first_sgpr = 0;
    users.words.insert(users.words.begin(), 8, 0);
    const auto lo = register_value(draw.registers, 0x2c82);
    const auto hi = register_value(draw.registers, 0x2c83);
    if (lo.has_value() != hi.has_value()) throw Error{"partial_mesh_pointer",draw.indices.draw_offset};
    if (lo) {
        users.words[0] = *lo;
        users.words[1] = *hi;
    }
    if (!draw.indices.automatic) {
        const auto descriptor = indexed_mesh_index_descriptor(draw.indices);
        std::ranges::copy(descriptor,users.words.begin()+4);
    }
    return users;
}

// Guest geometry subgroup limits, independent of host mesh device limits.
// AnyPS5 7251c7a8 Graphics/src/State.cpp, DecodeShaderStages, GS_EN route.
inline IndexedMeshPlan indexed_mesh_plan(const IndexedDrawStep& draw) {
    const auto& p = draw.indices;
    auto read = [&](Word reg) {
        auto value = register_value(draw.registers, reg);
        if (!value) throw Error{"missing_indexed_register",p.draw_offset,reg,4};
        return *value;
    };
    if ((p.automatic && (p.base || p.address || p.width || p.bytes || p.capacity || p.first)) ||
        !p.instances || p.count < 3 || p.count > generic_vertex_budget / p.instances)
        throw Error{"invalid_mesh_draw",p.draw_offset};

    if (!p.automatic) {
        (void)indexed_mesh_index_descriptor(p);
        if (register_value(draw.registers,0xc24b).value_or(0))
            throw Error{"invalid_mesh_draw",p.draw_offset};
    }

    // Fast launch uses point input. Neither it nor tessellation can use
    // the normal triangle assembly below.
    const Word stages = read(0xa2d5);
    if (!(stages & 0x20u) || (stages & ~0x0047ec30u))
        throw Error{"unsupported_indexed_mesh_route",p.draw_offset};
    const Word input = read(0xc242);
    const bool strip = input == Word(PrimitiveTopology::triangle_strip);
    if (strip ? !p.automatic : (input != Word(PrimitiveTopology::triangle_list) || p.count % 3))
        throw Error{"unsupported_topology",p.draw_offset};

    const Word group = read(0xc25b);
    const Word primitiveSlots = group & 511u;
    const Word vertexSlots = (group >> 9) & 511u;
    const Word output = read(0xa29b);
    const Word capacity = read(0xa1ff);
    const Word perPrimitive = read(0xa2ce);
    const Word item = read(0xa2ab);
    if (!primitiveSlots || vertexSlots < 3 || !output || output > 2 || perPrimitive <= output ||
        perPrimitive > 256 || capacity < perPrimitive || capacity > 256 ||
        !item || item > 65535u / vertexSlots)
        throw Error{"invalid_mesh_subgroup",p.draw_offset};

    // Strip triangles share two input vertices. Capacity bounds admitted
    // primitives, while export and thread limits use all programmed slots.
    const Word step = strip ? 1 : 3;
    const Word accepted = std::min({primitiveSlots, 1 + (vertexSlots - 3) / step,
                                    capacity / perPrimitive});
    const Word vertices = 3 + step * (accepted - 1);
    const Word exports = primitiveSlots * (perPrimitive - output);
    const Word maximum = output == 2 ? exports : std::max(capacity,exports);
    const Word wave = stages & 0x00400000u ? 32 : 64;
    const Word threads = std::max({vertices,primitiveSlots,capacity,maximum});
    const Word lds = ((read(0x2c8b) >> 19) & 255u) * 128;
    const bool last = register_value(draw.registers,0xa205).value_or(0) & (1u<<19);
    return {input,accepted,vertices,capacity,maximum,((threads + wave - 1) / wave) * wave,
            lds,last ? output : 0u,item,output + 1,perPrimitive};
}

struct IndexedMeshLimits {
    Word x, y, z, total, threads;
};

struct IndexedMeshDispatch {
    std::array<Word,3> groups, local;
    std::array<Word,6> push;
    static constexpr std::size_t push_offset = 104; // byte offset in the pipeline push block
};

// Direct draws only. See AnyPS5 7251c7a8 Graphics/src/Draw.cpp
// (MeshGridFor and mesh push constants). The compiled entry supplies the
// physical local size, which can differ from the guest subgroup allocation.
inline IndexedMeshDispatch indexed_mesh_dispatch(const IndexedDrawStep& draw,
                                                 std::array<Word,3> local,
                                                 IndexedMeshLimits limits) {
    const auto mesh = indexed_mesh_plan(draw);
    const auto& p = draw.indices;
    const auto base = register_value(draw.registers,0xc24a);
    if (!base || *base > INT32_MAX || !generic_draw_range(p.count,*base) ||
        register_value(draw.registers,0xc24b).value_or(0))
        throw Error{"invalid_mesh_draw",p.draw_offset};

    Word available = limits.threads;
    for (auto n : local) {
        if (!n || n > available) throw Error{"invalid_mesh_local_size",p.draw_offset};
        available /= n;
    }
    if (!limits.x || p.instances > limits.y)
        throw Error{"invalid_mesh_grid",p.draw_offset};
    const bool strip = mesh.inputPrimitive == Word(PrimitiveTopology::triangle_strip);
    const Word primitives = strip ? p.count - 2 : p.count / 3;
    auto ceil_div = [](Word n, Word d) { return (n - 1) / d + 1; };
    const Word groups = ceil_div(primitives,mesh.primitivesPerGroup);
    // A multi-layer grid encodes the layer stride in the high 16 bits
    // of push word three. A single layer needs no stride.
    const Word layers = groups <= limits.x ? 1 : ceil_div(groups,std::min(limits.x,0xffffu));
    const Word columns = ceil_div(groups,layers);
    if (layers > limits.z || columns > limits.total / p.instances / layers)
        throw Error{"invalid_mesh_grid",p.draw_offset};
    const Word stride = layers == 1 ? 0 : columns;
    return {{columns,p.instances,layers},local,{p.count,*base,0,(stride<<16) | p.width,0,0}};
}
}
