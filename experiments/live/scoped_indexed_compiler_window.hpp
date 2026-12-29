#pragma once

#include "scoped_indexed_draw.hpp"
#include "gpu/indexed_fetch.hpp"
#include "gpu/indexed_bgra.hpp"

namespace ps5::runtime::live_profile {
// One projection, authenticated together with the pass and inventory.
struct IndexedCompilerWindow {
    size_t ordinal;
    IndexedPassBindings pass;
    gpu::SubmissionCapture capture;
    gpu::IndexedFetchLayout vertex_layout, fragment_layout;
};

namespace indexed_detail {
// Only direct descriptors declared by this registered shader can add
// compiler ranges. Keep resource roles identical to the snapshotter.
// Resolver independently compares the imported bindings and push words.
inline void project_direct(const IndexedPassBindings& pass, bool vertex,
                           const gpu::IndexedFetchLayout& layout, auto&& select,
                           const IndexedLiveInventory* display=nullptr) {
    using Source=IndexedOperand::Source;
    auto require = [&](bool ok) {
        if (!ok) throw gpu::Error{"unverified_retained_descriptor",pass.draw};
    };
    const W start=vertex ? 0x8c : 0xc;
    const W resource=get(pass.sh,start-1);
    const W users=((resource>>1)&31) | ((resource>>22)&32);
    require(!(resource>>28) && users<=32);
    require(layout.direct_images.count()==layout.direct_samplers.count() &&
            layout.direct_images.count()<=1 && (!vertex || !layout.direct_images.any()));
    for (W i=0;i<32;++i) {
        const bool image=layout.direct_images[i], buffer=layout.direct_buffers[i];
        if (!image && !buffer && !layout.direct_samplers[i]) continue;
        const W n=image ? 8 : 4;
        require(i%4==0 && i+n<=users);
        std::array<W,8> d{};
        for (W j=0;j<n;++j) d[j]=get(pass.sh,start+i+j);
        if (buffer) {
            const A address=A(d[0]) | (A(d[1]&65535)<<32);
            const W stride=d[1]>>16;
            require(address && !(address%4) && d[2] &&
                    ((stride==16 && (d[3]==0x5204 || d[3]==0x4dfac)) ||
                     (stride==4 && (d[3]==0x1d22c || d[3]==0x39fac))));
            // Mirror Snapshotter::matrix only for the declared four-column
            // vertex input. A split matrix cannot authorize other storage.
            auto role = vertex && d[3]!=0x4dfac ? Source::vertex_input : Source::mapping;
            if (display && vertex && !i && resource==0x30010 && d[2]==4 && d[3]==0x4dfac &&
                layout.buffers==4 && layout.attributes==6 &&
                display->operands().contains({address,64,Source::split_matrix}))
                role=Source::split_matrix;
            select(address,size_t(stride)*d[2],role);
        } else if (image) {
            const auto view=gpu::indexed_bgra_layout(d);
            if (view) select(view->color.address,view->color.bytes,Source::mapping);
            else {
                const auto bytes = gpu::indexed_unit_image(d) ? 256 : gpu::scoped_mip_allocation(d);
                require(display && bytes);
                select(A(d[0])<<8,bytes,Source::mapping);
            }
        } else {
            require(d[1]==0xfff000 && !d[3] &&
                    (((d[0]==0x612 || (display && d[0]==0x600)) && d[2]==0x06f00000) ||
                     (display && d[0]==0x92 && d[2]==0x06500000)));
        }
    }
}

// Retain the requested operand, never its enclosing merged backing. An
// exact duplicate may share a descriptor. validate_ranges rejects partial
// aliases and accounts for the full PS5S framing before payload allocation.
class CompilerRanges {
    const IndexedLiveInventory& inventory;
    size_t offset;
    std::vector<gpu::BufferRange> ranges;
public:
    CompilerRanges(const IndexedLiveInventory& source, size_t draw) : inventory(source), offset(draw) {}

    Bytes select(A address, size_t bytes, IndexedOperand::Source role) {
        if (!inventory.operands().contains({address,bytes,role}))
            throw gpu::Error{"missing_indexed_compiler_operand",offset,address,bytes,"resource"};
        const auto data = gpu::resource_range(address,bytes,inventory.memory());
        if (std::ranges::none_of(ranges,[&](auto r) { return r.address == address && r.bytes == bytes; })) {
            if (ranges.size() >= gpu::max_submission_resources)
                throw gpu::Error{"indexed_compiler_range_limit",offset,address,bytes,"resource"};
            ranges.push_back({address,bytes});
        }
        return data;
    }

    gpu::SubmissionCapture snapshot() {
        const auto& root = inventory.diagnostic();
        const auto extent = [](const gpu::WordBuffer& b) {
            return gpu::BufferRange{b.address,b.words.size()*sizeof(W)};
        };
        std::ranges::sort(ranges,{},&gpu::BufferRange::address);
        gpu::validate_ranges(extent(root.commands),extent(root.vertex),extent(root.fragment),ranges);
        gpu::SubmissionCapture frame{root.origin,root.queue_id,root.sequence,root.submit_pc,
                                     root.commands,root.vertex,root.fragment,{}};
        for (auto [address,n] : ranges) {
            const auto bytes = gpu::resource_range(address,n,inventory.memory());
            frame.resources.push_back({address,{bytes.begin(),bytes.end()}});
        }
        gpu::validate_submission(frame);
        return frame;
    }
};
}

// Bind once to the same immutable inventory used by the mixed reducer.
// Never accept caller-supplied registers or rediscover state at a batch
// boundary. The display and register views borrow the original inventory.
class IndexedCompilerWindows {
    const IndexedLiveInventory& inventory;
    MixedIndexedBindings reduced;
public:
    IndexedCompilerWindows(const IndexedLiveInventory& source, uint64_t target, uint32_t width, uint32_t height, bool display=false)
        : inventory(source), reduced(scoped_mixed_indexed_draws(source,target,width,height,display)) {}
    IndexedCompilerWindows(const IndexedLiveInventory&&, uint64_t, uint32_t, uint32_t, bool=false) = delete;
    const MixedIndexedBindings& bindings() const & { return reduced; }
    const MixedIndexedBindings& bindings() const && = delete;

    IndexedCompilerWindow project(size_t first_ordinal, size_t local, cpu::GuestMemory& memory,
            const services::ScopedShader& registry, const resource_detail::ShaderOwner& owned) const {
        using namespace indexed_detail;
        using Source = IndexedOperand::Source;
        const bool display = first_ordinal >= reduced.plan.pre_wait_count;
        const auto& batches = display ? reduced.suffix : reduced.prefix;
        const auto batch = std::ranges::find(batches,first_ordinal,&IndexedBindingBatch::first_ordinal);
        if (batch == batches.end() || local >= batch->passes.size())
            throw gpu::Error{"invalid_indexed_compiler_window",0};
        const auto ordinal = first_ordinal + local;
        const auto& pass = batch->passes[local];
        if (ordinal >= reduced.plan.draws.size() || reduced.plan.draws.at(ordinal) != pass.draw)
            throw gpu::Error{"mismatched_indexed_compiler_draw",pass.draw};
        CompilerRanges ranges(inventory,pass.draw);
        auto stage_inputs = [&](W slot) {
            const auto stage = program(*reduced.programs,pass.sh,slot == 0xc8,pass.draw);
            const W lo = get(pass.sh,slot), hi = get(pass.sh,slot+1);
            const char* reason = nullptr;
            std::vector<uint8_t> header;
            if (!owned) throw gpu::Error{"missing_indexed_shader_owner",pass.draw};
            const auto active = registry.verified_program(memory,{slot,lo,slot+1,hi},owned,&reason,&header);
            if (!active) throw gpu::Error{reason,pass.draw};
            if (active->record.header != stage.header.address || header != stage.header.bytes ||
                active->record.code != stage.code.address || active->sizes.code != stage.code.bytes.size())
                throw gpu::Error{"mismatched_indexed_shader_header",pass.draw};
            std::vector<uint8_t> current(active->sizes.code);
            if (memory.read(stage.code.address,current) != cpu::CopyResult::ok || current != stage.code.bytes)
                throw gpu::Error{"changed_indexed_shader_code",pass.draw};
            ranges.select(stage.header.address,stage.header.bytes.size(),Source::shader_header);
            ranges.select(stage.code.address,stage.code.bytes.size(),Source::shader_code);
            auto layout = gpu::indexed_fetch_layout(stage.header,slot,lo,hi);
            if (!layout) throw gpu::Error{"unsupported_indexed_compiler_layout",pass.draw};
            project_direct(pass,slot==0xc8,*layout,[&](A a,size_t n,Source source) {
                ranges.select(a,n,source);
            },display ? &inventory : nullptr);
            return *layout;
        };
        const auto vertex = stage_inputs(0xc8), fragment = stage_inputs(8);
        const auto& p = pass.index;
        const auto raw = ranges.select(p.address,p.bytes,Source::mapping);
        if ((p.width != 2 && p.width != 4) || p.bytes != A(p.count)*p.width)
            throw gpu::Error{"unsupported_indexed_compiler_fetch",pass.draw};
        const W resource = get(pass.sh,0x8b);
        const W users = ((resource >> 1)&31) | ((resource >> 22)&32);
        const auto pointer = [&](W slot) {
            if (resource >> 28 || users > 32 || slot+2 > users)
                throw gpu::Error{"short_indexed_compiler_bank",pass.draw};
            return A(get(pass.sh,0x8c+slot)) | (A(get(pass.sh,0x8d+slot)) << 32);
        };
        const auto base = get(pass.uc,0x24a);
        std::vector<W> effective(p.count);
        for (size_t i = 0; i < p.count; ++i) {
            std::memcpy(&effective[i],raw.data()+i*p.width,p.width);
            if (effective[i] > UINT32_MAX-base) throw gpu::Error{"indexed_vertex_overflow",pass.draw};
            effective[i] += base;
        }
        // Replay the same sparse selector and V# walk as capture. The
        // observer can stop early on unsupported descriptors. Require a
        // stream for each distinct (slot, instance) before publishing.
        const A table = pointer(vertex.buffers), attributes = pointer(vertex.attributes);
        size_t descriptors = 0, streams = 0, selectors = 0;
        std::bitset<64> required;
        gpu::observe_indexed_fetch_streams(vertex,table,attributes,effective,p.instances,
            [&](A a, size_t n) {
                // The observer reads every selector before the first V#.
                const auto data = ranges.select(a,n,Source::mapping);
                if (selectors < vertex.semantics.size()) {
                    for (size_t j=0; j<n; j+=4) {
                        const auto attr = load<W>(data,j);
                        required.set((attr&31) + 32*((attr>>26)&1));
                    }
                    selectors += n/4;
                } else ++descriptors;
                return data;
            }, [&](A a, size_t n) {
                ++streams;
                return ranges.select(a,n,Source::vertex_input);
            });
        // A later selector may address a V# outside guest address space,
        // ending observation before its fetch callback. Count it too.
        if (!streams || selectors != vertex.semantics.size() ||
            streams != descriptors || streams != required.count())
            throw gpu::Error{"incomplete_indexed_compiler_fetch",pass.draw};
        return {ordinal,pass,ranges.snapshot(),vertex,fragment};
    }
};
}
