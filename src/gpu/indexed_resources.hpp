#pragma once
#include "gpu/compiled_draw.hpp"
#include "gpu/compiled_sampling.hpp"
#include "gpu/indexed_standard_input.hpp"
#include "gpu/indexed_bc3.hpp"
#include "gpu/dcc_sample.hpp"
#include "gpu/indexed_display_sample.hpp"
#include "gpu/indexed_fetch.hpp"
#include "gpu/indexed_vertex_fetch.hpp"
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
    using Read = std::function<void(Address,std::span<uint8_t>)>;
    Read read;
    std::function<IndexedSampleView()> dcc_sample;
    // Only the independent pass binder supplies this from a checked
    // fragment header. Direct user words and the table stay separate.
    struct ExtendedTable { Word pointer_slot, words; IndexedFetchLayout layout; };
    std::optional<ExtendedTable> extended_table{};
    using OrderedRg16 = std::function<std::vector<uint8_t>(Word,const std::array<Word,8>&)>;
    OrderedRg16 read_rg16{};
    using Upload = std::function<void(Word,Word,Word,Word,Word,std::span<const uint8_t>)>;
    using StreamArray = std::function<void(const IndexedArrayUse&,const Upload&)>;
    StreamArray stream_array{};
    std::optional<IndexedLiteralSampler> literal{};
    using VertexRead = std::function<void(Address,std::span<uint8_t>,IndexedVertexRead)>;
    VertexRead read_vertex{};
};

struct IndexedStream {
    Word location, format, stride;
    bool instance;
    size_t prefix;
    std::vector<uint8_t> bytes;
};

struct IndexedOrderedSamples {
    struct Image {
        TiledSurface view;
        std::vector<uint8_t> bytes;
        enum class Encoding { color, r8, bgra_srgb } encoding{};
    };
    std::optional<IndexedArrayUse> layered;
    std::vector<Image> images;
    Word sampler_count{}, linear_mask{};
    bool bc3_chain{};
};

struct IndexedResources {
    std::vector<uint8_t> indices;
    std::vector<IndexedStream> streams;
    std::vector<std::vector<uint8_t>> vertex, fragment;
    std::variant<std::monostate,IndexedSampleView,IndexedBgraSample,IndexedOrderedSamples,IndexedDisplaySample> sample;
};

namespace indexed_resources {
using Kind = CompiledBindingKind;
using Role = CompiledBindingRole;

class Resolver {
    const IndexedBindingInputs& in;
    IndexedInstanceBounds bounds;
    size_t budget = 16u << 20;
    void require(bool ok, const char* reason) const {
        if (!ok) throw Error{reason,in.draw.packet_word_offset,0,0,"resource"};
    }
    std::vector<uint8_t> read(Address address, size_t size, size_t prefix = 0,
                              std::optional<IndexedVertexRead> vertex = {}) {
        require(address && size && prefix <= budget && size <= budget-prefix &&
                (in.read || (vertex && in.read_vertex)),
                "invalid_indexed_read");
        check_resource_range(address,size);
        budget -= prefix+size;
        std::vector<uint8_t> result(size);
        if (vertex && in.read_vertex) in.read_vertex(address,result,*vertex);
        else in.read(address,result);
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
            const auto raw = fetch<std::array<Word,4>>(table+(attr&31)*16);
            const auto [d,address,components,bytes,stride,instance,first,last] =
                decode_indexed_vertex_fetch(attr,raw,minimum,maximum,p.instances,in.draw.packet_word_offset,bounds);
            require(it->components == 4 && it->format_components && it->format_components <= components &&
                    it->fetch_index == instance && std::ranges::equal(d,it->guest_descriptor),
                    "indexed_attribute_mismatch");
            const auto prefix = Address(first)*stride;
            // AnyPS5 7251c7a8 Draw.cpp fetchValid and CopyZeroPaddedDrawInput.
            // Charge the entire binding before any read. Only descriptor
            // exhaustion can produce padding, never a failed guest read.
            const Address size = Address(last-first)*stride+bytes;
            const Address valid = std::min(size,Address(d[2]-first)*stride);
            require(prefix <= budget && size <= budget-prefix,"invalid_indexed_read");
            auto data = read(address+prefix,valid,prefix,IndexedVertexRead::buffer);
            budget -= size-valid;
            data.resize(size,0);
            out.streams.push_back({location,(d[3]>>12)&127,stride,instance,prefix,std::move(data)});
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
        const CompiledBinding *storage = nullptr, *image = nullptr, *sampler = nullptr, *layered = nullptr;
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
                require(!vertex && (b.count == 1 || in.read_rg16) && b.buffer_extent.empty() && b.buffer_read_bound.empty() &&
                        b.buffer_written.empty() && b.buffer_atomic.empty(),"invalid_indexed_sample");
                if (b.role == Role::guest_images && b.image_shape==2) {
                    require(in.stream_array && !layered && b.binding==69 && b.kind==Kind::sampled_image &&
                            b.count==1 && b.image_samplers.size()==1 && b.guest_descriptor.size()==8,
                            "invalid_indexed_array_binding");
                    layered=&b;
                } else if (b.role == Role::guest_images) {
                    require(!image && b.binding == 68 && b.kind == Kind::sampled_image && b.image_shape == 1 &&
                            b.image_samplers.size() == b.count && b.guest_descriptor.size() == 8*b.count,"invalid_indexed_sample");
                    image = &b;
                } else {
                    require(!sampler && b.role == Role::guest_samplers && b.binding == 122 &&
                            b.kind == Kind::sampler && !b.image_shape && b.image_samplers.empty() &&
                            b.guest_descriptor.size() == 4*b.count,"invalid_indexed_sampler");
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
        std::vector<uint8_t> indirect;
        IndexedFetchLayout table;
        if (!vertex && in.extended_table) {
            const auto& ext = *in.extended_table;
            const auto slot = ext.pointer_slot;
            require(slot < 31 && !(slot%2) && slot+2 <= users.size() &&
                    available[slot] && available[slot+1] && ext.words && ext.words <= 32 &&
                    !(ext.words%4),"invalid_indexed_extended_table");
            table = ext.layout;
            std::bitset<32> occupied;
            auto claim = [&](const auto& mask, size_t width) {
                for (size_t i=0; i<32; ++i) if (mask[i]) {
                    require(!(i%4) && i+width<=ext.words,"invalid_indexed_extended_table");
                    for (size_t j=i; j<i+width; ++j) {
                        require(!occupied[j],"invalid_indexed_extended_table");
                        occupied.set(j);
                    }
                }
            };
            claim(table.direct_buffers,4);
            claim(table.direct_images,8);
            claim(table.direct_samplers,4);
            require(occupied.count()==ext.words,"invalid_indexed_extended_table");
            available.reset(slot).reset(slot+1);
            const auto address = Address(users[slot]) | (Address(users[slot+1])<<32);
            require(!(address%4),"invalid_indexed_extended_pointer");
            indirect = read(address,ext.words*4);
        }
        auto match = [&](const auto& declared, auto& starts, std::span<const Word> value) {
            for (size_t i = 0; i+value.size() <= users.size(); ++i) {
                if (!declared[i] || !std::equal(value.begin(),value.end(),users.begin()+i)) continue;
                size_t j = 0;
                while (j < value.size() && available[i+j]) ++j;
                if (j != value.size()) continue;
                for (size_t k = 0; k < j; ++k) available.reset(i+k);
                return Word(i);
            }
            for (size_t i=0; i+value.size()<=indirect.size()/4; i+=4) {
                if (!starts[i] || std::memcmp(indirect.data()+4*i,value.data(),value.size_bytes())) continue;
                starts.reset(i);
                return Word(32+i);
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
            const auto slot = match(layout.direct_buffers,table.direct_buffers,v);
            const Address bytes = Address(stride)*v[2];
            const auto extent = b.buffer_extent[i], bound = b.buffer_read_bound[i];
            require(!b.buffer_written[i] && !b.buffer_atomic[i],"indexed_storage_write");
            const bool typed = indexed_typed_storage(vertex,stride,v[3]);
            const bool supported = (stride == 16 && v[3] == 0x4dfac) || typed;
            require(!(base%4) && supported && extent && !(extent%4) && extent <= bytes &&
                    (!bound || bound == extent),"invalid_indexed_storage_extent");
            // A reflected minimum does not bound dynamic loads. Supply
            // the complete descriptor and its exact OpArrayLength size.
            std::optional<IndexedVertexRead> role;
            if (vertex && typed) role = IndexedVertexRead::buffer;
            if (vertex && slot == 0 && layout.buffers == 4 && layout.attributes == 6 &&
                stride == 16 && v[2] == 4 && v[3] == 0x4dfac)
                role = IndexedVertexRead::matrix;
            buffers.push_back(read(base,bytes,0,role));
        }
        require(table.direct_buffers.none() && (image ||
                (table.direct_images.none() && table.direct_samplers.none())),"unused_indexed_extended_descriptor");
        const auto* literal = !vertex && in.literal ? &*in.literal : nullptr;
        require(!literal || (layered && module.indexed_sampler_sites),"invalid_indexed_literal_sampler");
        require(!layered || image,"incomplete_indexed_array_binding");
        require(bool(image) == bool(sampler),"incomplete_indexed_sample");
        if (image) {
            require(layout.direct_images.count()+table.direct_images.count() == image->count+bool(layered) &&
                    layout.direct_samplers.count()+table.direct_samplers.count()+bool(literal) == sampler->count,
                    "invalid_indexed_sample");
            const auto all = (uint64_t{1}<<sampler->count)-1;
            uint64_t used = 0;
            for (size_t i=0; i<image->count; ++i) {
                const auto mask = image->image_samplers[i];
                // A sampler-free R8 lookup uses integer texel coordinates.
                require((mask || (layered && image->guest_descriptor[8*i+3]==0x90500204)) &&
                        !(mask & ~all),"invalid_indexed_sample");
                used |= mask;
            }
            if (layered) {
                const auto mask = layered->image_samplers.front();
                require(mask && !(mask & ~all),"invalid_indexed_sample");
                if (literal) require(std::has_single_bit(mask) && !(mask & used),"invalid_indexed_literal_sampler");
                used |= mask;
            }
            require(used==all,"invalid_indexed_sample");
            // Direct display windows use a linear unit image. Independent
            // passes resolve the same Standard256 control with ordered sampling.
            const auto control = image->guest_descriptor[3];
            if (layered || image->count>1 || sampler->count>1 || control==0x91b0022c ||
                ((control==0x90100fac || control==0x90970fac) && in.read_rg16) || control==0x90100f2e) {
                require(bool(in.read_rg16),"invalid_indexed_sample");
                IndexedOrderedSamples samples;
                samples.sampler_count = sampler->count;
                // Restrict this profile to independent direct texture slots.
                // Samplers still require individual direct or indirect matches.
                samples.bc3_chain = !layered && !literal && control==0x90970fac;
                for (Word i=0; i<sampler->count; ++i) {
                    const auto s = std::span(sampler->guest_descriptor).subspan(i*4,4).first<4>();
                    if (literal && (layered->image_samplers.front() & (1u<<i))) {
                        require(std::ranges::equal(s,literal->descriptor) &&
                                literal->descriptor==std::array<Word,4>{0x92,0xfff000,0x05500000,0},
                                "invalid_indexed_literal_sampler");
                        samples.linear_mask |= 1u<<i;
                        continue;
                    }
                    match(layout.direct_samplers,table.direct_samplers,s);
                    if (samples.bc3_chain) {
                        require(std::ranges::equal(s,std::array<Word,4>{0x600,0xfff000,0x06f00000,0}),
                                "invalid_indexed_sampler");
                        continue;
                    }
                    require(decode_compiled_sampler(s,in.draw.packet_word_offset)==CompiledSampler::nearest_clamp,
                            "invalid_indexed_sampler");
                }
                if (layered) {
                    IndexedArrayUse use{in.draw.packet_word_offset,0,{}};
                    std::ranges::copy(layered->guest_descriptor,use.descriptor.begin());
                    use.slot=match(layout.direct_images,table.direct_images,use.descriptor);
                    require(use.slot<=24 && use.descriptor[3]==0xd0900fac &&
                            indexed_standard_input(use.descriptor,use.draw).plane.bytes<=indexed_array_limit,
                            "invalid_indexed_array_binding");
                    require(!literal || use.slot==literal->image_slot,"invalid_indexed_literal_sampler");
                    samples.layered=use;
                }
                for (Word i=0; i<image->count; ++i) {
                    std::array<Word,8> t;
                    std::copy_n(image->guest_descriptor.begin()+8*i,8,t.begin());
                    const auto slot = match(layout.direct_images,table.direct_images,t);
                    if (samples.bc3_chain) {
                        require(slot<32,"invalid_indexed_bc3_slot");
                        const auto plane=indexed_bc3_tail(t,in.draw.packet_word_offset);
                        samples.images.push_back({{plane.address,128,128,plane.bytes},
                                                  read(plane.address,plane.bytes)});
                    } else if (t[3]==0x91b0022c) {
                        const auto view = tiled_image_geometry(t,TiledFormatPolicy::compiled);
                        require(slot<32 && view.format==TiledPixelFormat::rg16_float && view.size<=budget,
                                "invalid_indexed_rg16_sample");
                        budget -= view.size;
                        auto bytes = in.read_rg16(slot,t);
                        require(bytes.size()==view.size,"indexed_sample_mismatch");
                        samples.images.push_back({view,std::move(bytes)});
                    } else if (t[3]==0x90500204 && layered && !image->image_samplers[i]) {
                        const auto draw=in.draw.packet_word_offset;
                        const auto view=indexed_standard_input(t,draw);
                        const auto raw=read(view.plane.address,view.plane.bytes);
                        std::vector<uint8_t> pixels(size_t(view.width)*view.height);
                        for_each_indexed_r8(t,raw,draw,[&](Word x, Word y, uint8_t value) {
                            pixels[size_t(y)*view.width+x]=value;
                        });
                        samples.images.push_back({{view.plane.address,view.width,view.height,view.plane.bytes},
                            std::move(pixels),IndexedOrderedSamples::Image::Encoding::r8});
                    } else {
                        // A 1x1 Standard256 color view stores its sole texel at
                        // byte zero. Verify the entire allocation, including padding.
                        const Address base = (Address(t[0])<<8) | (Address(t[1]&255)<<40);
                        const bool srgb = t[3]==0x90100f2e && (t[1]&~255u)==(130u<<20);
                        require((srgb || (t[3]==0x90100fac && (t[1]&~255u)==(56u<<20))) &&
                                !t[2] && !t[4] && t[5]==0x700000 && !t[6] && !t[7],
                                "unsupported_indexed_nearest_image");
                        using Encoding = IndexedOrderedSamples::Image::Encoding;
                        samples.images.push_back({{base,1,1,256},read(base,256),
                                                  srgb ? Encoding::bgra_srgb : Encoding::color});
                    }
                }
                out.sample=std::move(samples);
                return;
            }
            match(layout.direct_images,table.direct_images,image->guest_descriptor);
            match(layout.direct_samplers,table.direct_samplers,sampler->guest_descriptor);
            const auto t = std::span(image->guest_descriptor).first<8>();
            if (indexed_unit_image(t)) {
                require(std::ranges::equal(sampler->guest_descriptor,
                        std::array<Word,4>{0x92,0xfff000,0x06500000,0}),"invalid_indexed_sampler");
                out.sample = IndexedDisplaySample{1,1,read(Address(t[0])<<8,256)};
                return;
            }
            if (const auto bytes = scoped_mip_allocation(t)) {
                require(std::ranges::equal(sampler->guest_descriptor,
                        std::array<Word,4>{0x600,0xfff000,0x06f00000,0}),"invalid_indexed_sampler");
                const Word width = scoped_small_mip_descriptor(t) ? 128 : 512;
                const Word height = scoped_rect_mip_descriptor(t) ? 256 : width;
                out.sample = IndexedDisplaySample{width,height,read(Address(t[0])<<8,bytes)};
                return;
            }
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
    explicit Resolver(const IndexedBindingInputs& inputs,
            IndexedInstanceBounds policy = IndexedInstanceBounds::strict) : in(inputs), bounds(policy) {}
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
