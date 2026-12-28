#pragma once
#include "gpu/compiled_draw.hpp"
#include "gpu/dcc_sample.hpp"
#include "gpu/indexed_fetch.hpp"
#include "gpu/indexed_bgra.hpp"
#include <functional>
#include <variant>

namespace ps5::gpu {
// The layouts and user words are reconstructed from both registered
// programs at issue, independently of compiler and Metal reflection.
struct IndexedStageInputs {
    IndexedFetchLayout layout;
    std::vector<Word> users;
};

struct IndexedSampleView {
    DccSampleLayout layout;
    std::span<const uint8_t> tiles;
};

// Ordinary samples own the bytes checked against the ordered read. Only
// DCC samples borrow a materialized plane from the submission owner.
struct IndexedBgraSample {
    IndexedBgraLayout layout;
    std::vector<uint8_t> tiles;
};

struct IndexedBindingInputs {
    const CompiledDraw& draw;
    DrawPacket packet;
    Word base;
    IndexedStageInputs vertex, fragment;
    std::function<void(Address,std::span<uint8_t>)> read;
    std::function<IndexedSampleView()> dcc_sample;
};

struct IndexedStream {
    Word location, format, stride;
    bool instance;
    size_t prefix;
    std::vector<uint8_t> bytes;
};

struct IndexedResources {
    std::vector<uint8_t> indices;
    std::vector<IndexedStream> streams;
    std::vector<std::vector<uint8_t>> vertex, fragment;
    std::variant<std::monostate,IndexedSampleView,IndexedBgraSample> sample;
};

namespace indexed_resources {
using Kind = CompiledBindingKind;
using Role = CompiledBindingRole;

class Resolver {
    const IndexedBindingInputs& in;
    size_t budget = 16u << 20;
    void require(bool ok, const char* reason) const {
        if (!ok) throw Error{reason,in.draw.packet_word_offset,0,0,"resource"};
    }
    std::vector<uint8_t> read(Address address, size_t size, size_t prefix = 0) {
        require(address && size && prefix <= budget && size <= budget-prefix && in.read,
                "invalid_indexed_read");
        check_resource_range(address,size);
        budget -= prefix+size;
        std::vector<uint8_t> result(size);
        in.read(address,result);
        return result;
    }
    template<class T> T fetch(Address address) {
        T value;
        const auto bytes = read(address,sizeof(T));
        std::memcpy(&value,bytes.data(),sizeof(T));
        return value;
    }

    void streams(IndexedResources& out) {
        const auto& p = in.packet;
        require(!p.automatic && !p.predicated && !p.initiator && p.count && !(p.count%3) &&
                p.instances && p.count <= generic_vertex_budget/p.instances &&
                (p.width == 2 || p.width == 4) && p.bytes == Address(p.width)*p.count &&
                p.base && !(p.base%p.width) && p.first <= p.capacity && p.count <= p.capacity-p.first &&
                p.base <= (Address{1}<<48)-Address(p.capacity)*p.width &&
                p.address == p.base+Address(p.first)*p.width && in.base <= INT32_MAX &&
                in.base == in.draw.first_vertex && p.count == in.draw.vertex_count,
                "invalid_indexed_fetch_packet");
        out.indices = read(p.address,p.bytes);
        Word minimum = UINT32_MAX, maximum = 0;
        for (size_t i = 0; i < p.bytes; i += p.width) {
            Word index = 0;
            std::memcpy(&index,out.indices.data()+i,p.width);
            require(index <= UINT32_MAX-in.base,"indexed_vertex_overflow");
            minimum = std::min(minimum,index+in.base);
            maximum = std::max(maximum,index+in.base);
        }
        const auto& [layout,users] = in.vertex;
        auto pointer = [&](Word slot) {
            require(slot < 31 && slot+1 < users.size(),"invalid_indexed_table");
            const Address a = users[slot] | Address(users[slot+1])<<32;
            require(a && !(a%4) && a < (Address{1}<<48),"invalid_indexed_table");
            return a;
        };
        const auto table = pointer(layout.buffers), attrs = pointer(layout.attributes);
        const auto& declared = in.draw.vertex.vertex_attributes;
        require(!declared.empty() && declared.size() <= 16 && declared.size() == layout.semantics.size(),
                "invalid_indexed_attributes");
        std::bitset<31> used;
        for (Word location : layout.semantics) {
            const auto it = std::ranges::find(declared,location,&CompiledVertexAttribute::location);
            require(location < used.size() && !used[location] && it != declared.end(),"invalid_indexed_attributes");
            used.set(location);
            const Word attr = fetch<Word>(attrs+location*4);
            auto d = fetch<std::array<Word,4>>(table+(attr&31)*16);
            // DecodeVertexStageInfo replaces format and selectors before
            // adding the selected attribute offset to the V# address.
            if (const Word packed = (attr>>5)&511) {
                const Word n = (packed&3)+1;
                const Word selectors = 4 | ((n>1?5:0)<<3) | ((n>2?6:0)<<6) | ((n>3?7:1)<<9);
                d[3] = (d[3]&~0x7ffffu) | ((packed>>2)<<12) | selectors;
            }
            Word components, bytes = 4;
            switch (d[3]) {
            case 0x14204: components = 1; break;
            case 0x1b22c: case 0x1d22c: components = 2; break;
            case 0x38fac: case 0x39fac: case 0x3cfac: components = 4; break;
            case 0x4022c: components = 2; bytes = 8; break;
            case 0x4a3ac: components = 3; bytes = 12; break;
            case 0x4dfac: components = 4; bytes = 16; break;
            default: throw Error{"unsupported_indexed_vertex_format",in.draw.packet_word_offset};
            }
            const Word offset = (attr>>14)&4095, stride = d[1]>>16;
            const bool instance = (attr>>26)&1;
            const Word first = instance ? 0 : minimum, last = instance ? p.instances-1 : maximum;
            const Address base = d[0] | (Address(d[1]&65535)<<32);
            require(base && !(base%4) && !(offset%4) && !(stride%4) && stride <= 2048 &&
                    offset+bytes <= stride && last < d[2],"invalid_indexed_vertex_extent");
            check_resource_range(base,Address(stride)*d[2]);
            d[0] = Word(base+offset);
            d[1] = (stride<<16) | Word((base+offset)>>32);
            require(it->components == 4 && it->format_components && it->format_components <= components &&
                    it->fetch_index == instance && std::ranges::equal(d,it->guest_descriptor),
                    "indexed_attribute_mismatch");
            const auto prefix = Address(first)*stride;
            out.streams.push_back({location,(d[3]>>12)&127,stride,instance,prefix,
                read(base+offset+prefix,Address(last-first)*stride+bytes,prefix)});
        }
    }

    void stage(bool vertex, IndexedResources& out) {
        const auto& module = vertex ? in.draw.vertex : in.draw.fragment;
        const auto& [layout,users] = vertex ? in.vertex : in.fragment;
        require(module.stage == (vertex ? CompiledStage::vertex : CompiledStage::fragment) &&
                module.guest_entry && module.runtime_abi == 14 && !module.physical_addresses &&
                !module.physical_address_abi && !module.runtime_image_count && module.specialization.empty() &&
                (vertex || module.vertex_attributes.empty()) && users.size() <= 32,
                "unsupported_indexed_stage_abi");
        const CompiledBinding *storage = nullptr, *image = nullptr, *sampler = nullptr;
        for (const auto& b : module.bindings) {
            // DescriptorBindingBuilder can leave readOnly unset. Require
            // the per-element write and atomic vectors below, and permit
            // only sampled (never storage) textures.
            require(!b.descriptor_set && b.count && b.count <= 8,"invalid_indexed_binding");
            if (b.role == Role::guest_buffers) {
                require(!storage && b.binding == (vertex ? 0 : 65) && b.kind == Kind::storage_buffer &&
                        b.guest_descriptor.size() == 4*b.count && b.buffer_extent.size() == b.count &&
                        b.buffer_read_bound.size() == b.count && b.buffer_written.size() == b.count &&
                        b.buffer_atomic.size() == b.count && !b.image_shape && b.image_samplers.empty(),
                        "invalid_indexed_storage");
                storage = &b;
            } else {
                require(!vertex && b.count == 1 && b.buffer_extent.empty() && b.buffer_read_bound.empty() &&
                        b.buffer_written.empty() && b.buffer_atomic.empty(),"invalid_indexed_sample");
                if (b.role == Role::guest_images) {
                    require(!image && b.binding == 68 && b.kind == Kind::sampled_image && b.image_shape == 1 &&
                            b.image_samplers.size() == 1 && b.image_samplers.front() == 1 &&
                            b.guest_descriptor.size() == 8,"invalid_indexed_sample");
                    image = &b;
                } else {
                    require(!sampler && b.role == Role::guest_samplers && b.binding == 122 &&
                            b.kind == Kind::sampler && !b.image_shape && b.image_samplers.empty() &&
                            b.guest_descriptor.size() == 4,"invalid_indexed_sampler");
                    sampler = &b;
                }
            }
        }
        const auto& slots = module.shader_data_user_words;
        const auto& push = module.push_constants;
        require(!module.push_offset && slots.size() <= users.size() &&
                module.memory_offset_dword == slots.size() &&
                module.shader_data_dwords == slots.size() + (storage ? (storage->count+3)/4 : 0) &&
                push.size() == 4*module.shader_data_dwords && push.size() <= (vertex ? 124 : 128),
                "invalid_indexed_push_layout");
        std::bitset<32> available;
        for (size_t i = 0; i < slots.size(); ++i) {
            const auto slot = slots[i];
            require(slot < users.size() && (!i || slots[i-1] < slot) &&
                    !std::memcmp(push.data()+4*i,&users[slot],4),"indexed_push_user_mismatch");
            available.set(slot);
        }
        for (size_t i = slots.size()*4; i < push.size(); ++i)
            require(!push[i],"unsupported_indexed_memory_offset");
        auto match = [&](const auto& declared, std::span<const Word> value) {
            for (size_t i = 0; i+value.size() <= users.size(); ++i) {
                if (!declared[i] || !std::equal(value.begin(),value.end(),users.begin()+i)) continue;
                size_t j = 0;
                while (j < value.size() && available[i+j]) ++j;
                if (j != value.size()) continue;
                for (size_t k = 0; k < j; ++k) available.reset(i+k);
                return;
            }
            throw Error{"indexed_descriptor_mismatch",in.draw.packet_word_offset};
        };
        auto& buffers = vertex ? out.vertex : out.fragment;
        for (Word i = 0; storage && i < storage->count; ++i) {
            const auto& b = *storage;
            std::array<Word,4> v;
            std::copy_n(b.guest_descriptor.begin()+4*i,4,v.begin());
            const Address base = v[0] | (Address(v[1]&65535)<<32);
            const Word stride = v[1]>>16;
            if (!v[3] && stride == 16) v[3] = 0x4dfac;
            match(layout.direct_buffers,v);
            const Address bytes = Address(stride)*v[2];
            const auto extent = b.buffer_extent[i], bound = b.buffer_read_bound[i];
            require(!b.buffer_written[i] && !b.buffer_atomic[i],"indexed_storage_write");
            const bool supported = (stride == 16 && (v[3] == 0x4dfac || v[3] == 0x5204)) ||
                                   (stride == 4 && (v[3] == 0x1d22c || v[3] == 0x39fac));
            require(!(base%4) && supported && extent && !(extent%4) && extent <= bytes &&
                    (!bound || bound == extent),"invalid_indexed_storage_extent");
            // A reflected minimum does not bound dynamic loads. Supply
            // the complete descriptor and its exact OpArrayLength size.
            buffers.push_back(read(base,bytes));
        }
        require(bool(image) == bool(sampler),"incomplete_indexed_sample");
        if (image) {
            require(layout.direct_images.count() == 1 && layout.direct_samplers.count() == 1,
                    "invalid_indexed_sample");
            match(layout.direct_images,image->guest_descriptor);
            match(layout.direct_samplers,sampler->guest_descriptor);
            const auto t = std::span(image->guest_descriptor).first<8>();
            if (t[3] != 0x91b00fac) {
                const auto view = indexed_bgra_layout(t);
                require(view.has_value(),"invalid_indexed_bgra");
                // Normalized XY clamp, R repeat, 8x anisotropic linear XY,
                // nearest mip and zero sampler bias. Shader bias stays in MSL.
                require(std::ranges::equal(sampler->guest_descriptor,
                        std::array<Word,4>{0x612,0xfff000,0x06f00000,0}),"invalid_indexed_sampler");
                out.sample = IndexedBgraSample{*view,read(view->color.address,view->color.bytes)};
                return;
            }
            require(in.dcc_sample && std::ranges::equal(sampler->guest_descriptor,
                    std::array<Word,4>{0x92,0xfff000,0x06500000,0}),"invalid_indexed_sampler");
            const auto expected = dcc_sampled_layout(t);
            require(expected.color.bytes <= (16u<<20),"indexed_sample_budget");
            const auto packed = in.dcc_sample();
            const auto& a = packed.layout;
            require(a.width == expected.width && a.height == expected.height &&
                    a.color.address == expected.color.address && a.keys.address == expected.keys.address &&
                    a.color.bytes == expected.color.bytes && a.keys.bytes == expected.keys.bytes &&
                    packed.tiles.size() == a.color.bytes,"indexed_sample_mismatch");
            out.sample = packed;
        }
    }
public:
    explicit Resolver(const IndexedBindingInputs& inputs) : in(inputs) {}
    IndexedResources resolve() {
        IndexedResources out;
        streams(out);
        stage(true,out);
        stage(false,out);
        return out;
    }
};
}
}
