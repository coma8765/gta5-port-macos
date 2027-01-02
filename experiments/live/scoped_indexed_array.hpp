#pragma once

#include "checkpoint/archive.hpp"
#include "services/scoped_map.hpp"
#include "gpu/indexed_standard_input.hpp"
#include "gpu/indexed_bgra.hpp"
#include <map>
#include <stop_token>

namespace ps5::runtime::live_profile {
// Only the paused independent capture records these. The diagnostic PS5S
// is intentionally insufficient to replay a borrowed image on its own.
using gpu::IndexedArrayUse;

// A streamed Standard64KB array may occupy several ordinary mappings.
// The reader consumes complete tiles. A boundary inside a tile, a gap,
// an alias or a different reservation cannot supply a second owner.
inline bool split_array_readable(const cpu::Engine& engine, const services::ScopedMap& mappings,
                                 const services::ScopedVm* vm, uint64_t address, size_t bytes) {
    constexpr size_t tile=65536;
    if (!address || address%tile || !bytes || bytes%tile || bytes>gpu::indexed_array_limit ||
        !vm || !vm->contains(address,bytes) || !mappings.covers_virtual(address,bytes))
        return false;
    for (const auto& m : mappings.query_mappings()) {
        const auto lo=std::max(address,m.address), hi=std::min(address+bytes,m.address+m.size);
        if (lo>=hi) continue;
        if (lo%tile || hi%tile || !m.ordinary() || m.alias_group || !(m.protection&0x10) ||
            !engine.gpu_readable(lo,hi-lo))
            return false;
    }
    return true;
}

// Pin whole padded planes for the lifetime of the journal, but keep only a
// tile in scratch. Re-read at publication so the same storage that supplied
// a Metal texture cannot silently change before labels become visible.
class IndexedArrayInputs {
    using Descriptor = decltype(IndexedArrayUse::descriptor);
    struct Source {
        Descriptor descriptor;
        gpu::IndexedStandardInput layout;
        checkpoint::Digest digest;
    };
    struct Binding { const Source* source; bool complete{}; };
    std::map<gpu::Address,Source> sources;
    std::map<std::pair<size_t,gpu::Word>,Binding> bindings;
    static constexpr size_t tile = 65536;
    // Bound total unique texture storage and verification work separately
    // from the snapshot and shader-buffer budgets.
public:
    static constexpr size_t storage_limit = gpu::indexed_array_limit;
    IndexedArrayInputs() = default;
    IndexedArrayInputs(const IndexedArrayInputs&) = delete;
    IndexedArrayInputs& operator=(const IndexedArrayInputs&) = delete;
private:
    size_t remaining = storage_limit;
    std::stop_token stop;

    checkpoint::Digest walk(const gpu::IndexedStandardInput& layout, auto&& read, auto&& visit) const {
        std::vector<uint8_t> bytes(tile);
        checkpoint::Hash hash;
        for (size_t offset=0; offset<layout.plane.bytes; offset+=tile) {
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            if (!read(layout.plane.address+offset,std::span(bytes)))
                throw std::runtime_error("unreadable_indexed_array");
            hash.add(bytes.data(),tile);
            visit(offset,std::span<const uint8_t>(bytes));
        }
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        return hash.finish();
    }
    static constexpr auto discard = [](auto,auto) {};

public:
    void pin(const IndexedArrayUse& use, std::stop_token cancel, auto&& reserve, auto&& read) {
        const auto& [draw,slot,descriptor] = use;
        const auto layout = gpu::indexed_standard_input(descriptor,draw);
        const auto [address,bytes] = layout.plane;
        if (descriptor[3]!=0xd0900fac || slot%4 || slot>24 || bindings.contains({draw,slot}))
            throw gpu::Error{"invalid_indexed_array_binding",draw};
        if (bindings.empty()) stop=cancel;
        if (stop!=cancel) throw gpu::Error{"invalid_indexed_array_owner",draw};
        auto it = sources.find(address);
        if (it==sources.end()) {
            if (bytes>remaining) throw gpu::Error{"indexed_sample_array_budget",draw,address,bytes,"resource"};
            reserve(address,bytes);
            remaining-=bytes;
            const auto digest=walk(layout,read,discard);
            it=sources.emplace(address,Source{descriptor,layout,digest}).first;
        } else if (it->second.descriptor!=descriptor) {
            throw gpu::Error{"indexed_array_alias",draw};
        }
        bindings.emplace(std::pair{draw,slot},Binding{&it->second});
    }

    void stream(const IndexedArrayUse& use, auto&& read, auto&& upload) {
        const auto it=bindings.find({use.draw,use.slot});
        if (it==bindings.end() || it->second.complete || it->second.source->descriptor!=use.descriptor)
            throw gpu::Error{"unverified_indexed_array",use.draw};
        const auto& source=*it->second.source;
        const auto& layout=source.layout;
        const auto digest=walk(layout,read,[&](size_t offset,auto bytes) {
            const gpu::Word layer=offset/layout.slice_bytes;
            const gpu::Word block=(offset%layout.slice_bytes)/tile;
            const gpu::Word pitch=(layout.width+127)/128;
            const gpu::Word x=(block%pitch)*128, y=(block/pitch)*128;
            const auto width=std::min(128u,layout.width-x), height=std::min(128u,layout.height-y);
            // Identical Standard64KB byte addressing for all 32-bit texels.
            // No channel conversion. Metal interprets these as RGB10A2Unorm.
            const auto pixels=gpu::unpack_indexed_bgra({{0,tile},width,height,false},bytes);
            upload(layer,x,y,width,height,std::span<const uint8_t>(pixels));
        });
        if (digest!=source.digest) throw gpu::Error{"stale_indexed_array",use.draw};
        it->second.complete=true;
    }

    void verify(auto&& read) const {
        for (const auto& [key,binding] : bindings)
            if (!binding.complete) throw gpu::Error{"unbound_indexed_array",key.first};
        for (const auto& [_,source] : sources)
            if (walk(source.layout,read,discard)!=source.digest)
                throw std::runtime_error("stale_indexed_array");
    }
};
}
