#pragma once

#include "gpu/indexed_compute_image.hpp"

namespace ps5::gpu {
struct IndexedGridImage {
    Word binding;
    std::array<Word,8> descriptor;
    bool storage;
    bool active = true;
};
struct IndexedGridViews {
    std::vector<IndexedComputeImage> outputs;
    std::vector<BufferRange> reads, writes;
};

// Single-level float-sampled color views handled by the shared draw
// samplers. They still validate full descriptor fields and DCC planes.
inline bool grid_color_sample(Word binding,const std::array<Word,8>& d) {
    const auto format = (d[1]>>20)&511;
    return binding==3 && ((d[3]==0x91b00f2e && format==56) ||
                          (d[3]==0x91b00fac && (format==71 || (format==77 && !d[6] && !d[7]))) ||
                          (d[3]==0x90900fac && format==71 && !d[6] && !d[7]) ||
                          (d[3]==0x91b0022c && format==23));
}

// Compare the reflected view to the registered Sharp, including all address,
// shape and metadata bits. The compiler expands the alpha select of packed
// 11:11:10 integer views when it lowers those views to a single uint.
inline bool grid_image_matches(std::array<Word,8> raw, const IndexedGridImage& view) {
    // The Standard64KB storage program packs RGB11 into X and half4
    // into four uint channels. Only RGB11 expands RGB1 to RGBA.
    const Word format = (raw[1]>>20)&511;
    if (view.storage && format==71 && (raw[3]>>20)==0x905 &&
        (view.binding!=38 || raw[3]!=0x90500fac)) return false;
    if (view.storage && (format==36 || format==71) && (raw[3]>>20)==0x909) {
        if (view.binding!=38 || raw[3]!=(format==36 ? 0x909003acu : 0x90900facu)) return false;
        raw[3] = 0x90900fac;
    }
    // Typed R16_FLOAT 2D sampling keeps R001. Only uint storage reflection
    // expands the selectors. Never normalize the guest's mip selection.
    if ((raw[1]&0x1ff00000u)==(13u<<20) && raw[3]>>28==9) {
        if (view.binding!=(view.storage ? 38u : 3u) || !indexed_r16_mip_control(raw[3]))
            return false;
        if (view.storage) raw[3]=(raw[3]&~0xfffu)|0xfac;
    }
    // The R16_FLOAT volume write packs a single half in the shader. Only
    // the binding-42 storage view expands the guest R001 selectors to RGBA.
    if (view.storage && (raw[1]&0x1ff00000u)==(13u<<20) && raw[3]>>28==0xa) {
        if (view.binding!=42 || raw[3]!=0xa1b00204) return false;
        raw[3]=0xa1b00fac;
    }
    if ((raw[1]&0x1ff00000u)==(34u<<20) &&
        ((view.binding==10 && !view.storage && raw[3]==0x91b003ac) ||
         (view.binding==39 && view.storage && raw[3]==0xd1b003ac)))
        raw[3] |= 0xc00;
    return raw==view.descriptor;
}

// A flattened SRT is a permutation of declared extended table entries.
// Check complete descriptors, never individual matching words from the
// surrounding capture. A compiled inline sampler has no memory address.
inline void validate_grid_table(const IndexedDescriptorLayout& layout,
        const IndexedComputeBuffers& buffers,std::span<const Snapshot> memory,
        std::span<const Word> flat,std::span<const std::array<Word,4>> samplers,size_t at,
        const std::vector<bool>& flat_active={}, const std::vector<bool>& sampler_active={}) {
    const auto src = resource_range(buffers.eud.address,buffers.eud.bytes,memory);
    if (src.size()!=layout.words*4 || flat.size()>layout.words || flat.size()%4)
        throw Error{"invalid_grid_table",at};
    auto matches = [&](Word index,const Word* d,size_t words) {
        return index+words<=layout.words && !std::memcmp(src.data()+index*4,d,words*4);
    };
    if ((!flat_active.empty() && flat_active.size()!=flat.size()) ||
        (!sampler_active.empty() && sampler_active.size()!=samplers.size()))
        throw Error{"invalid_grid_activity",at};
    for (size_t i=0;i<samplers.size();++i) {
        const auto& s=samplers[i];
        if (!sampler_active.empty() && !sampler_active[i]) {
            if (s!=std::array<Word,4>{}) throw Error{"invalid_grid_activity",at};
            continue;
        }
        if (s==std::array<Word,4>{0x92,0xfff000,0x5500000,0}) continue;
        if (std::ranges::find(buffers.direct_samplers,s)!=buffers.direct_samplers.end()) continue;
        if (!std::ranges::any_of(layout.samplers,[&](Word i){return matches(i,s.data(),4);}))
            throw Error{"unverified_grid_sampler",at};
    }
    std::array<bool,128> used{};
    for (size_t pos=0;pos<flat.size();) {
        if (!flat_active.empty() && !flat_active[pos]) {
            for (size_t i=0;i<4;++i)
                if (flat_active[pos+i] || flat[pos+i]) throw Error{"invalid_grid_activity",at};
            pos+=4;
            continue;
        }
        auto consume = [&](const auto& offsets,size_t width) {
            if (width>flat.size()-pos) return false;
            if (!flat_active.empty())
                for (size_t i=0;i<width;++i) if (!flat_active[pos+i]) return false;
            for (Word i : offsets) {
                if (i>=used.size() || used[i] || !matches(i,flat.data()+pos,width)) continue;
                used[i]=true;
                pos+=width;
                return true;
            }
            return false;
        };
        if (!consume(layout.images,8) && !consume(layout.buffers,4) && !consume(layout.samplers,4))
            throw Error{"unverified_flattened_grid_table",at};
    }
}

inline IndexedGridViews resolve_grid_views(const SubmissionCapture& capture, const GridStep& grid,
        std::span<const Snapshot> current, const IndexedComputeBuffers& buffers,
        std::span<const IndexedGridImage> requests) try {
    auto require = [&](bool ok, const char* reason) {
        if (!ok) throw Error{reason,grid.offset,0,0,"resource"};
    };
    const auto p = bind_indexed_program(capture.resources,grid);
    const auto layout = captured_compute_layout(p.header_address,p.header);
    require(layout && layout->words && buffers.eud.bytes==layout->words*4 &&
            !requests.empty() && requests.size()<=16,"invalid_mixed_image_layout");
    const auto count = (register_value(grid.registers,0x2e13).value_or(0)>>1)&31;
    const auto table = resource_range(buffers.eud.address,buffers.eud.bytes,current);
    std::array<Word,160> source{};
    for (Word i=0;i<count;++i) {
        auto value = register_value(grid.registers,0x2e40+i);
        require(value.has_value(),"missing_indexed_compute_user");
        source[i]=*value;
    }
    std::memcpy(source.data()+32,table.data(),table.size());
    IndexedGridViews result;
    std::vector<BufferRange> inputs{{p.header_address,p.header.size()},{p.code_address,p.code.size()},
        {capture.commands.address,capture.commands.words.size()*4},buffers.eud};
    inputs.insert(inputs.end(),buffers.reads.begin(),buffers.reads.end());
    auto overlap = [](BufferRange a, BufferRange b) {
        return a.address<b.address ? b.address-a.address<a.bytes : a.address-b.address<b.bytes;
    };
    auto plane = [&](BufferRange r, bool write) {
        if (!r.bytes) return;
        check_resource_range(r.address,r.bytes);
        auto intersects = [&](BufferRange b){ return overlap(r,b); };
        require(!std::ranges::any_of(result.writes,intersects) &&
                !std::ranges::any_of(buffers.writes,intersects) &&
                (!write || (!std::ranges::any_of(inputs,intersects) &&
                            !std::ranges::any_of(result.reads,intersects))),"indexed_compute_image_alias");
        if (write) {
            auto it = std::ranges::find(current,r.address,&Snapshot::address);
            require(it!=current.end() && it->data.size()==r.bytes,"indexed_write_extent_mismatch");
            result.writes.push_back(r);
        } else result.reads.push_back(r);
    };
    // Selected subresources must be disjoint, even in the shared tile
    // tail. No other image type may participate in this exception.
    struct MipAccess {
        BufferRange range;
        Word levels{};
        bool read{}, write{};
    };
    std::vector<MipAccess> mips;
    auto mip = [&](BufferRange range, Word level, bool storage) {
        auto it = std::ranges::find_if(mips,[&](const auto& m) {
            return m.range.address == range.address && m.range.bytes == range.bytes;
        });
        if (it == mips.end()) {
            mips.push_back({range});
            it = mips.end()-1;
        }
        const Word bit = 1u << level; // bounded by indexed_r16_mip
        require(!(it->levels & bit),"indexed_compute_image_alias");
        it->levels |= bit;
        if (storage) it->write = true;
        else it->read = true;
    };
    std::array<bool,160> used{};
    for (const auto& view : requests) {
        const auto& d = view.descriptor;
        if (!view.active) {
            require(!view.storage && view.binding==3 && d==std::array<Word,8>{},"invalid_grid_activity");
            continue;
        }
        // Equal read-only colors can occupy several registered slots.
        // Require exact multiset equality for these bit-identical slots,
        // consuming one occurrence per active reflected read. Never use
        // this exception for storage or normalized descriptors.
        const bool repeated = !view.storage && grid_color_sample(view.binding,d);
        size_t matches = 0;
        bool matched = false;
        auto match = [&](Word base,const auto& images,const auto& rw) {
            for (Word i : images) {
                if (bool(std::ranges::find(rw,i)!=rw.end())!=view.storage) continue;
                require(i+8<=(base ? layout->words : count),"invalid_indexed_compute_users");
                std::array<Word,8> raw;
                std::copy_n(source.begin()+base+i,8,raw.begin());
                if (!grid_image_matches(raw,view)) continue;
                ++matches;
                if (repeated && (matched || used[base+i])) continue;
                require(!matched && !used[base+i],"ambiguous_indexed_compute_image");
                used[base+i]=matched=true;
            }
        };
        match(0,layout->direct_images,layout->direct_rw_images);
        match(32,layout->images,layout->rw_images);
        if (repeated && matches) {
            const auto reflected = std::ranges::count_if(requests,[&](const IndexedGridImage& r) {
                return r.active && !r.storage && r.binding==view.binding && r.descriptor==d;
            });
            require(matches==size_t(reflected),"ambiguous_indexed_compute_image");
        }
        require(matched,"unverified_indexed_compute_image");
        if (view.storage) {
            auto image = indexed_storage_view(d,current);
            if (image.layout == IndexedComputeImage::Layout::tiled_r16_mip)
                mip(image.range,image.level,true);
            else {
                plane(image.range,true);
                plane(image.keys,true);
            }
            result.outputs.push_back(image);
        } else if ((d[1]&0x1ff00000u)==(13u<<20) && d[3]>>28==9) {
            const auto v = indexed_r16_mip(d);
            const auto bytes = resource_range(v.address,v.bytes,current);
            auto it = std::ranges::find(current,v.address,&Snapshot::address);
            require(it!=current.end() && it->data.size()==bytes.size(),"missing_grid_sample");
            mip({v.address,v.bytes},v.level,false);
        } else {
            // Match the draw sampler's full uncompressed R_X extent,
            // including padding even for a single float4 texel.
            if (repeated && ((d[1]>>20)&511)==77) {
                const auto layout = indexed_plain_rgba32_image(d);
                (void)resource_range(layout.address,layout.size,current);
            }
            if (repeated && d[3]==0x90900fac) {
                const auto layout = indexed_float_sample_ranges(d);
                (void)resource_range(layout.address,layout.bytes,current);
            }
            // Track the whole captured range covering each plane, including
            // its padding. The sampler independently checks the typed extent.
            auto read = [&](Address a) {
                auto it=std::ranges::find_if(current,[&](const Snapshot& r) {
                    return a>=r.address && a-r.address<r.data.size();
                });
                require(a && it!=current.end(),"missing_grid_sample");
                plane({it->address,it->data.size()},false);
            };
            read((Address(d[0])<<8)|(Address(d[1]&255)<<40));
            if (d[6]&0xffffff) read((Address(d[7])<<16)|(Address(d[6]>>24)<<8));
        }
    }
    // Check the complete allocation against every other binding, regardless
    // of reflection order. Only the journal entry is shared between levels.
    for (const auto& m : mips) {
        plane(m.range,m.write);
        if (m.write && m.read) result.reads.push_back(m.range);
    }
    require(!result.outputs.empty() &&
            result.outputs.size()==layout->direct_rw_images.size()+layout->rw_images.size(),
            "missing_grid_storage_image");
    return result;
} catch (Error& error) {
    error.offset=grid.offset;
    throw;
}
}
