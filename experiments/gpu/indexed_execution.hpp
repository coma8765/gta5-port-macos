#pragma once
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_visibility.hpp"
#include "gpu/indexed_grid_proof.hpp"
#include "gpu/indexed_limits.hpp"

#include "compiled_artifact.hpp"
#include "indexed_grid.hpp"
#include "indexed_attachment.hpp"
#include <filesystem>
#include <ranges>
#include <map>
#include <set>

namespace ps5::gpu {
struct IndexedExecution {
    std::vector<Resource> writes;
    std::vector<std::size_t> changed_pixels, distinct_rgb;
    std::size_t grids{};
    std::vector<IndexedGridProof> proofs;
    std::vector<IndexedVisibility> occlusion;
};

using IndexedGridRenderer = std::function<std::vector<Resource>(
    const GridStep&, IndexedStreamPosition, std::span<const Snapshot>, IndexedGridHazards&, IndexedGridProof&)>;

// Validate the original V#s as well as the program and the destination.
// Execution checks current bytes. The journal independently reconstructs
// the same clear from its paused capture and protects any scalar source.
struct IndexedMetadataFill {
    Word value;
    BufferRange constants{};
};

inline std::optional<IndexedMetadataFill> indexed_metadata_fill(const SubmissionCapture& capture,
        const GridStep& grid, const IndexedGridProof& proof, std::span<const Snapshot> memory,
        BufferRange backing) {
    if (proof.image || !proof.images.empty() || proof.offset != grid.offset ||
        proof.segment != capture.commands.address) return {};
    if (proof.accesses.size() == 1) {
        const auto& store = proof.accesses.front();
        if (store.read || !store.written || store.specialized ||
            store.descriptor != indexed_cmask_descriptor(grid,backing)) return {};
        return IndexedMetadataFill{indexed_fills_detail::inline_fill_word(capture,grid,memory)};
    }
    if (proof.accesses.size() != 2) return {};
    const auto& read = proof.accesses[0];
    const auto& store = proof.accesses[1];
    if (!read.read || read.written || store.read || !store.written || store.specialized) return {};
    for (Word i=0; i<4; ++i)
        if (register_value(grid.registers,0x2e40+i) != store.descriptor[i] ||
            register_value(grid.registers,0x2e44+i) != read.descriptor[i]) return {};
    const auto fill = indexed_fills_detail::resolve(capture,grid,memory,false);
    if (fill.output.address != backing.address || fill.output.bytes != backing.bytes) return {};
    Word value;
    std::memcpy(&value,fill.value.data(),sizeof(value));
    return IndexedMetadataFill{value,fill.constants};
}

// Charge every staged version, including replacements. Only the final
// version of each range is presented to the separate guest write journal.
struct IndexedVersionBudget {
    size_t remaining = 256u << 20;

    // A wide geometry pass may write six color planes plus DB. Only
    // those validated outputs may use this additional allowance.
    size_t geometry_remaining = indexed_range_payload_limit;

    // Bound replacement traffic separately from the final write journal.
    size_t replacement_remaining = indexed_range_payload_limit;

    // Only post-depth passes with a validated wait/grid/draw/wait scanout can reserve this budget.
    // Multiple passes can replace the same tile backing, so version traffic
    // is bounded independently of the smaller final publication budget.
    static constexpr IndexedVersionBudget postprocess() {
        return {9 * indexed_range_payload_limit,0,0};
    }
    void charge(size_t bytes, size_t offset, bool geometry = false, bool replacement = false) {
        const auto extra = geometry ? std::min(geometry_remaining,bytes) : 0;
        const auto reuse = replacement ? std::min(replacement_remaining,bytes-extra) : 0;
        if (!bytes || bytes > indexed_range_payload_limit || bytes-extra-reuse > remaining)
            throw Error{"indexed_working_set_limit",offset};
        geometry_remaining -= extra;
        replacement_remaining -= reuse;
        remaining -= bytes-extra-reuse;
    }
};

// The queue owner validates the registered slot. Replay withholds both
// planes from all earlier passes, then grants a single direct CMASK write
// and a display pass, optionally followed by a synchronized overlay batch.
struct IndexedDisplayTail {
    const GridStep* grid{};
    const IndexedDrawStep* draw{};
    // First draw and length of each independently acquired display batch.
    std::map<const IndexedDrawStep*,size_t> overlays;
    std::set<const IndexedDrawStep*> intermediate;
    Snapshot color{}, mask{};
    std::array<Word,4> descriptor{};
    bool postprocess{};
};

// Offscreen targets are permitted only inside guarded intermediate
// phases. The final batch must still match the registered display.
inline bool intermediate_indexed_target(const IndexedSegments& plan, size_t at,
        const IndexedDrawStep& base, const IndexedDrawStep& draw) {
    return !plan.overlay_waits.empty() && plan.repeated_wait && at > plan.repeated_wait->offset &&
           at < plan.overlay_waits.back().offset && !same_indexed_display_attachment(base,draw);
}

inline IndexedDisplayTail reserve_indexed_display_tail(const SubmissionCapture& input,
        const IndexedQueue& queue, const IndexedSegments& plan, Address selected,
        std::vector<Snapshot>& memory) {
    const Error invalid{"invalid_indexed_display_tail",0};
    if (!selected || !plan.wait || !plan.repeated_wait || !plan.flip || plan.existing_display ||
        plan.segments.empty() || &plan.segments.front().queue!=&queue || !plan.copies.empty() ||
        plan.skipped_context_pairs || queue.skipped_context_pairs) throw invalid;
    const auto& root = plan.segments.front();
    const auto& terminal = plan.segments.back();
    const auto& first = *plan.wait;
    const auto& last = *plan.repeated_wait;
    if (root.address!=input.commands.address || root.words!=input.commands.words.size() ||
        terminal.consumed!=terminal.words || first.offset<terminal.offset || first.offset>=last.offset ||
        last.offset>=plan.flip->offset || plan.flip->offset-terminal.offset>=terminal.words ||
        !first.handle || first.handle!=last.handle || first.index!=last.index ||
        first.handle!=plan.flip->handle || first.index!=plan.flip->buffer || plan.flip->mode!=1)
        throw invalid;
    IndexedDisplayTail tail;
    auto boundary = last.offset;
    for (const auto& wait : plan.overlay_waits) {
        if (wait.offset <= boundary || wait.offset >= plan.flip->offset ||
            wait.handle != first.handle || wait.index != first.index) throw invalid;
        boundary = wait.offset;
    }
    bool acquired = false, overlay_acquired = false, final_overlay = false;
    const IndexedDrawStep* batch = nullptr;
    size_t phase = 0;
    bool phase_drawn = false;
    size_t draws = 0;
    // Controls use logical offsets. Queue steps and shader identity retain
    // physical offsets, including when growth moves the tail into a child.
    size_t consumed = 0;
    for (const auto& segment : plan.segments) {
        if (!segment.consumed || segment.consumed>segment.words || segment.offset!=consumed ||
            segment.words>max_submission_words-consumed || segment.queue.skipped_context_pairs)
            throw invalid;
        consumed += segment.consumed;
        for (const auto& step : segment.queue.steps) {
            if (const auto* sync = std::get_if<SyncStep>(&step)) {
                if (sync->offset>=segment.consumed) throw invalid;
                const auto at = segment.offset + sync->offset;
                if (batch) {
                    batch = nullptr;
                    overlay_acquired = false;
                }
                if (sync->kind==SyncStep::acquire && graphics_scratch_acquire(sync->value)) {
                    if (at > first.offset && at < last.offset) acquired = true;
                    if (at > last.offset && at < plan.flip->offset) {
                        if (phase < plan.overlay_waits.size() && at > plan.overlay_waits[phase].offset) {
                            if (!phase_drawn) throw invalid;
                            ++phase;
                            phase_drawn = false;
                        }
                        overlay_acquired = true;
                    }
                }
                continue;
            }
            const auto* draw = std::get_if<IndexedDrawStep>(&step);
            if (draw) ++draws;
            const auto local = draw ? draw->indices.draw_offset : std::get<GridStep>(step).offset;
            if (local>=segment.consumed) throw invalid;
            const auto at = segment.offset + local;
            if (at < first.offset && !tail.grid) {
                if (draw && !tail.postprocess && indexed_post_depth_route(*draw)) {
                    (void)indexed_post_depth_layout(*draw);
                    tail.postprocess = true;
                }
                continue;
            }
            if (at > last.offset) {
                if (!acquired || !overlay_acquired || !plan.before_flip || at>=plan.flip->offset ||
                    !draw || !tail.draw || (phase < plan.overlay_waits.size() &&
                    at >= plan.overlay_waits[phase].offset)) throw invalid;
                phase_drawn = true;
                if (intermediate_indexed_target(plan,at,*tail.draw,*draw)) {
                    if (indexed_geometry_route(*draw) || indexed_mesh_route(*draw) || indexed_dual_route(*draw) ||
                        indexed_post_depth_route(*draw) || draw->occlusion_address ||
                        (batch && !same_indexed_attachment(*batch,*draw))) throw invalid;
                    const auto target = indexed_attachment(*draw,memory);
                    const auto screen = indexed_display_attachment(*tail.draw,selected);
                    for (auto plane : {target.color,target.keys}) {
                        if (!plane.bytes) continue;
                        for (auto reserved : {screen.color,screen.keys})
                            if (plane.address < reserved.address ? reserved.address-plane.address < plane.bytes :
                                plane.address-reserved.address < reserved.bytes) throw invalid;
                        (void)resource_range(plane.address,plane.bytes,memory);
                    }
                    if (!batch) batch = draw;
                    tail.intermediate.insert(draw);
                } else {
                    if (!same_indexed_display_attachment(*tail.draw,*draw) ||
                        (batch && !tail.overlays.contains(batch))) throw invalid;
                    if (!batch) {
                        if (final_overlay) throw invalid;
                        final_overlay = at > boundary;
                        batch = draw;
                    }
                    ++tail.overlays[batch];
                }
                continue;
            }
            if (!acquired || at == last.offset || tail.draw) throw invalid;
            if (!draw) {
                if (tail.grid) throw invalid;
                tail.grid = &std::get<GridStep>(step);
            } else {
                if (!tail.grid || tail.grid->offset>=local) throw invalid;
                tail.draw = draw;
            }
            acquired = false;
        }
    }
    if (!tail.draw || !acquired || draws!=plan.draws || phase != plan.overlay_waits.size() ||
        (!plan.overlay_waits.empty() && !final_overlay)) throw invalid;
    const auto target = indexed_display_attachment(*tail.draw,selected);
    tail.descriptor = indexed_cmask_descriptor(*tail.grid,target.keys);
    auto reserve = [&](BufferRange plane) {
        auto overlaps = [&](Address a,size_t n) {
            return n && (a<plane.address ? plane.address-a<n : a-plane.address<plane.bytes);
        };
        plan.check_guard_write(plane.address,plane.bytes,first.offset);
        for (const auto& segment : plan.segments) {
            if (overlaps(segment.address,segment.words*4)) throw invalid;
            for (const auto& step : segment.queue.steps) {
                if (auto draw = std::get_if<IndexedDrawStep>(&step);
                    draw && overlaps(draw->indices.address,draw->indices.bytes)) throw invalid;
                if (auto sync = std::get_if<SyncStep>(&step);
                    sync && sync->address && overlaps(sync->address,8)) throw invalid;
            }
        }
        const auto it = std::ranges::find(memory,plane.address,&Snapshot::address);
        if (it==memory.end() || it->data.size()!=plane.bytes) throw invalid;
        const auto result = *it;
        memory.erase(it);
        for (const auto& r : memory) if (overlaps(r.address,r.data.size())) throw invalid;
        return result;
    };
    tail.color = reserve(target.color);
    tail.mask = reserve(target.keys);
    return tail;
}

// One contiguous geometry batch may inherit an exact clear from the
// preceding submission. The consuming queue cannot contain a grid or
// a second encoder. The journal repeats this check on its own reduction.
template<class Queues>
inline std::optional<BufferRange> indexed_batch_fill_queues(const Queues& queues,
        std::optional<BufferRange> previous) {
    if (!previous) return {};
    const IndexedDrawStep* first = nullptr;
    bool closed = false;
    for (const IndexedQueue& queue : queues) {
        for (const auto& step : queue.steps) {
            if (std::holds_alternative<GridStep>(step)) return {};
            if (const auto* draw = std::get_if<IndexedDrawStep>(&step)) {
                if (closed || draw->occlusion_address || !indexed_geometry_route(*draw) ||
                    (first && !same_indexed_attachment(*first,*draw))) return {};
                if (!first) first = draw;
            } else if (first) closed = true;
        }
    }
    if (!first) return {};
    const auto db = indexed_geometry_layout(*first).depth;
    if (db.htile.address != previous->address || db.htile.bytes != previous->bytes) return {};
    return previous;
}

inline std::optional<BufferRange> indexed_batch_fill(const IndexedQueue& queue,
        std::optional<BufferRange> previous) {
    return indexed_batch_fill_queues(std::span(&queue,1),previous);
}

// A command-buffer boundary alone does not close the geometry encoder.
// Retain the first attachment and any intervening barrier across segments.
inline std::optional<BufferRange> indexed_batch_fill(const IndexedSegments& plan,
        std::optional<BufferRange> previous) {
    if (!previous || plan.wait || plan.flip || plan.before_flip || plan.existing_display ||
        plan.repeated_wait || !plan.copies.empty() || plan.skipped_context_pairs) return {};
    for (const auto& segment : plan.segments)
        if (segment.queue.skipped_context_pairs) return {};
    return indexed_batch_fill_queues(std::views::transform(plan.segments,&IndexedSegment::queue),previous);
}

// All shader snapshots borrow the initial
// submission. A new version becomes visible only after a global acquire.
// Queue-label effects and presentation are separate submitter obligations.
inline IndexedExecution execute_indexed_passes(const SubmissionCapture& input, const IndexedQueue& queue,
                                               auto&& render, const IndexedSegments* plan = nullptr,
                                               const IndexedGridRenderer& dispatch = {}, Address display_address = 0,
        std::optional<BufferRange> previous_fill = {}) {
    IndexedExecution out;
    std::vector<Snapshot> memory;
    for (const auto& resource : input.resources) memory.push_back({resource.address,resource.bytes});
    // A chain replaces the rest of each parent DCB. Keep the original
    // steps (and their physical offsets), with one logical issue order.
    struct Located {
        Address segment;
        const decltype(queue.steps)::value_type* step;
    };
    std::vector<Located> chain;
    const bool chained = plan && plan->segments.size() > 1;
    auto overlaps = [](Address a, size_t n, Address b, size_t m) {
        return a < b ? b-a < n : a-b < m;
    };
    auto command_alias = [&](Address a, size_t n) {
        if (!chained) return overlaps(a,n,input.commands.address,input.commands.words.size()*4);
        return std::ranges::any_of(plan->segments,[&](const auto& s) {
            return overlaps(a,n,s.address,s.words*4);
        });
    };
    if (chained) {
        const auto& root = plan->segments.front();
        // Only a separately reserved display tail can follow a wait.
        // Existing-display chains perform no post-wait work.
        const bool presenting = plan->repeated_wait.has_value();
        const bool display = plan->existing_display || presenting;
        if (&root.queue != &queue || root.address != input.commands.address ||
            root.words != input.commands.words.size() ||
            plan->wait.has_value() != display || plan->flip.has_value() != display ||
            (plan->before_flip && !display) || (!plan->copies.empty() && !plan->existing_display) ||
            plan->skipped_context_pairs || !plan->draws)
            throw Error{"unsupported_indexed_offscreen_chain",0};
        size_t consumed = 0;
        for (const auto& s : plan->segments) {
            if (!s.consumed || s.consumed > s.words || s.offset != consumed ||
                s.words > max_submission_words-consumed || s.queue.skipped_context_pairs)
                throw Error{"invalid_indexed_segment",s.offset};
            consumed += s.consumed;
            for (const auto& step : s.queue.steps) {
                if (plan->existing_display && !std::holds_alternative<SyncStep>(step)) {
                    const auto* draw = std::get_if<IndexedDrawStep>(&step);
                    const auto at = s.offset + (draw ? draw->indices.draw_offset : std::get<GridStep>(step).offset);
                    if (at >= plan->wait->offset) throw Error{"invalid_indexed_flip",at};
                }
                if (auto grid = std::get_if<GridStep>(&step); grid && !dispatch)
                    throw Error{"missing_indexed_grid_proof",grid->offset};
                chain.push_back({s.address,&step});
            }
        }
        // The live journal owns the copies. This replay may defer them only
        // for a contiguous suffix of the final buffer before the display wait.
        if (!plan->copies.empty()) {
            size_t at = plan->copies.front().offset;
            const auto wait = plan->wait->offset;
            if (at < plan->segments.back().offset || wait >= consumed)
                throw Error{"unsupported_indexed_copy_order",at};
            for (const auto& copy : plan->copies) {
                if (copy.offset != at || at > wait || wait-at < 7)
                    throw Error{"unsupported_indexed_copy_order",at};
                at += 7;
            }
            if (wait != at && wait-at != 8)
                throw Error{"unsupported_indexed_copy_order",at};
        }
        std::erase_if(memory,[&](const Snapshot& r) { return command_alias(r.address,r.data.size()); });
    }
    const auto count = chained ? chain.size() : queue.steps.size();
    auto locate = [&](size_t i) {
        return chained ? chain[i] : Located{input.commands.address,&queue.steps[i]};
    };
    const auto current_fill = display_address ? std::nullopt :
        chained ? indexed_batch_fill(*plan,previous_fill) : indexed_batch_fill(queue,previous_fill);
    IndexedDisplayTail tail;
    if (display_address || (plan && plan->repeated_wait)) {
        if (!plan || !dispatch) throw Error{"invalid_indexed_display_tail",0};
        tail = reserve_indexed_display_tail(input,queue,*plan,display_address,memory);
    }
    if (plan) reserve_indexed_queries(*plan,memory);
    // Release labels belong to the submitter. Hide them from all passes,
    // including indirect table resolution, until label execution is modeled.
    for (size_t i=0; i<count; ++i) {
        const auto* sync = std::get_if<SyncStep>(locate(i).step);
        if (!sync || sync->kind != SyncStep::release || sync->mask != UINT64_MAX) continue;
        const auto address = sync->address;
        if (command_alias(address,8))
            throw Error{"indexed_label_alias",sync->offset,address,8};
        std::erase_if(memory,[&](const Snapshot& r) {
            return address < r.address ? r.address - address < 8 : address - r.address < r.data.size();
        });
    }
    std::vector<BufferRange> tables;
    auto inspect_commands = [&](std::span<const Word> words) {
        for (const auto& p : inspect({words,memory}, RegisterTables::indexed)) {
            // Only the live queue owner can establish inherited graphics state.
            if (p.opcode == 0x20) {
                if (!plan || plan->segments.empty() || &plan->segments.front().queue != &queue ||
                    plan->guard_inputs.empty() || p.payload.size() != 3)
                    throw Error{"missing_indexed_guard_proof",p.offset};
                // Match each enabled predicate to its own immutable range,
                // even when an earlier segment also installed a guard.
                const auto predicate = p.payload[1] | (Address(p.payload[2]) << 32);
                if (p.payload[0] == 0x31100 && !std::ranges::any_of(plan->guard_inputs,[&](auto r) {
                        return r.address == predicate && r.bytes == 8;
                    })) throw Error{"missing_indexed_guard_proof",p.offset,predicate,8};
            }
            if (!p.pairs.empty()) tables.push_back({p.address,p.pairs.size()*sizeof(Word)});
        }
    };
    if (!chained) inspect_commands(input.commands.words);
    else {
        inspect_commands(std::span(input.commands.words).first(plan->segments.front().consumed));
        for (const auto& s : std::span(plan->segments).subspan(1)) {
            auto child = std::ranges::find(input.resources,s.address,&Resource::address);
            if (child == input.resources.end() || child->bytes.size() != s.words*4)
                throw Error{"invalid_indexed_segment",s.offset,s.address,s.words*4};
            std::vector<Word> words(s.consumed);
            std::memcpy(words.data(),child->bytes.data(),s.consumed*4);
            inspect_commands(words);
        }
    }
    std::set<Address> pending_outputs;
    std::set<Address> grid_buffers, zero_fills, geometry_planes;
    auto budget = tail.postprocess ? IndexedVersionBudget::postprocess() : IndexedVersionBudget{};
    auto replaces_geometry = [&](Address address) {
        return geometry_planes.contains(address) && !pending_outputs.contains(address);
    };
    auto stage = [&](Resource result, size_t offset, bool geometry = false) {
        const auto size = result.bytes.size();
        budget.charge(size,offset,geometry,replaces_geometry(result.address));
        geometry_planes.erase(result.address);
        pending_outputs.insert(result.address);
        zero_fills.erase(result.address);
        if (plan) plan->check_guard_write(result.address,size,offset);
        // The reducer already read all tables from the initial snapshots.
        for (const auto& table : tables) {
            if (overlaps(result.address,size,table.address,table.bytes))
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
    for (size_t i=0; i<count; ++i) {
        const auto location = locate(i);
        const auto& step = *location.step;
        if (auto sync = std::get_if<SyncStep>(&step)) {
            if (sync->kind == SyncStep::blank_flip) throw Error{"indexed_flip_in_offscreen",sync->offset};
            if (sync->kind == SyncStep::acquire && graphics_scratch_acquire(sync->value))
            {
                pending = pending_compute = false;
                pending_outputs.clear();
                hazards.acquire();
            }
            continue;
        }
        if (auto grid = std::get_if<GridStep>(&step)) {
            if (dispatch) {
                if (pending && !pending_compute) throw Error{"missing_indexed_acquire",grid->offset};
                if (grid == tail.grid) memory.push_back(tail.mask);
                IndexedGridProof proof{};
                auto results = dispatch(*grid,{location.segment,out.grids},memory,hazards,proof);
                if (grid == tail.grid) {
                    if (proof.offset!=grid->offset || proof.image || !proof.images.empty() ||
                        proof.accesses.size()!=1 || proof.accesses[0].descriptor!=tail.descriptor ||
                        proof.accesses[0].read || !proof.accesses[0].written || proof.accesses[0].specialized ||
                        results.size()!=1 || results[0].address!=tail.mask.address ||
                        results[0].bytes.size()!=tail.mask.data.size())
                        throw Error{"invalid_indexed_cmask_write",grid->offset};
                }
                proof.segment = location.segment;
                // A zero-looking HTILE alone does not prove a clear. Bind the
                // actual scalar fill at dispatch time and verify its output.
                BufferRange clear{};
                if (location.segment == input.commands.address && results.size() == 1 &&
                    !proof.image && proof.images.empty() && grid->control == 0x41) {
                    try {
                        const auto& result = results.front();
                        const BufferRange range{result.address,result.bytes.size()};
                        const auto fill = indexed_metadata_fill(input,*grid,proof,memory,range);
                        if (fill && !fill->value && std::ranges::all_of(result.bytes,[](uint8_t b){return !b;}))
                            clear = range;
                    } catch (const Error&) {
                        // Other kernels cannot establish depth clear provenance.
                    }
                }
                for (auto& r : results) {
                    grid_buffers.erase(r.address);
                    for (const auto& access : proof.accesses) {
                        const auto& d = access.descriptor;
                        const auto base = Address(d[0]) | (Address(d[1]&65535)<<32);
                        if (access.written && !access.specialized && base == r.address &&
                            Address(d[1]>>16)*d[2] == r.bytes.size())
                            grid_buffers.insert(base);
                    }
                    stage(std::move(r),grid->offset);
                }
                if (clear.bytes && grid_buffers.contains(clear.address)) zero_fills.insert(clear.address);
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
            const bool query = draw.occlusion_address != 0;
            const auto previous = i ? std::get_if<IndexedDrawStep>(locate(i-1).step) : nullptr;
            const bool continuing = pending && !pending_compute && previous &&
                                    indexed_stencil_continuation(*previous,draw);
            if (pending && !continuing && (!query || pending_compute))
                throw Error{"missing_indexed_acquire",offset};
            // Consecutive draws sharing compatible attachments run inside a
            // single encoder. No synchronization or compute step is crossed.
            std::vector<IndexedBatchItem> batch{{&draw,location.segment,ordinal++}};
            std::optional<IndexedGeometryPass> geometry;
            std::vector<BufferRange> acquired;
            if (!query && indexed_geometry_route(draw)) {
                for (const auto& snapshot : memory)
                    if (grid_buffers.contains(snapshot.address))
                        acquired.push_back({snapshot.address,snapshot.data.size()});
                auto fill = current_fill;
                if (!zero_fills.empty()) {
                    const auto db = indexed_depth_layout(draw);
                    if (db.depth_only_keys && db.write_depth && !db.clear_bits &&
                        zero_fills.contains(db.htile.address)) fill = db.htile;
                }
                geometry = indexed_geometry_pass(draw,memory,fill,acquired);
                batch.front().acquired_buffers = acquired;
                batch.front().current_fill = fill;
            }
            while (i+1 < count) {
                const auto following = locate(i+1);
                auto next = std::get_if<IndexedDrawStep>(following.step);
                if (!next) break;
                if (tail.overlays.contains(&draw)) {
                    if (!same_indexed_display_attachment(draw,*next)) throw Error{"invalid_indexed_display_draw",offset};
                } else if (!same_indexed_attachment(draw,*next)) break;
                if (geometry) {
                    (void)indexed_mrt_raster(*next,geometry->colors);
                    geometry->check_key_indices(next->indices);
                }
                batch.push_back({next,following.segment,ordinal++});
                ++i;
            }
            if (query) {
                if (!plan) throw Error{"missing_indexed_query_plan",offset};
                // A depth-only batch may follow a color pass without an acquire
                // only when it cannot read any of that pass's pending outputs.
                auto inputs = memory;
                std::erase_if(inputs,[&](const auto& r) { return pending_outputs.contains(r.address); });
                for (const auto& item : batch) {
                    (void)indexed_query_raster(*item.draw);
                    (void)indexed_query_depth(*item.draw,inputs);
                }
                const auto pass = render(std::span<const IndexedBatchItem>(batch),std::span<const Snapshot>(inputs));
                if (!pass.writes.empty() || pass.occlusion.size() != batch.size())
                    throw Error{"invalid_indexed_query_outputs",offset};
                for (size_t j=0; j<batch.size(); ++j) {
                    const auto address = batch[j].draw->occlusion_address;
                    if (out.occlusion.size() >= plan->queries.size() ||
                        plan->queries[out.occlusion.size()].address != address ||
                        pass.occlusion[j].first != address || (pass.occlusion[j].second >> 63))
                        throw Error{"invalid_indexed_query_result",offset};
                    out.occlusion.push_back(pass.occlusion[j]);
                }
                pending = true;
                continue;
            }
            std::optional<IndexedMeshTargets> mesh;
            std::optional<IndexedDualTargets> dual;
            auto preflight = [&](const auto& targets) {
                auto projected = budget;
                for (const auto& target : targets)
                    for (auto plane : {target.color,target.keys}) {
                        projected.charge(plane.bytes,offset,false,replaces_geometry(plane.address));
                        if (plan) plan->check_guard_write(plane.address,plane.bytes,offset);
                    }
            };
            if (geometry) {
                auto projected = budget;
                for (auto plane : geometry->writes()) {
                    projected.charge(plane.bytes,offset,true,replaces_geometry(plane.address));
                    if (plan) plan->check_guard_write(plane.address,plane.bytes,offset);
                    if (command_alias(plane.address,plane.bytes))
                        throw Error{"indexed_write_command_alias",offset,plane.address,plane.bytes};
                    for (const auto& table : tables)
                        if (overlaps(plane.address,plane.bytes,table.address,table.bytes))
                            throw Error{"indexed_write_table_alias",offset,plane.address,plane.bytes};
                }
            } else if (indexed_mesh_route(draw)) {
                mesh = indexed_mesh_targets(draw,memory);
                preflight(mesh->targets);
            } else if (indexed_dual_route(draw)) {
                dual = indexed_dual_targets(draw,memory);
                preflight(*dual);
                // The other index intervals must also avoid any key-page padding.
                for (const auto& item : std::span(batch).subspan(1))
                    (void)indexed_dual_layout(*item.draw,memory);
            }
            const bool post = indexed_post_depth_route(draw);
            std::vector<BufferRange> post_outputs;
            if (post) {
                const auto shape = indexed_attachment(draw,memory);
                (void)indexed_post_depth_snapshot(draw,memory);
                const auto raster = indexed_post_depth_raster(draw,shape.width,shape.height);
                if (raster.write_mask) {
                    post_outputs.push_back(shape.color);
                    if (shape.keys.bytes) post_outputs.push_back(shape.keys);
                }
                for (auto plane : indexed_post_depth_writes(draw)) post_outputs.push_back(plane);
                auto projected = budget;
                for (auto plane : post_outputs) {
                    projected.charge(plane.bytes,offset,true,replaces_geometry(plane.address));
                    if (plan) plan->check_guard_write(plane.address,plane.bytes,offset);
                    if (command_alias(plane.address,plane.bytes))
                        throw Error{"indexed_write_command_alias",offset,plane.address,plane.bytes};
                }
            }
            std::optional<FloatDccTarget> padded;
            BufferRange prior_grid{};
            if (!geometry && !mesh && !dual && register_value(draw.registers,0xa31c)==0x10040730 &&
                register_value(draw.registers,0xa08e).value_or(0)) {
                const auto t = float_dcc_target_from_cx([&](Word reg) {
                    return register_value(draw.registers,0xa000+reg);
                });
                const auto bytes = float_dcc_key_extent(t,memory);
                if (bytes > 4096 && bytes != t.key_bytes) {
                    if (grid_buffers.contains(t.key_address)) prior_grid = {t.key_address,bytes};
                    (void)validate_float_dcc_key_backing(t,memory,prior_grid,offset);
                    padded = t;
                }
            }
            // render_indexed_batch removes active attachments from the
            // shader views after loading their current contents.
            if (&draw == tail.draw) {
                if (batch.size()!=1) throw Error{"invalid_indexed_display_draw",offset};
                memory.push_back(tail.color);
            }
            // The first display pass published both planes into memory. Load
            // that version for the overlay rather than restoring the snapshot.
            if (tail.overlays.contains(&draw) && batch.size()!=tail.overlays.at(&draw))
                throw Error{"invalid_indexed_display_draw",offset};
            std::vector<Snapshot> filtered;
            std::span<const Snapshot> visible = memory;
            if (continuing) {
                // Only attached planes can load pending results. The encoder
                // excludes those attachments from its shader resource views.
                const auto cb = indexed_attachment(draw,memory);
                const auto stencil = post ? indexed_post_depth_layout(draw).stencil.address : 0;
                for (const auto& r : memory)
                    if (!pending_outputs.contains(r.address) || r.address == cb.color.address ||
                        r.address == cb.keys.address || r.address == stencil)
                        filtered.push_back(r);
                visible = filtered;
            }
            auto pass = render(std::span<const IndexedBatchItem>(batch),visible);
            if (tail.intermediate.contains(&draw)) {
                const auto target = indexed_attachment(draw,memory);
                auto matches = [&](BufferRange plane) {
                    return std::ranges::count_if(pass.writes,[&](const auto& write) {
                        return write.address == plane.address && write.bytes.size() == plane.bytes;
                    }) == 1;
                };
                if (pass.writes.size() != (target.keys.bytes ? 2u : 1u) || !matches(target.color) ||
                    (target.keys.bytes && !matches(target.keys)))
                    throw Error{"invalid_intermediate_outputs",offset};
            }
            if ((&draw == tail.draw || tail.overlays.contains(&draw)) && (pass.writes.size()!=2 ||
                pass.writes[0].address!=tail.color.address || pass.writes[0].bytes.size()!=tail.color.data.size() ||
                pass.writes[1].address!=tail.mask.address || pass.writes[1].bytes.size()!=tail.mask.data.size() ||
                !std::ranges::all_of(pass.writes[1].bytes,[](uint8_t k) { return k==0xff; })))
                throw Error{"invalid_indexed_display_outputs",offset};
            if (!pass.occlusion.empty()) throw Error{"unexpected_indexed_query",offset};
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
            if (dual) {
                if (pass.writes.size() != 4) throw Error{"invalid_dual_outputs",offset};
                for (const auto& target : *dual)
                    for (auto plane : {target.color,target.keys}) {
                        const auto it = std::ranges::find(pass.writes,plane.address,&Resource::address);
                        if (it == pass.writes.end() || it->bytes.size() != plane.bytes)
                            throw Error{"invalid_dual_outputs",offset,plane.address,plane.bytes};
                        if (plane.address != target.keys.address) continue;
                        const auto keys = std::span(it->bytes);
                        const auto active = target.rgba16_keys;
                        const auto prior = resource_range(plane.address,plane.bytes,memory);
                        if (!std::ranges::all_of(keys.first(active),[](auto k) { return k == 0xff; }) ||
                            !std::ranges::equal(keys.subspan(active),prior.subspan(active)))
                            throw Error{"invalid_dual_keys",offset,plane.address,plane.bytes};
                    }
            }
            if (geometry) validate_indexed_geometry_outputs(*geometry,memory,pass.writes,offset);
            if (padded) {
                const auto it = std::ranges::find(pass.writes,padded->key_address,&Resource::address);
                if (it==pass.writes.end()) throw Error{"missing_dcc_keys",offset};
                validate_float_dcc_key_suffix(*padded,memory,*it,prior_grid,offset);
            }
            if (post) {
                if (pass.writes.size()!=post_outputs.size()) throw Error{"invalid_post_outputs",offset};
                for (const auto& plane : post_outputs) {
                    const auto it = std::ranges::find(pass.writes,plane.address,&Resource::address);
                    if (it==pass.writes.end() || it->bytes.size()!=plane.bytes)
                        throw Error{"invalid_post_outputs",offset,plane.address,plane.bytes};
                }
            }
            for (auto& write : pass.writes) stage(std::move(write),offset,geometry.has_value() || post);
            if (geometry)
                for (auto plane : geometry->writes()) geometry_planes.insert(plane.address);
            out.changed_pixels.push_back(pass.changed_pixels);
            out.distinct_rgb.push_back(pass.distinct_rgb);
        }
        pending = true;
    }
    if (tail.draw && plan->display_metadata)
        validate_indexed_display_metadata(*plan->display_metadata,display_address,out.writes);
    if (plan && plan->queries.size() != out.occlusion.size())
        throw Error{"missing_indexed_query_result",0};
    if ((chained && ordinal != plan->draws) ||
        (out.changed_pixels.empty() && out.occlusion.empty() && !standalone_indexed_grid(queue))) throw Error{"missing_indexed_draw",0};
    return out;
}

// The same queue owner and artifact identity rules apply to offline and
// paused live execution. Legacy single pairs use no stream position.
inline IndexedExecution replay_indexed_passes(const SubmissionCapture& input, const IndexedQueue& queue,
        std::span<const uint8_t> identity, const std::filesystem::path& pack, bool extended,
        const IndexedSegments* plan = nullptr, Address display_address = 0,
        std::optional<BufferRange> previous_fill = {}) {
    IndexedGridRenderer dispatch;
    if (!extended && plan && (plan->segments.size() > 1 || plan->repeated_wait))
        throw Error{"missing_indexed_stream_position",0};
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
    },plan,dispatch,display_address,previous_fill);
}
}
