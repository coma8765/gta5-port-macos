#pragma once
#include "gpu/compiled_draw.hpp"
#include "gpu/indexed_fetch.hpp"
#include "gpu/shader/graphics_users.hpp"
#include "gpu/shader/indexed_program.hpp"
#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
struct IndexedStream {
    Word location, format, stride;
    bool instance;
    Address address;
    size_t prefix;
    std::span<const uint8_t> bytes;
    size_t tail{};
    bool zero_fetch{};

    void write_padded(std::span<uint8_t> output) const {
        if (!instance || prefix || !tail || output.size() < tail || output.size() - tail != bytes.size())
            throw Error{"invalid_indexed_padding",0};
        std::ranges::copy(bytes,output.begin());
        std::ranges::fill(output.last(tail),0);
    }
};

struct IndexedStreams {
    Word base, minimum, maximum;
    std::span<const uint8_t> indices;
    std::vector<IndexedStream> streams;
};

// Reconstruct the fetch from guest tables independently of compiler
// reflection. Keep baseVertex and the original indices for vertex_id.
inline IndexedStreams indexed_streams(const SubmissionCapture& capture, const IndexedDrawStep& draw,
                                      const CompiledModule& module, std::span<const Snapshot> memory) {
    const auto& p = draw.indices;
    auto require = [&](bool ok) {
        if (!ok) throw Error{"indexed_vertex_binding_mismatch", p.draw_offset};
    };
    require(p.instances && p.count <= generic_vertex_budget / p.instances);
    const auto program = bind_indexed_program(capture.resources, draw, IndexedProgramStage::primitive);
    const auto layout = indexed_fetch_layout(program.header_address, program.header, p.automatic);
    require(module.stage == CompiledStage::vertex && program.entry == module.guest_entry &&
            layout && layout->semantics.size() == module.vertex_attributes.size());
    const auto users = graphics_users(draw,true);
    auto pointer = [&](size_t slot) {
        require(slot + 1 < users.words.size());
        const Address a = users.words[slot] | Address(users.words[slot+1]) << 32;
        require(a && a % 4 == 0 && a < (Address{1} << 48));
        return a;
    };
    const auto base = register_value(draw.registers,0xc24a);
    require(base && *base <= INT32_MAX && !register_value(draw.registers,0xc24b).value_or(0) && p.count);
    IndexedStreams out{*base,*base,*base,{},{}};
    if (p.automatic) {
        // DRAW_INDEX_AUTO uses vertexStart and count directly. Keep the
        // original vertex IDs without allocating an identity index buffer.
        require(!p.address && !p.base && !p.first && !p.capacity && !p.width && !p.bytes &&
                generic_draw_range(p.count,*base));
        out.maximum = *base + p.count - 1;
    } else {
        require((p.width == 2 || p.width == 4) && p.bytes == Address(p.width)*p.count);
        out.indices = resource_range(p.address,p.bytes,memory);
        const auto effective = effective_indices(out.indices,p.width,*base);
        const auto [lo,hi] = std::minmax_element(effective.begin(),effective.end());
        out.minimum = *lo;
        out.maximum = *hi;
    }
    if (layout->semantics.empty()) return out;
    const auto descriptors = pointer(layout->buffers), attrs = pointer(layout->attributes);
    Word used = 0;
    size_t budget = 16u << 20;
    for (auto semantic : layout->semantics) {
        const auto it = std::ranges::find(module.vertex_attributes,semantic,&CompiledVertexAttribute::location);
        require(it != module.vertex_attributes.end() && semantic < 31 && !(used & (1u<<semantic)));
        used |= 1u<<semantic;
        Word attr;
        std::memcpy(&attr,resource_range(attrs + semantic*4,4,memory).data(),4);
        std::array<Word,4> d;
        std::memcpy(d.data(),resource_range(descriptors + (attr & 31)*16,16,memory).data(),16);
        // DecodeVertexStageInfo overrides format, selectors and byte offset.
        const Word packed = (attr >> 5) & 511;
        if (packed) {
            const Word n = (packed & 3)+1;
            const Word swizzle = 4 | ((n>1 ? 5 : 0)<<3) | ((n>2 ? 6 : 0)<<6) | ((n>3 ? 7 : 1)<<9);
            d[3] = (d[3] & ~0x7ffffu) | ((packed>>2)<<12) | swizzle;
        }
        const Word offset = (attr >> 14) & 4095, stride = d[1] >> 16;
        const bool instance = (attr >> 26) & 1;
        const auto records = indexed_instance_records(p.instances,d[2],d[3],offset);
        require(!instance || records);
        const Word first = instance ? 0 : out.minimum, last = instance ? records - 1 : out.maximum;
        const Address start = d[0] | (Address(d[1]&65535)<<32);
        Word components{}, element_bytes = 4;
        switch (d[3]) {
        case 0x14204: components=1; break;
        case 0x1b22c: components=2; break; // TextureFormat.cpp R16G16_UINT
        // AnyPS5 7251c7a8 VertexInput.hpp DecodeVertexFormat and
        // VertexBufferReadSize. Strided OOB_SELECT=2 checks NUM_RECORDS.
        // Only admit backed per-vertex half2, with last < d[2] below.
        case 0x2001d22c:
            require(!instance && it->format_components == 2);
            [[fallthrough]];
        case 0x1d22c: components=2; break; // half2
        case 0x38fac: // RGBA8_UNORM
        case 0x39fac: // RGBA8_SNORM
        case 0x3cfac: components=4; break; // RGBA8_UINT
        case 0x4022c: components=2; element_bytes=8; break;
        case 0x4a3ac: components=3; element_bytes=12; break;
        case 0x4dfac: components=4; element_bytes=16; break;
        default: throw Error{"unsupported_indexed_vertex_format",p.draw_offset};
        }
        if (indexed_zero_fetch(attr,start,stride,d[2],d[3])) {
            d[0] = Word(start+offset);
            d[1] = (stride<<16) | Word((start+offset)>>32);
            require(it->components == 4 && it->format_components && it->format_components <= components &&
                    !it->fetch_index &&
                    std::ranges::equal(d,it->guest_descriptor));
            static constexpr std::array<uint8_t,16> zero{};
            out.streams.push_back({semantic,77,16,false,0,0,zero,0,true});
            continue;
        }
        require(start && !(start%4) && !(offset%4) && !(stride%4) && stride <= 2048 &&
                offset+element_bytes <= stride && last < d[2]);
        check_resource_range(start, Address(stride)*d[2]);
        d[0] = Word(start+offset);
        d[1] = (stride<<16) | Word((start+offset)>>32);
        require(it->components == 4 && it->format_components && it->format_components <= components &&
                it->fetch_index == instance &&
                std::ranges::equal(d,it->guest_descriptor));
        const auto prefix = Address(first)*stride;
        const auto size = Address(last-first)*stride + element_bytes;
        const Address tail = instance ? Address(p.instances - records) * stride : 0;
        require(!tail || stride == element_bytes);
        require(prefix + size + tail <= budget);
        budget -= prefix + size + tail;
        const auto address = start + offset + prefix;
        out.streams.push_back({semantic,(d[3]>>12)&0x7fu,stride,instance,address,prefix,
                               resource_range(address,size,memory),tail});
    }
    return out;
}
}
