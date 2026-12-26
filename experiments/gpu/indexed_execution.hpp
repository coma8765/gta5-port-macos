#pragma once
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_grid_proof.hpp"

#include "compiled_artifact.hpp"
#include "indexed_grid.hpp"
#include "indexed_attachment.hpp"
#include <filesystem>

namespace ps5::gpu {
struct IndexedExecution {
    std::vector<Resource> writes;
    std::vector<std::size_t> changed_pixels, distinct_rgb;
    std::size_t grids{};
    std::vector<IndexedGridProof> proofs;
};

using IndexedGridRenderer = std::function<std::vector<Resource>(
    const GridStep&, IndexedStreamPosition, std::span<const Snapshot>, IndexedGridHazards&, IndexedGridProof&)>;

// Synchronous, offscreen work only. All shader snapshots borrow the initial
// submission. A new version becomes visible only after a global acquire.
// Queue-label effects and presentation are separate submitter obligations.
inline IndexedExecution execute_indexed_passes(const SubmissionCapture& input, const IndexedQueue& queue,
                                               auto&& render, const IndexedSegments* plan = nullptr,
                                               const IndexedGridRenderer& dispatch = {}) {
    IndexedExecution out;
    std::vector<Snapshot> memory;
    for (const auto& resource : input.resources) memory.push_back({resource.address,resource.bytes});
    // Release labels belong to the submitter. Hide them from all passes,
    // including indirect table resolution, until label execution is modeled.
    for (const auto& step : queue.steps) {
        const auto* sync = std::get_if<SyncStep>(&step);
        if (!sync || sync->kind != SyncStep::release || sync->mask != UINT64_MAX) continue;
        const auto address = sync->address;
        if (address < input.commands.address ? input.commands.address - address < 8 :
            address - input.commands.address < input.commands.words.size()*sizeof(Word))
            throw Error{"indexed_label_alias",sync->offset,address,8};
        std::erase_if(memory,[&](const Snapshot& r) {
            return address < r.address ? r.address - address < 8 : address - r.address < r.data.size();
        });
    }
    const auto packets = inspect({input.commands.words,memory}, RegisterTables::indexed);
    // Only the live queue owner can establish inherited graphics state.
    // An offline capture alone cannot authorize an inline depth call.
    if (std::ranges::any_of(packets, [](const auto& packet) { return packet.opcode == 0x20; }) &&
        (!plan || plan->segments.size() != 1 || &plan->segments.front().queue != &queue ||
         plan->guard_inputs.empty()))
        throw Error{"missing_indexed_guard_proof",0};
    size_t budget = 128u << 20;
    auto stage = [&](Resource result, size_t offset) {
        const auto size = result.bytes.size();
        if (!size || size > budget) throw Error{"indexed_working_set_limit",offset};
        budget -= size;
        if (plan) plan->check_guard_write(result.address,size,offset);
        // The reducer already read all tables from the initial snapshots.
        for (const auto& packet : packets) {
            if (packet.pairs.empty()) continue;
            if (result.address < packet.address ? packet.address - result.address < size :
                result.address - packet.address < packet.pairs.size()*sizeof(Word))
                throw Error{"indexed_write_table_alias",offset,result.address,size};
        }
        auto prior = std::ranges::find(memory,result.address,&Snapshot::address);
        if (prior == memory.end() || prior->data.size() != size)
            throw Error{"indexed_write_extent_mismatch",offset,result.address,size};
        auto current = std::ranges::find(out.writes,result.address,&Resource::address);
        if (current == out.writes.end()) {
            out.writes.push_back(std::move(result));
            prior->data = out.writes.back().bytes;
        } else {
            current->bytes = std::move(result.bytes);
            prior->data = current->bytes;
        }
    };
    bool pending = false, pending_compute = false;
    IndexedGridHazards hazards;
    size_t ordinal = 0;
    for (size_t i=0; i<queue.steps.size(); ++i) {
        const auto& step = queue.steps[i];
        if (auto sync = std::get_if<SyncStep>(&step)) {
            if (sync->kind == SyncStep::blank_flip) throw Error{"indexed_flip_in_offscreen",sync->offset};
            if (sync->kind == SyncStep::acquire && (sync->value == 0x103c0 || sync->value == 0x103e0))
            {
                pending = pending_compute = false;
                hazards.acquire();
            }
            continue;
        }
        if (auto grid = std::get_if<GridStep>(&step)) {
            if (dispatch) {
                if (pending && !pending_compute) throw Error{"missing_indexed_acquire",grid->offset};
                IndexedGridProof proof{};
                auto results = dispatch(*grid,{input.commands.address,out.grids},memory,hazards,proof);
                for (auto& r : results) stage(std::move(r),grid->offset);
                out.proofs.push_back(std::move(proof));
                ++out.grids;
                pending = pending_compute = true;
                continue;
            }
            if (pending) throw Error{"missing_indexed_acquire",grid->offset};
            if (const auto* peer = indexed_fill_peer(queue,i,*grid)) {
                auto results = indexed_fills(input,*grid,*peer,memory);
                stage(std::move(results[0]),grid->offset);
                stage(std::move(results[1]),peer->offset);
                ++i;
                out.grids += 2;
#ifdef __APPLE__
            } else if (indexed_array_grid(*grid)) {
                for (auto& r : indexed_array_copy(input,*grid,memory))
                    stage(std::move(r),grid->offset);
                ++out.grids;
#endif
            } else {
                stage(indexed_grid(input,*grid,memory),grid->offset);
                ++out.grids;
            }
        } else {
            const auto& draw = std::get<IndexedDrawStep>(step);
            const auto offset = draw.indices.draw_offset;
            if (pending) throw Error{"missing_indexed_acquire",offset};
            // Consecutive draws sharing compatible attachments run inside a
            // single encoder. No synchronization or compute step is crossed.
            std::vector<IndexedBatchItem> batch{{&draw,input.commands.address,ordinal++}};
            while (i+1 < queue.steps.size()) {
                auto next = std::get_if<IndexedDrawStep>(&queue.steps[i+1]);
                if (!next || !same_indexed_attachment(draw,*next)) break;
                batch.push_back({next,input.commands.address,ordinal++});
                ++i;
            }
            std::optional<IndexedMeshTargets> mesh;
            if (indexed_mesh_route(draw)) {
                mesh = indexed_mesh_targets(draw,memory);
                size_t remaining = budget;
                for (const auto& target : mesh->targets)
                    for (auto plane : {target.color,target.keys}) {
                        if (plane.bytes > remaining) throw Error{"indexed_working_set_limit",offset};
                        remaining -= plane.bytes;
                        if (plan) plan->check_guard_write(plane.address,plane.bytes,offset);
                    }
            }
            auto pass = render(std::span<const IndexedBatchItem>(batch),std::span<const Snapshot>(memory));
            if (pass.writes.empty()) throw Error{"empty_indexed_draw_result",offset};
            if (mesh) {
                if (pass.writes.size() != 2*mesh->targets.size()) throw Error{"invalid_mesh_outputs",offset};
                for (const auto& target : mesh->targets)
                    for (auto plane : {target.color,target.keys}) {
                        const auto it = std::ranges::find(pass.writes,plane.address,&Resource::address);
                        if (it == pass.writes.end() || it->bytes.size() != plane.bytes)
                            throw Error{"invalid_mesh_outputs",offset,plane.address,plane.bytes};
                        if (plane.address == target.keys.address &&
                            !std::ranges::all_of(it->bytes,[](auto k) { return k == 0xff; }))
                            throw Error{"invalid_mesh_keys",offset,plane.address,plane.bytes};
                    }
            }
            for (auto& write : pass.writes) stage(std::move(write),offset);
            out.changed_pixels.push_back(pass.changed_pixels);
            out.distinct_rgb.push_back(pass.distinct_rgb);
        }
        pending = true;
    }
    if (out.changed_pixels.empty() && !standalone_indexed_grid(queue)) throw Error{"missing_indexed_draw",0};
    return out;
}

// The same queue owner and artifact identity rules apply to offline and
// paused live execution. Legacy single pairs use no stream position.
inline IndexedExecution replay_indexed_passes(const SubmissionCapture& input, const IndexedQueue& queue,
        std::span<const uint8_t> identity, const std::filesystem::path& pack, bool extended,
        const IndexedSegments* plan = nullptr) {
    IndexedGridRenderer dispatch;
    // A mixed pack owns every grid ordinal, including paired operations.
    // Never fall back to a legacy validator on a broken or missing member.
    if (extended && std::filesystem::is_directory(pack) &&
        std::ranges::any_of(std::filesystem::directory_iterator(pack), [](const auto& entry) {
            return entry.path().filename().string().starts_with("grid");
        })) {
        dispatch = [&](const GridStep& grid, IndexedStreamPosition position, auto current,
                       IndexedGridHazards& hazards, IndexedGridProof& proof) {
            return replay_indexed_grid(input,identity,grid,position,current,pack.c_str(),hazards,proof);
        };
    }
    return execute_indexed_passes(input, queue, [&](auto batch, auto current) {
        if (extended) return replay_indexed_batch(input,identity,batch,current,pack.c_str());
        if (batch.size() != 1) throw Error{"missing_indexed_stream_position",batch.front().draw->indices.draw_offset};
        const auto pair = pack / ("pair"+std::to_string(batch.front().ordinal));
        return replay_indexed_draw(input,identity,*batch.front().draw,current,pair.c_str());
    },plan,dispatch);
}
}
