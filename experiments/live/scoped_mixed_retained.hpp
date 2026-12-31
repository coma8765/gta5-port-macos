#pragma once

#include "scoped_indexed_live.hpp"
#include "scoped_indexed_metal.hpp"

#include "scoped_indexed_context_wire.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <deque>
#include <tuple>

namespace ps5::runtime::live_profile {
namespace retained_detail {
inline void active(std::stop_token stop) {
    if (stop.stop_requested()) throw std::runtime_error("cancelled");
}

inline bool same_target(const gpu::IndexedAttachment& a, const gpu::IndexedAttachment& b) {
    auto same = [](auto x, auto y) { return x.address == y.address && x.bytes == y.bytes; };
    return same(a.color,b.color) && same(a.keys,b.keys) && a.format == b.format &&
           a.width == b.width && a.height == b.height && a.row_bytes == b.row_bytes;
}

inline bool same_pass(const IndexedPassBindings& a, const IndexedPassBindings& b) {
    auto key = [](const gpu::DrawPacket& p) {
        return std::tie(p.base,p.address,p.bytes,p.predicate,p.capacity,p.first,p.count,p.width,
                        p.instances,p.initiator,p.automatic,p.predicated);
    };
    return a.draw == b.draw && key(a.index) == key(b.index) &&
           a.cx == b.cx && a.sh == b.sh && a.uc == b.uc;
}

// The PS5S digest covers the original command segment and selected
// operands. Bind overflow bytes and access roles once per retained run.
inline gpu::IndexedManifestHash inventory_digest(const IndexedLiveInventory& inventory) {
    std::vector<uint8_t> data;
    auto append=[&](uint64_t n) {
        for (int i=0;i<8;++i) data.push_back(uint8_t(n>>(8*i)));
    };
    auto digest=[](std::span<const uint8_t> bytes) {
        gpu::IndexedManifestHash hash;
        CC_SHA256(bytes.data(),static_cast<CC_LONG>(bytes.size()),hash.data());
        return hash;
    };
    append(inventory.memory().size());
    for (const auto& r : inventory.memory()) {
        append(r.address);
        append(r.data.size());
        const auto hash=digest(r.data);
        data.insert(data.end(),hash.begin(),hash.end());
    }
    append(inventory.operands().size());
    for (auto [a,n,source] : inventory.operands()) {
        append(a);
        append(n);
        append(static_cast<uint64_t>(source));
    }
    return digest(data);
}

inline auto compiler(const auto& run, const IndexedCompilerTools& tools, size_t first=0) {
    return [hash=inventory_digest(run.inventory),stop=run.stop,tools,first,total=first+run.offsets.size(),
            batch=std::unique_ptr<IndexedWindowBatch>{},next=first](
            const IndexedCompilerWindow& w, const gpu::IndexedPairRequest& request) mutable {
        active(stop);
        const auto context=indexed_context_wire(w.ordinal,w.pass,hash);
        if (w.ordinal!=next || next>=total || request.ordinal!=w.ordinal || request.offset!=w.pass.draw ||
            !same_pass(w.pass,decode_indexed_context(w.capture,w.ordinal,context)))
            throw std::runtime_error("indexed_window_selection_mismatch");
        if (!((next-first)%gpu::max_submission_resources))
            batch=std::make_unique<IndexedWindowBatch>(tools,next,
                    std::min(total-next,gpu::max_submission_resources),stop);
        auto pair=batch->compile(w.capture,request,context);
        ++next;
        return pair;
    };
}

// Check every batch before allocating Metal objects. A compiler window is
// never a render boundary. Only a contiguous prefix can retain one image.
inline std::vector<IndexedPassRaster> preflight(const MixedIndexedBindings& bindings,
        std::span<const size_t> offsets, const indexed_detail::Bank& inherited,
        const gpu::IndexedAttachment& target, std::stop_token stop) {
    active(stop);
    const auto& plan = bindings.plan;
    if (!plan.handle || plan.offscreen_draw || plan.offscreen_dispatch || offsets.empty() ||
        offsets.size() != plan.pre_wait_count || offsets.size() >= plan.draws.size() ||
        plan.draws.size() > 4096 || !std::ranges::equal(offsets,std::span(plan.draws).first(offsets.size())) ||
        offsets.back() >= plan.render_wait || plan.draws[offsets.size()] <= plan.render_wait ||
        !target.color.bytes || target.color.bytes > (4u<<20))
        throw std::runtime_error("invalid_retained_prefix");
    for (const auto& effect : plan.effects)
        if (effect.offset >= offsets.front() && effect.offset <= offsets.back())
            throw gpu::Error{"interrupted_retained_pass",effect.offset};
    for (auto at : plan.dispatches)
        if (at >= offsets.front() && at <= offsets.back())
            throw gpu::Error{"interrupted_retained_pass",at};

    std::vector<IndexedPassRaster> raster;
    raster.reserve(offsets.size());
    size_t remaining = gpu::generic_vertex_budget;
    for (const auto& batch : bindings.prefix) {
        if (batch.first_ordinal != raster.size() || batch.passes.empty() ||
            batch.passes.size() > gpu::max_submission_resources || batch.passes.size() > offsets.size()-raster.size())
            throw std::runtime_error("invalid_retained_batch");
        for (const auto& pass : batch.passes) {
            active(stop);
            const size_t ordinal = raster.size();
            const auto& index = pass.index;
            if (pass.draw != offsets[ordinal] || (ordinal && pass.draw <= offsets[ordinal-1]) ||
                !index.instances || !index.count || index.count > remaining/index.instances)
                throw gpu::Error{"invalid_retained_draw",pass.draw};
            remaining -= size_t(index.count)*index.instances;
            if (!same_target(resolve_indexed_attachment(pass,true),target))
                throw gpu::Error{"indexed_attachment_change",pass.draw};
            raster.push_back(indexed_pass_raster(pass,target,inherited));
        }
    }
    if (raster.size() != offsets.size()) throw std::runtime_error("incomplete_indexed_prefix");
    return raster;
}

inline gpu::IndexedPairRequest request(const IndexedCompilerWindow& window, size_t ordinal, const IndexedPassBindings& pass,
        const IndexedPassRaster& state, const IndexedLiveInventory& inventory, bool display=false) {
    const auto& capture = window.capture;
    const auto& root = inventory.diagnostic();
    if (window.ordinal != ordinal || !same_pass(window.pass,pass) ||
        capture.origin != root.origin || capture.queue_id != root.queue_id || capture.sequence != root.sequence ||
        capture.submit_pc != root.submit_pc || capture.commands != root.commands ||
        capture.vertex != root.vertex || capture.fragment != root.fragment)
        throw gpu::Error{"mismatched_retained_window",pass.draw};
    auto verify = [&](bool vertex,const auto& layout) {
        indexed_detail::project_direct(pass,vertex,layout,[&](auto a,auto n,auto role) {
            if (!inventory.operands().contains({a,n,role}) ||
                std::ranges::none_of(capture.resources,[&](const auto& r) {
                    return r.address==a && r.bytes.size()==n;
                }))
                throw gpu::Error{"unverified_retained_descriptor",pass.draw,a,n,"resource"};
        },display ? &inventory : nullptr);
    };
    verify(true,window.vertex_layout);
    verify(false,window.fragment_layout);
    gpu::validate_submission(capture,gpu::Layout::disjoint);
    for (const auto& [address,bytes] : capture.resources) {
        const auto expected = gpu::resource_range(address,bytes.size(),inventory.memory());
        if (!std::ranges::equal(bytes,expected))
            throw gpu::Error{"changed_indexed_binding",pass.draw,address,bytes.size(),"resource"};
    }
    const auto vs = indexed_detail::program(capture,pass.sh,true,pass.draw);
    const auto ps = indexed_detail::program(capture,pass.sh,false,pass.draw);
    return {ordinal,pass.draw,pass.index,indexed_detail::get(pass.uc,0x24a),vs.entry,ps.entry,
            state.target_mask,state.shader_mask,state.export_formats};
}
inline auto prepare_layers(id<MTLCommandQueue> queue, const auto& run,
        const gpu::IndexedAttachment& attachment, std::span<const IndexedBindingBatch> batches,
        std::span<const IndexedPassRaster> raster, auto&& authenticate) {
    if (batches.empty() || raster.empty() || raster.size()!=run.offsets.size())
        throw std::runtime_error("incomplete_indexed_layers");
    const auto first = batches.front().first_ordinal;
    // Modules and immutable inventory outlive all synchronous encodes.
    // Never retain a second copy of shared streams or images per draw.
    auto layers = std::make_shared<gpu::IndexedLayers>();
    layers->target = attachment;
    const auto& target = layers->target;
    auto& modules = layers->modules;
    auto& draws = layers->draws;
    draws.reserve(raster.size());
    // Function reuse is local to this queue and device, after per-draw
    // authentication. Descriptors and push data are never cached.
    using Key = std::array<std::vector<uint8_t>,4>;
    std::map<Key,gpu::IndexedFunctions> functions;
    // Cap retained payload across all windows, independently of the
    // per-projection PS5S and per-draw resource limits.
    size_t remaining = 128u << 20;
    auto charge = [&](size_t bytes) {
        if (bytes > remaining) throw std::runtime_error("retained_indexed_input_limit");
        remaining -= bytes;
    };
    auto charge_module = [&](const gpu::CompiledModule& m) {
        charge(m.spirv.size()*4);
        charge(m.push_constants.size());
        charge(m.shader_data_user_words.size()*4);
        charge(m.specialization.size()*sizeof(gpu::CompiledSpecialization));
        charge(m.vertex_attributes.size()*sizeof(gpu::CompiledVertexAttribute));
        for (const auto& a : m.vertex_attributes) charge(a.guest_descriptor.size()*4);
        charge(m.bindings.size()*sizeof(gpu::CompiledBinding));
        for (const auto& b : m.bindings) {
            charge(b.guest_descriptor.size()*4);
            charge(b.buffer_extent.size()*4);
            charge(b.buffer_read_bound.size()*4);
            charge(b.buffer_written.size());
            charge(b.buffer_atomic.size());
            charge(b.image_samplers.size()*8);
        }
    };
    for (const auto& batch : batches) {
        for (size_t local = 0; local < batch.passes.size(); ++local) {
            active(run.stop);
            const auto ordinal = batch.first_ordinal+local;
            const auto& pass = batch.passes[local];
            if (ordinal != first+draws.size() || draws.size() >= raster.size() ||
                pass.draw != run.offsets[draws.size()])
                throw gpu::Error{"invalid_indexed_batch_order",pass.draw};
            const auto& state = raster[draws.size()];
            auto window = run.project(batch.first_ordinal,local);
            const auto identity = request(window,ordinal,pass,state,run.inventory,pass.draw>run.bindings.plan.render_wait);
            charge(window.capture.resources.size()*sizeof(gpu::Snapshot));
            std::vector<gpu::Snapshot> selected;
            selected.reserve(window.capture.resources.size());
            for (const auto& r : window.capture.resources)
                selected.push_back({r.address,gpu::resource_range(r.address,r.bytes.size(),run.inventory.memory())});
            active(run.stop);
            auto pair = authenticate(std::as_const(window),identity);
            active(run.stop);
            const auto& d = pair.draw;
            if (d.vertex.stage != gpu::CompiledStage::vertex || d.fragment.stage != gpu::CompiledStage::fragment ||
                d.first_vertex != identity.base_vertex || d.vertex_count != pass.index.count)
                throw gpu::Error{"mismatched_retained_pair",pass.draw};
            charge_module(d.vertex);
            charge_module(d.fragment);
            const auto& draw = modules.emplace_back(std::move(pair.draw));
            const IndexedPassRequest r{window.capture,pass,ordinal,target,{},{run.journal,target,pass.draw},{}};
            auto inputs = indexed_binding_inputs(r,draw);
            // Replace every callback borrowing the transient request. Both
            // readers retain only the projected spans from the inventory.
            inputs.dcc_sample = {};
            auto views = std::make_shared<const std::vector<gpu::Snapshot>>(std::move(selected));
            inputs.read = indexed_binding_reader(views,pass.draw,
                [stop=run.stop,memory=r.memory](auto address,auto data) {
                    active(stop);
                    memory.read_ordered_image(address,data);
                });
            inputs.read_vertex = indexed_binding_reader(views,pass.draw,
                [stop=run.stop,memory=r.memory](auto address,auto data,auto role) {
                    active(stop);
                    memory.read_ordered_vertex(address,data,role);
                });
            auto matches=[](const auto& a,const auto& b) {
                return a.direct_buffers==b.direct_buffers && a.direct_images==b.direct_images &&
                       a.direct_samplers==b.direct_samplers;
            };
            if (!matches(inputs.vertex.layout,window.vertex_layout) ||
                !matches(inputs.fragment.layout,window.fragment_layout))
                throw gpu::Error{"unverified_retained_descriptor",pass.draw};
            Key key{pair.vertex.source,pair.vertex.abi,pair.fragment.source,pair.fragment.abi};
            auto [it,added] = functions.try_emplace(std::move(key));
            if (added) {
                for (const auto& bytes : it->first) charge(bytes.size());
                it->second = gpu::indexed_pair_functions(queue.device,pair);
            }
            const auto& f = it->second;
            gpu::IndexedBatchItem item{f.vertex,f.fragment,nil,f.fragment_abi,
                state.target_mask,state.shader_mask,state.export_formats,state.blend,
                state.raster,state.clockwise,state.cull_back};
            draws.push_back({target,std::move(item),f.vertex_abi,std::move(inputs)});
        }
    }
    active(run.stop);
    if (draws.size()!=raster.size()) throw std::runtime_error("incomplete_indexed_layers");
    return layers;
}
} // namespace retained_detail

// The owner supplies the same compiler windows as the mixed reducer and a
// trusted importer verifying the receipt against the window and request.
// The legacy single-capture pin cannot authenticate a projected draw.
// Only the caller owns the initial plane, dense producer and publication.
inline std::vector<uint8_t> replay_mixed_retained(id<MTLCommandQueue> queue,
        const MixedIndexedRun& run, const gpu::IndexedAttachment& target,
        std::span<const uint8_t> initial, auto&& authenticate) {
    using namespace retained_detail;
    active(run.stop);
    if (!queue.device.hasUnifiedMemory || !run.project ||
        run.work.frame != &run.inventory.diagnostic() || initial.size() != target.color.bytes)
        throw std::runtime_error("invalid_retained_inputs");
    const auto raster = preflight(run.bindings,run.offsets,run.inherited,target,run.stop);

    auto layers = prepare_layers(queue,run,target,run.bindings.prefix,raster,authenticate);
    auto pixels = gpu::replay_retained_indexed_batch(queue,initial,layers->draws);
    active(run.stop);
    if (pixels.size() != initial.size()) throw std::runtime_error("invalid_indexed_pass_result");
    return pixels;
}
}
