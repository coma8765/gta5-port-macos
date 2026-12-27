#pragma once
#include "gpu/indexed_limits.hpp"
#include "gpu/indexed_z16.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_visibility.hpp"
#include "gpu/indexed_compat.hpp"
#include "gpu/indexed_grid_proof.hpp"
#include "gpu/indexed_geometry_pass.hpp"
#include "gpu/indexed_raster.hpp"
#include "gpu/shader/indexed_program.hpp"
#include "gpu/shader/depth_export.hpp"
#include "scoped_history.hpp"
#include "scoped_offscreen_programs.hpp"
#include "../gpu/indexed_display.hpp"
#include "../gpu/indexed_execution.hpp"
#include "../gpu/indexed_fills.hpp"

#include "../gpu/indexed_attachment.hpp"
#include "../gpu/indexed_grid.hpp"
#include "scoped_indexed_plan.hpp"
#include <set>
#include <tuple>

namespace ps5::runtime::live_profile {
// A direct storage grid can seed the same SW_64KB_Z_X backing that a
// later acquired pass uses as writable DB. Never infer the DB layout
// from a byte count alone. The proof array lives through this commit.
struct ScopedOffscreenOutput {
    using Plane = ScopedGeometryPlane;
    using Descriptor = std::array<gpu::Word,8>;
    size_t bytes;
    bool compute_buffer_only;
    Plane geometry;
    const Descriptor* direct_image{};
    bool compare_original{};

    bool matches_db(gpu::Address address, Plane plane, const gpu::IndexedDepthLayout& db) const {
        if (!direct_image || geometry != Plane::none || compute_buffer_only) return false;
        auto matches = [&](auto image, gpu::BufferRange range) {
            return image.address == address && image.bytes == bytes &&
                   range.address == address && range.bytes == bytes &&
                   image.width == db.width && image.height == db.height;
        };
        const auto format = ((*direct_image)[1] >> 20) & 511;
        if (plane == Plane::stencil && db.write_stencil && db.element == 4 && format == 5)
            return matches(gpu::scoped_storage_array(*direct_image),db.stencil);
        if (plane == Plane::depth && db.write_depth && db.element == 2 && format == 7)
            return matches(gpu::indexed_z16(*direct_image),db.depth);
        return false;
    }

    bool merge(gpu::Address address, size_t size, bool buffer, Plane plane,
               const gpu::IndexedDepthLayout* acquired_db) {
        if (size != bytes || (geometry != plane &&
            (buffer || !acquired_db || !matches_db(address,plane,*acquired_db)))) return false;
        // An intervening output of any kind forfeits a direct-image proof.
        direct_image = nullptr;
        geometry = plane;
        compute_buffer_only &= buffer;
        return true;
    }
};

// The submitter keeps the engine paused, verifies live shader registration
// and passes only the final outputs from execute_indexed_passes on this
// capture. No display ownership or presentation is granted here.
inline ScopedSyncResult commit_scoped_offscreen(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedVm& vm, ScopedQueueRegisters& registers,
        const gpu::SubmissionCapture& capture, const gpu::IndexedQueue& queue,
        std::span<const gpu::Resource> writes, const std::set<gpu::Address>& programs,
        uint64_t descriptor, auto&& clock_ticks, const ScopedRegisterHistory* history = nullptr,
        std::span<const gpu::IndexedGridProof> proofs = {},
        const gpu::OfflineDisplay* scanout = nullptr,
        const gpu::IndexedSegments* submitted_plan = nullptr,
        std::span<const gpu::IndexedVisibility> occlusion = {},
        std::optional<gpu::BufferRange> previous_fill = {}) {
    using gpu::Address;
    using gpu::Word;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_offscreen_submission");
    };
    require(capture.origin == gpu::Origin::live && capture.queue_id == 1 && (!writes.empty() || !occlusion.empty()) &&
            capture.resources.size() <= 4096 && capture.commands.words.size() <= gpu::max_submission_words &&
            capture.vertex.words.empty() && capture.fragment.words.empty());
    // The extended capture can exceed PS5S's file budget. Keep unmapped
    // registrations in the journal capture and protect mapped inputs directly. Check ALL ranges, including
    // the sidecar, before selecting any mutable ones.
    gpu::SubmissionCapture base{capture.origin, capture.queue_id, capture.sequence, capture.submit_pc,
                                capture.commands, {}, {}, {}};
    gpu::validate_submission(base);
    std::vector<gpu::Snapshot> memory;
    std::map<Address, size_t> extents;
    auto add = [&](Address a, size_t n) {
        gpu::check_resource_range(a, n);
        auto next = extents.lower_bound(a);
        require(a && (next == extents.end() || a+n <= next->first) &&
                (next == extents.begin() || a-std::prev(next)->first >= std::prev(next)->second));
        extents.emplace_hint(next, a, n);
    };
    add(descriptor, 16);
    add(base.commands.address, base.commands.words.size()*4);
    gpu::IndexedSnapshotBudget snapshot;
    for (const auto& r : capture.resources) {
        require(snapshot.charge(r.bytes.size()));
        add(r.address, r.bytes.size());
        memory.push_back({r.address, r.bytes});
    }
    const gpu::Submission input{capture.commands.words, memory};
    const auto reduced = gpu::plan_indexed_segments(input, capture.commands.address, gpu::IndexedTailPolicy::uma,
        queue.skipped_context_pairs ? gpu::indexed_context_policy() : gpu::IndexedRegisterPolicy::strict);
    require(reduced.skipped_context_pairs == queue.skipped_context_pairs);
    const bool chained = reduced.segments.size() > 1;
    const bool presenting = reduced.repeated_wait.has_value();
    require(scanout ? (reduced.existing_display || presenting) : !reduced.flip);
    if (presenting)
        require(scanout && submitted_plan && !proofs.empty() && reduced.wait && reduced.flip &&
                reduced.wait->offset >= reduced.segments.back().offset &&
                !reduced.existing_display && reduced.copies.empty() && reduced.queries.empty());
    require((!chained || submitted_plan) && reduced.segments.front().queue.steps.size() == queue.steps.size());
    // Only the physical queue addresses and local packet offsets identify
    // dispatches. A transfer itself is neither a flush nor an acquire.
    std::set<Address> children;
    std::vector<gpu::BufferRange> tables;
    if (submitted_plan) {
        const auto& submitted = *submitted_plan;
        require(submitted.existing_display == reduced.existing_display &&
                bool(submitted.wait) == bool(reduced.wait) && bool(submitted.flip) == bool(reduced.flip) &&
                bool(submitted.before_flip) == bool(reduced.before_flip) &&
                submitted.copies == reduced.copies && submitted.queries == reduced.queries &&
                submitted.guard_inputs.size() == reduced.guard_inputs.size() &&
                submitted.depth_entries.size() == reduced.depth_entries.size() &&
                !submitted.skipped_context_pairs && !reduced.skipped_context_pairs &&
                submitted.draws == reduced.draws && submitted.segments.size() == reduced.segments.size() &&
                &submitted.segments.front().queue == &queue);
        auto wait = [](const auto& w) { return std::tie(w.offset,w.handle,w.index); };
        auto flip = [](const auto& f) { return std::tie(f.offset,f.handle,f.buffer,f.mode,f.argument); };
        auto jump = [](const auto& g) { return std::tie(g.predicate,g.child,g.count); };
        require(std::ranges::equal(submitted.overlay_waits,reduced.overlay_waits,{},wait,wait));
        require(bool(submitted.repeated_wait) == presenting &&
                (!presenting || wait(*submitted.repeated_wait) == wait(*reduced.repeated_wait)));
        require((!reduced.wait || wait(*reduced.wait) == wait(*submitted.wait)) &&
                (!reduced.flip || flip(*reduced.flip) == flip(*submitted.flip)) &&
                (!reduced.before_flip || jump(*reduced.before_flip) == jump(*submitted.before_flip)));
        for (size_t i = 0; i < reduced.guard_inputs.size(); ++i) {
            const auto& a = reduced.guard_inputs[i];
            const auto& b = submitted.guard_inputs[i];
            require(a.address == b.address && a.bytes == b.bytes);
        }
        for (size_t j = 0; j < reduced.segments.size(); ++j) {
            const auto& segment = reduced.segments[j];
            const auto& other = submitted.segments[j];
            require(segment.address == other.address && segment.words == other.words &&
                    segment.offset == other.offset && segment.consumed == other.consumed &&
                    segment.queue.steps.size() == other.queue.steps.size() &&
                    segment.queue.skipped_context_pairs == other.queue.skipped_context_pairs);
            if (!j) continue;
            const auto bytes = segment.words * sizeof(Word);
            const auto it = extents.find(segment.address);
            require(it != extents.end() && it->second == bytes && children.insert(segment.address).second &&
                    mappings.owns_virtual(segment.address, bytes) && engine.gpu_readable(segment.address, bytes));
        }
    }
    if (chained && (scanout || !reduced.guard_inputs.empty())) {
        require(history);
        for (const auto& segment : reduced.segments) history->check_defaults(segment.queue);
    }
    if (!reduced.depth_entries.empty()) {
        require(history);
        check_scoped_depth_programs(capture,reduced,programs,*history);
    }
    // Only command parsing may access child buffers. Keep the full memory
    // inventory for the final stale check, including discarded suffixes.
    auto bindings = memory;
    const auto query_destinations = gpu::reserve_indexed_queries(reduced,bindings);
    require(reduced.queries.size() == occlusion.size());
    size_t query_index = 0;
    const auto display_address = scanout ? gpu::indexed_display_address(capture,reduced,*scanout) : Address{};
    gpu::BufferRange display_mask{};
    bool postprocess = false;
    if (presenting) {
        const auto tail = gpu::reserve_indexed_display_tail(capture,reduced.segments.front().queue,
                                                            reduced,display_address,bindings);
        postprocess = tail.postprocess;
        display_mask = {tail.mask.address,tail.mask.data.size()};
        require(display_mask.bytes && extents.at(display_mask.address)==display_mask.bytes &&
                mappings.owns_virtual(display_mask.address,display_mask.bytes));
        if (reduced.display_metadata)
            gpu::validate_indexed_display_metadata(*reduced.display_metadata,display_address,writes);
    }
    std::erase_if(bindings,[&](const auto& r) {
        return children.contains(r.address) || r.address == display_address;
    });
    for (const auto& segment : reduced.segments) {
        std::span<const Word> words = capture.commands.words;
        std::vector<Word> storage;
        if (segment.offset) {
            const auto bytes = gpu::resource_range(segment.address,segment.words*sizeof(Word),memory);
            storage.resize(segment.consumed);
            std::memcpy(storage.data(),bytes.data(),storage.size()*sizeof(Word));
            words = storage;
        }
        for (const auto& packet : gpu::inspect({words.first(segment.consumed),bindings},gpu::RegisterTables::indexed))
            if (!packet.pairs.empty()) tables.push_back({packet.address,packet.pairs.size()*sizeof(Word)});
    }
    ScopedIndexedPlan plan;
    std::set<Address> labels;
    std::set<Address> single_mapping;
    std::map<Address,Address> mip_arrays;
    std::set<Address> mip_keys, mip_targets;
    std::map<Address,size_t> rgba16_keys;
    using Plane = ScopedGeometryPlane;
    std::set<Address> readonly_db;
    bool has_geometry = false;
    using Output = ScopedOffscreenOutput;
    std::map<Address,Output> outputs;
    std::set<Address> consumed_db;
    auto output = [&](Address address, size_t bytes, bool compute_buffer = false, Plane geometry = Plane::none,
                      const gpu::IndexedDepthLayout* acquired_db = nullptr,
                      const Output::Descriptor* direct_image = nullptr) {
        require(!consumed_db.contains(address));
        auto [it, inserted] = outputs.emplace(address, Output{bytes,compute_buffer,geometry,direct_image});
        require(inserted || it->second.merge(address,bytes,compute_buffer,geometry,acquired_db));
    };
    auto sync_fields = [](const SyncStep& s) {
        return std::tie(s.kind,s.offset,s.length,s.address,s.value,s.mask,s.timestamp,s.interrupt);
    };
    // Match the execution queue to the fresh reduction, including the
    // indirect state used by the shader verifier and the renderer.
    auto same_state = [&](const auto& left, const auto& right) {
        for (Word bank : {0x2c00u, 0xa000u, 0xc000u})
            for (Word reg = bank; reg < bank + 0x400; ++reg)
                require(gpu::register_value(left, reg) == gpu::register_value(right, reg));
    };
    auto packet_fields = [](const gpu::IndexedPacket& p) {
        return std::tie(p.draw_offset,p.next_offset,p.base,p.address,p.capacity,p.first,p.count,p.width,p.bytes,p.instances,p.automatic);
    };
    if (submitted_plan) {
        same_state(reduced.final_state,submitted_plan->final_state);
        for (size_t i = 0; i < reduced.depth_entries.size(); ++i) {
            const auto& [offset,state] = reduced.depth_entries[i];
            const auto& [other_offset,other_state] = submitted_plan->depth_entries[i];
            require(offset == other_offset && state && other_state);
            same_state(state,other_state);
        }
    }
    auto verify_grid = [&](const gpu::GridStep& grid, const gpu::IndexedQueue& supplied, size_t index) {
        const auto* other = std::get_if<gpu::GridStep>(&supplied.steps[index]);
        require(other && std::tie(grid.offset,grid.x,grid.y,grid.z,grid.control) ==
                std::tie(other->offset,other->x,other->y,other->z,other->control));
        same_state(other->registers, grid.registers);
    };
    // As in execution, release labels are never shader inputs. A proof
    // records descriptors, not a renderer-supplied output address.
    std::vector<gpu::Snapshot> grid_memory;
    if (!proofs.empty()) {
        grid_memory = bindings;
        for (const auto& segment : reduced.segments) for (const auto& step : segment.queue.steps) {
            const auto* s = std::get_if<SyncStep>(&step);
            if (!s || s->kind != SyncStep::release || s->mask != UINT64_MAX) continue;
            std::erase_if(grid_memory,[&](const gpu::Snapshot& r) {
                return s->address < r.address ? r.address-s->address < 8 : s->address-r.address < r.data.size();
            });
        }
    }
    size_t proof_index = 0;
    gpu::IndexedGridHazards hazards;
    std::vector<gpu::BufferRange> eud_inputs, specialized_inputs;
    std::set<Address> compute_images, small_tiles, compute_buffers, tiled_colors, tiled_keys;
    const auto current_fill = scanout ? std::nullopt :
        chained ? gpu::indexed_batch_fill(reduced,previous_fill) :
        gpu::indexed_batch_fill(reduced.segments.front().queue,previous_fill);
    // Only direct scalar fills can seed geometry metadata. Reconstruct the
    // acquired version from the authenticated kernel and immutable constants,
    // without trusting renderer-supplied intermediate bytes.
    struct Producer { const gpu::GridStep* grid; const gpu::IndexedGridProof* proof; };
    std::map<Address,Producer> producers;
    std::vector<gpu::Resource> seeds;
    std::vector<gpu::BufferRange> acquired;
    std::vector<gpu::Snapshot> geometry_memory;
    std::optional<gpu::BufferRange> geometry_fill;
    std::optional<gpu::IndexedGeometryPass> last_geometry;
    bool db_acquired = false;
    auto seed = [&](gpu::BufferRange range, Plane kind) {
        const auto it = outputs.find(range.address);
        if (!range.bytes || it == outputs.end()) return;
        auto& prior = it->second;
        require(prior.compute_buffer_only && prior.geometry == Plane::none && producers.contains(range.address));
        const auto [grid,proof] = producers.at(range.address);
        const gpu::BufferRange backing{range.address,prior.bytes};
        const auto fill = gpu::indexed_metadata_fill(capture,*grid,*proof,grid_memory,backing);
        require(fill.has_value());
        if (fill->constants.bytes) eud_inputs.push_back(fill->constants);
        const auto value = fill->value;
        if (kind == Plane::htile) {
            require(range.bytes == prior.bytes && !value);
            geometry_fill = range;
        } else acquired.push_back(backing);
        const auto dst = std::ranges::find(geometry_memory,range.address,&gpu::Snapshot::address);
        require(dst != geometry_memory.end() && dst->data.size() == prior.bytes);
        seeds.push_back({range.address,std::vector<uint8_t>(prior.bytes)});
        for (size_t i=0; i<prior.bytes; i+=sizeof(value))
            std::memcpy(seeds.back().bytes.data()+i,&value,sizeof(value));
        dst->data = seeds.back().bytes;
        prior.geometry = kind;
        prior.compute_buffer_only = false;
    };
    bool pending = false, pending_compute = false, drawn = false;
    const gpu::IndexedDrawStep* display_base = nullptr;
    const gpu::IndexedDrawStep* adjacent = nullptr;
    for (size_t part = 0; part < reduced.segments.size(); ++part)
    for (size_t i = 0; i < reduced.segments[part].queue.steps.size(); ++i) {
        const auto& segment = reduced.segments[part];
        const auto& checked = segment.queue;
        const auto& supplied_queue = part ? submitted_plan->segments[part].queue : queue;
        const auto& step = checked.steps[i];
        const auto& supplied = supplied_queue.steps[i];
        require(step.index() == supplied.index());
        const auto* previous = adjacent;
        adjacent = std::get_if<gpu::IndexedDrawStep>(&step);
        if (const auto* s = std::get_if<SyncStep>(&step)) {
            require(sync_fields(*s) == sync_fields(std::get<SyncStep>(supplied)));
            if (!chained) plan.effects.push_back(*s);
            switch (s->kind) {
            case SyncStep::blank_flip: require(false); break;
            case SyncStep::dma: ++plan.sync.dma; break;
            case SyncStep::wait: ++plan.sync.waits; break;
            case SyncStep::release:
                ++plan.sync.releases;
                plan.sync.interrupt |= s->interrupt;
                if (s->mask == UINT64_MAX && s->address) labels.insert(s->address);
                break;
            case SyncStep::acquire:
                ++plan.sync.acquires;
                if (gpu::graphics_scratch_acquire(s->value)) {
                    pending = pending_compute = false;
                    hazards.acquire();
                    db_acquired = last_geometry.has_value();
                }
                break;
            default: break;
            }
            continue;
        }
        if (pending && !(pending_compute && std::holds_alternative<gpu::GridStep>(step))) {
            require(previous && adjacent &&
                    ((display_base && !pending_compute &&
                      segment.offset + previous->indices.draw_offset > reduced.repeated_wait->offset &&
                      gpu::same_indexed_display_attachment(*previous,*adjacent)) ||
                     gpu::same_indexed_attachment(*previous,*adjacent) ||
                     (!pending_compute && gpu::indexed_stencil_continuation(*previous,*adjacent)) ||
                     (adjacent->occlusion_address && !pending_compute)));
        }
        const bool continuing = pending;
        pending = true;
        if (const auto* draw = std::get_if<gpu::IndexedDrawStep>(&step)) {
            const auto& other = std::get<gpu::IndexedDrawStep>(supplied);
            require(packet_fields(other.indices) == packet_fields(draw->indices) &&
                    other.occlusion_address == draw->occlusion_address);
            same_state(other.registers, draw->registers);
            const bool mesh = gpu::indexed_mesh_route(*draw);
            const bool geometry = gpu::indexed_geometry_route(*draw);
            const bool dual = !geometry && gpu::indexed_dual_route(*draw);
            const bool post = gpu::indexed_post_depth_route(*draw);
            if (draw->occlusion_address || mesh || dual || geometry || post || !proofs.empty()) {
                for (auto stage : {gpu::IndexedProgramStage::primitive,gpu::IndexedProgramStage::pixel}) {
                    const auto p = gpu::bind_indexed_program(capture.resources,*draw,stage);
                    require(programs.contains(p.header_address) && programs.contains(p.code_address));
                }
            }
            if (presenting && segment.offset + draw->indices.draw_offset > reduced.wait->offset &&
                !(display_base && gpu::intermediate_indexed_target(reduced,
                    segment.offset + draw->indices.draw_offset,*display_base,*draw))) {
                const auto at = segment.offset + draw->indices.draw_offset;
                require(!pending_compute && compute_buffers.contains(display_mask.address));
                if (at > reduced.repeated_wait->offset) {
                    // Blend into the already reserved scanout. Only its final
                    // image and mask enter the guest write journal.
                    require(display_base && at < reduced.flip->offset &&
                            gpu::same_indexed_display_attachment(*display_base,*draw));
                    continue;
                }
                require(!display_base && !outputs.contains(display_address));
                display_base = draw;
                output(display_address,scanout->allocation_size());
                output(display_mask.address,display_mask.bytes);
                drawn = true;
                continue;
            }
            if (draw->occlusion_address) {
                require(query_index < occlusion.size() && !scanout);
                const auto& q = reduced.queries[query_index];
                const auto& sample = occlusion[query_index++];
                require(q.address == draw->occlusion_address && sample.first == q.address &&
                        q.draw_offset == segment.offset + draw->indices.draw_offset && !(sample.second >> 63));
                (void)gpu::indexed_query_raster(*draw);
                const auto db = gpu::indexed_query_layout(*draw);
                auto query_memory = bindings;
                // An acquired DB can be read by subsequent visibility queries.
                // Validate the exact published planes and forbid later writers.
                auto source = [&](gpu::BufferRange r, Plane kind) {
                    if (!r.bytes) return;
                    if (!outputs.contains(r.address)) {
                        readonly_db.insert(r.address);
                        return;
                    }
                    require(db_acquired && last_geometry && outputs.at(r.address).geometry == kind);
                    auto producer = last_geometry->depth;
                    require(kind == Plane::depth ? producer.write_depth :
                            kind == Plane::stencil ? producer.write_stencil :
                            producer.write_depth || (producer.write_stencil && producer.stencil_keys));
                    producer.write_depth = producer.write_stencil = false;
                    require(gpu::IndexedGeometryPass{{},producer} == gpu::IndexedGeometryPass{{},db});
                    const auto w = std::ranges::find(writes,r.address,&gpu::Resource::address);
                    const auto dst = std::ranges::find(query_memory,r.address,&gpu::Snapshot::address);
                    require(w != writes.end() && w->bytes.size() == r.bytes &&
                            dst != query_memory.end() && dst->data.size() == r.bytes);
                    dst->data = w->bytes;
                    consumed_db.insert(r.address);
                };
                source(db.depth,Plane::depth);
                source(db.stencil,Plane::stencil);
                source(db.htile,Plane::htile);
                (void)gpu::indexed_query_depth(*draw,query_memory);
                drawn = true;
                ++plan.sync.releases;
                continue;
            }
            if (geometry) {
                require(!scanout && !reduced.flip);
                has_geometry = true;
                if (!continuing) {
                    const auto layout = gpu::indexed_geometry_layout(*draw);
                    geometry_memory = bindings;
                    seeds.clear();
                    acquired.clear();
                    geometry_fill = current_fill;
                    if (db_acquired && last_geometry && *last_geometry == layout) {
                        // The preceding pass already proved expanded DCC and
                        // HTILE bytes, including unchanged padding/aspects.
                        // Reuse only those idempotent results, never a clear.
                        geometry_fill.reset();
                        acquired = last_geometry->padded_keys;
                        for (auto& s : geometry_memory) {
                            const auto it = outputs.find(s.address);
                            if (it == outputs.end()) continue;
                            const auto kind = it->second.geometry;
                            if (kind != Plane::keys && kind != Plane::htile) continue;
                            const auto write = std::ranges::find(writes,s.address,&gpu::Resource::address);
                            require(write != writes.end() && write->bytes.size() == s.data.size());
                            s.data = write->bytes;
                        }
                    } else {
                        for (const auto& t : layout.colors.targets) seed(t.keys,Plane::keys);
                        if (layout.depth.write_depth) seed(layout.depth.htile,Plane::htile);
                    }
                }
                const auto pass = gpu::indexed_geometry_pass(*draw,geometry_memory,geometry_fill,acquired);
                last_geometry = pass;
                db_acquired = false;
                // The final journal can include unrelated dispatches. Check
                // this pass's exact DCC and HTILE replacements against the
                // acquired metadata before authorizing any plane for writing.
                gpu::validate_indexed_geometry_planes(pass,geometry_memory,writes,draw->indices.draw_offset);
                const auto& db = pass.depth;
                for (const auto& t : pass.colors.targets) {
                    output(t.color.address,t.color.bytes,false,Plane::color);
                    const auto keys = pass.key_plane(t);
                    output(keys.address,keys.bytes,false,Plane::keys);
                }
                auto db_plane = [&](gpu::BufferRange range, Plane kind, bool writable) {
                    if (!range.bytes) return;
                    if (writable) output(range.address,range.bytes,false,kind,&db);
                    else readonly_db.insert(range.address);
                };
                db_plane(db.depth,Plane::depth,db.write_depth);
                db_plane(db.stencil,Plane::stencil,db.write_stencil);
                db_plane(db.htile,Plane::htile,db.write_depth || (db.write_stencil && db.stencil_keys));
                drawn = true;
                continue;
            }
            if (mesh || dual) {
                auto add_target = [&](const auto& target, size_t active) {
                    output(target.color.address,target.color.bytes);
                    output(target.keys.address,target.keys.bytes);
                    tiled_colors.insert(target.color.address);
                    tiled_keys.insert(target.keys.address);
                    const auto [it, inserted] = rgba16_keys.emplace(target.keys.address,active);
                    require(inserted || it->second == active);
                };
                if (mesh) {
                    const auto layout = gpu::indexed_mesh_targets(*draw,bindings);
                    (void)gpu::indexed_mesh_raster(*draw,layout.width,layout.height);
                    for (const auto& target : layout.targets) add_target(target,target.keys.bytes);
                } else {
                    const auto targets = gpu::indexed_dual_targets(*draw,bindings);
                    (void)gpu::indexed_dual_raster(*draw,targets);
                    for (const auto& target : targets) add_target(target,target.rgba16_keys);
                }
                drawn = true;
                continue;
            }
            const auto shape = gpu::indexed_attachment(*draw,bindings);
            if (post) {
                has_geometry = true;
                const auto db = gpu::indexed_post_depth_layout(*draw);
                (void)gpu::indexed_post_depth_snapshot(*draw,bindings);
                const auto raster = gpu::indexed_post_depth_raster(*draw,shape.width,shape.height);
                const auto* acquired = postprocess && !pending_compute ? &db : nullptr;
                if (last_geometry && ((db.write_depth && db.depth.address == last_geometry->depth.depth.address) ||
                    (db.write_stencil && db.stencil.address == last_geometry->depth.stencil.address)))
                    last_geometry.reset();
                if (db.write_depth) output(db.depth.address,db.depth.bytes,false,Plane::depth,acquired);
                else readonly_db.insert(db.depth.address);
                if (db.write_stencil) output(db.stencil.address,db.stencil.bytes,false,Plane::stencil,acquired);
                if (db.htile.bytes) readonly_db.insert(db.htile.address);
                if (!raster.write_mask) {
                    drawn = true;
                    continue;
                }
            }
            if (shape.rgba16_keys && shape.keys.bytes>4096 && shape.keys.bytes!=shape.rgba16_keys) {
                const auto target = gpu::float_dcc_target_from_cx([&](Word r) {
                    return gpu::register_value(draw->registers,0xa000+r);
                });
                require(compute_buffers.contains(shape.keys.address) &&
                        outputs.at(shape.keys.address).bytes == shape.keys.bytes);
                (void)gpu::validate_float_dcc_key_backing(target,bindings,shape.keys,draw->indices.draw_offset);
            }
            // A later single-target pass may keep one complete MRT pair.
            // Retain its geometry classification and the validated key suffix.
            if (last_geometry && outputs.contains(shape.color.address) &&
                outputs.at(shape.color.address).geometry == Plane::color) {
                const auto& colors = last_geometry->colors;
                const auto t = std::ranges::find_if(colors.targets,[&](const auto& target) {
                    return target.color.address == shape.color.address;
                });
                require(db_acquired && !post && t != colors.targets.end() &&
                        shape.width == colors.width && shape.height == colors.height &&
                        gpu::register_value(draw->registers,0xa31c) == Word(t->format) &&
                        shape.color.bytes == t->color.bytes && shape.keys.address == t->keys.address &&
                        shape.keys.bytes == last_geometry->key_plane(*t).bytes &&
                        outputs.at(shape.keys.address).geometry == Plane::keys);
                drawn = true;
                continue;
            }
            output(shape.color.address,shape.color.bytes);
            if (shape.tiled_plain) tiled_colors.insert(shape.color.address);
            if (shape.linear_rg16 || shape.linear_r8) single_mapping.insert(shape.color.address);
            if (shape.keys.bytes) output(shape.keys.address,shape.keys.bytes);
            if (shape.packed_mip) {
                const auto [it,inserted] = mip_arrays.emplace(shape.color.address,shape.keys.address);
                if (inserted) require(mip_keys.insert(shape.keys.address).second);
                else require(it->second == shape.keys.address);
                mip_targets.insert(shape.color.address);
            }
            if (shape.rgba16_keys) {
                // A single float attachment can cover the same full-size tiled
                // plane as an MRT slot. Keep its DCC keys separately validated.
                if (postprocess || shape.color.bytes > gpu::max_submission_bytes)
                    tiled_colors.insert(shape.color.address);
                const auto [it, inserted] = rgba16_keys.emplace(shape.keys.address,shape.rgba16_keys);
                require(inserted || it->second == shape.rgba16_keys);
            }
            drawn = true;
        } else {
            const auto& grid = std::get<gpu::GridStep>(step);
            verify_grid(grid,supplied_queue,i);
            require(!chained || !proofs.empty());
            if (!proofs.empty()) {
                require(proof_index < proofs.size());
                const auto& proof = proofs[proof_index++];
                require(proof.offset == grid.offset &&
                        (proof.segment == segment.address || (!chained && !proof.segment)));
                const auto p = gpu::bind_indexed_program(capture.resources,grid);
                require(programs.contains(p.header_address) && programs.contains(p.code_address));
                const bool mixed = !proof.images.empty();
                require(!mixed || !proof.image);
                const bool clear_display = presenting && segment.offset + grid.offset > reduced.wait->offset;
                if (clear_display) {
                    require(segment.offset + grid.offset < reduced.repeated_wait->offset && !mixed && !proof.image &&
                            proof.accesses.size()==1 && proof.accesses.front().written && !proof.accesses.front().read &&
                            proof.accesses.front().descriptor==gpu::indexed_cmask_descriptor(grid,display_mask));
                    grid_memory.push_back({display_mask.address,
                        gpu::resource_range(display_mask.address,display_mask.bytes,memory)});
                }
                const auto buffers = gpu::resolve_indexed_compute_buffers(capture,grid,grid_memory,proof.accesses,mixed);
                if (clear_display) {
                    grid_memory.pop_back();
                    require(buffers.reads.empty() && buffers.writes.size()==1 &&
                            buffers.writes.front().address==display_mask.address &&
                            buffers.writes.front().bytes==display_mask.bytes);
                }
                gpu::IndexedGridViews views;
                if (mixed) views = gpu::resolve_grid_views(capture,grid,grid_memory,buffers,proof.images);
                std::optional<gpu::IndexedComputeImage> image;
                if (proof.image)
                    image = gpu::resolve_indexed_compute_image(capture,grid,grid_memory,buffers,*proof.image);
                hazards.validate(buffers,image,grid.offset,views);
                for (const auto& view : views.outputs) {
                    output(view.range.address,view.range.bytes);
                    if (view.keys.bytes) {
                        output(view.keys.address,view.keys.bytes);
                        if (!view.volume) {
                            auto [it,inserted] = mip_arrays.emplace(view.range.address,view.keys.address);
                            if (inserted) require(mip_keys.insert(view.keys.address).second);
                            else require(it->second==view.keys.address);
                            continue;
                        }
                        const auto [it,inserted] = rgba16_keys.emplace(view.keys.address,view.keys.bytes);
                        require(inserted || it->second==view.keys.bytes);
                    }
                    if (view.dense())
                        single_mapping.insert(view.range.address);
                    else if (view.layout == gpu::IndexedComputeImage::Layout::standard_half4_4kb)
                        small_tiles.insert(view.range.address);
                    else compute_images.insert(view.range.address);
                }
                if (buffers.eud.bytes) eud_inputs.push_back(buffers.eud);
                require(buffers.buffers.size() == proof.accesses.size());
                for (size_t j = 0; j < proof.accesses.size(); ++j)
                    if (proof.accesses[j].specialized) {
                        const auto& b = buffers.buffers[j];
                        specialized_inputs.push_back({b.address,b.bytes.size()});
                    }
                for (const auto& r : buffers.writes) {
                    output(r.address,r.bytes,true);
                    if (!part) producers[r.address] = {&grid,&proof};
                    else producers.erase(r.address);
                    compute_buffers.insert(r.address);
                }
                if (image) {
                    output(image->range.address,image->range.bytes,false,Plane::none,nullptr,&*proof.image);
                    // Linear grids and subsequent draws can share one RG16 plane.
                    if (image->dense())
                        single_mapping.insert(image->range.address);
                    else compute_images.insert(image->range.address);
                }
                pending_compute = true;
                continue;
            }
            if (const auto* peer = gpu::indexed_fill_peer(checked,i,grid)) {
                verify_grid(*peer,supplied_queue,++i);
                for (const auto& range : gpu::indexed_fill_extents(capture,grid,*peer,memory)) {
                    output(range.address,range.bytes);
                    single_mapping.insert(range.address);
                }
                continue;
            }
#ifdef __APPLE__
            if (gpu::indexed_array_grid(grid)) {
                const auto layout = gpu::indexed_array_copy_extent(capture,grid,memory);
                output(layout.color.address,layout.color.bytes);
                output(layout.keys.address,layout.keys.bytes);
                auto [it, inserted] = mip_arrays.emplace(layout.color.address,layout.keys.address);
                if (inserted) require(mip_keys.insert(layout.keys.address).second);
                else require(it->second == layout.keys.address);
                continue;
            }
#endif
            const auto shape = gpu::indexed_grid_extent(capture,grid,memory);
            output(shape.address, shape.bytes);
            if (gpu::register_value(grid.registers,0x2e13) == 0xa0 ||
                shape.address % 65536 || shape.bytes % 65536)
                single_mapping.insert(shape.address);
        }
    }
    require((!presenting || display_base) && query_index == occlusion.size() && proof_index == proofs.size() &&
            (drawn || (!chained && gpu::standalone_indexed_grid(reduced.segments.front().queue))) &&
            writes.size() == outputs.size());
    // The guest's blocking copies are a disjoint suffix. The paused CPU
    // journal is their sole executor. Neither endpoint may depend on a
    // shader output or label staged in this submission.
    std::set<Address> destinations = query_destinations;
    for (auto a : query_destinations) {
        const auto bytes = extents.at(a);
        require(!outputs.contains(a) && !labels.contains(a) && !children.contains(a) &&
                mappings.owns_virtual(a,bytes) && engine.gpu_readable(a,bytes) && engine.gpu_writable(a,bytes));
    }
    for (const auto& copy : reduced.copies) {
        for (const auto a : {copy.source,copy.destination}) {
            require(!query_destinations.contains(a) && !outputs.contains(a) && !labels.contains(a) &&
                    mappings.owns_virtual(a,copy.bytes) && engine.gpu_readable(a,copy.bytes));
        }
        require(destinations.insert(copy.destination).second);
    }
    // Registration is proven against whole, disjoint resources. Keep
    // each allocation immutable even after its shader's last dispatch.
    for (const auto address : programs)
        require(extents.contains(address) && address != display_address && !children.contains(address) &&
                !labels.contains(address) && !outputs.contains(address) &&
                !destinations.contains(address));
    // Never turn a bound table or an index interval into a mutable label.
    auto immutable = [&](Address a, size_t n) {
        const auto end = extents.upper_bound(a);
        require(end != extents.begin());
        const auto range = std::prev(end);
        require(a-range->first < range->second && n <= range->second-(a-range->first) &&
                !children.contains(range->first) && !labels.contains(range->first) && !outputs.contains(range->first) &&
                !destinations.contains(range->first));
    };
    if (scanout && !presenting) {
        immutable(display_address,scanout->allocation_size());
        for (const auto& copy : reduced.copies) require(copy.source != display_address);
    }
    for (const auto& r : reduced.guard_inputs) immutable(r.address,r.bytes);
    for (const auto address : readonly_db) {
        const auto bytes = extents.at(address);
        immutable(address,bytes);
        require(mappings.owns_virtual(address,bytes) && engine.gpu_readable(address,bytes));
    }
    // EUD always stays immutable. Replay already compared each specialized
    // read against its original snapshot at the point of use. Only a complete
    // compute V# output can also prove that equivalence at publication.
    for (const auto& r : eud_inputs) immutable(r.address,r.bytes);
    for (const auto& r : specialized_inputs) {
        const auto it = outputs.find(r.address);
        if (it == outputs.end()) {
            immutable(r.address,r.bytes); // Also rejects an interior alias.
            continue;
        }
        require(it->second.compute_buffer_only && it->second.bytes == r.bytes);
        it->second.compare_original = true;
    }
    for (const auto& r : tables) immutable(r.address,r.bytes);
    for (const auto& segment : reduced.segments) for (const auto& step : segment.queue.steps)
        if (const auto* draw = std::get_if<gpu::IndexedDrawStep>(&step)) {
            if (draw->indices.automatic) continue;
            gpu::resource_range(draw->indices.address, draw->indices.bytes, bindings);
            immutable(draw->indices.address, draw->indices.bytes);
        }

    std::vector<gpu::BufferRange> large, mapped, split_inputs;
    size_t captured_outputs = 0;
    for (const auto& r : capture.resources) {
        const auto n = r.bytes.size();
        if (children.contains(r.address)) {
            require(!outputs.contains(r.address) && !labels.contains(r.address));
            continue;
        }
        if (destinations.contains(r.address)) continue;
        if (labels.erase(r.address)) require(n == 8 && !outputs.contains(r.address));
        else if (auto it = outputs.find(r.address); it != outputs.end()) {
            require(it->second.bytes == n);
            ++captured_outputs;
        }
        else if (mappings.owns_virtual(r.address,n)) mapped.push_back({r.address,n});
        else if (has_geometry && mappings.overlaps_virtual(r.address,n))
            split_inputs.push_back({r.address,n});
        else if (n >= 65536 && !(n % 65536) && !(r.address % 65536)) large.push_back({r.address,n});
        else base.resources.push_back(r);
    }
    require(labels.empty() && captured_outputs == outputs.size());
    ScopedWriteSet journal(engine, mappings, base, descriptor, &vm, postprocess);
    for (auto r : mapped) journal.protect_image(r.address,r.bytes);
    for (auto r : split_inputs) journal.protect_geometry_input(r.address,r.bytes);
    for (auto r : large) journal.protect_offscreen(r.address,r.bytes);
    for (const auto& write : writes) {
        auto it = outputs.find(write.address);
        require(it != outputs.end() && it->second.bytes == write.bytes.size());
        const auto original = gpu::resource_range(write.address,write.bytes.size(),memory);
        if (it->second.compare_original)
            require(std::ranges::equal(original,write.bytes));
        const auto plane = it->second.geometry;
        outputs.erase(it);
        if (small_tiles.contains(write.address)) {
            // The verified 4 KiB tiled image must fit a single mapping.
            // Charge the entire padded backing to the compute journal.
            require(plane == Plane::none && !(write.address%4096) && !(write.bytes.size()%4096) &&
                    !single_mapping.contains(write.address) && !compute_images.contains(write.address) &&
                    !compute_buffers.contains(write.address) && !tiled_colors.contains(write.address) &&
                    !tiled_keys.contains(write.address) && !rgba16_keys.contains(write.address) &&
                    !mip_arrays.contains(write.address) && !mip_keys.contains(write.address) &&
                    !(presenting && (write.address == display_address || write.address == display_mask.address)));
            journal.stage_compute_buffer(write.address,write.bytes);
            continue;
        }
        if (presenting && write.address == display_address) {
            journal.stage_attachment(write.address,write.bytes);
            continue;
        }
        if (presenting && write.address == display_mask.address) {
            require(std::ranges::all_of(write.bytes,[](uint8_t v){ return v == 255; }));
            journal.stage(write.address,write.bytes);
            continue;
        }
        if (plane != Plane::none) {
            journal.stage_geometry(write.address,write.bytes,plane);
            continue;
        }
        if (tiled_colors.contains(write.address)) {
            // Complete tiled planes and volumes use the same 64 KiB ownership checks
            // and aggregate image budget as the shared compute path.
            require(!rgba16_keys.contains(write.address) && !mip_keys.contains(write.address) &&
                    !mip_arrays.contains(write.address) && !single_mapping.contains(write.address) &&
                    !compute_buffers.contains(write.address));
            journal.stage_compute(write.address,write.bytes);
            continue;
        }
        if (const auto key = rgba16_keys.find(write.address); key != rgba16_keys.end()) {
            require(!single_mapping.contains(write.address) && !mip_keys.contains(write.address) &&
                    !compute_images.contains(write.address));
            if (tiled_keys.contains(write.address)) {
                require(!mip_arrays.contains(write.address));
                journal.stage_rgba16_keys(write.address,write.bytes,key->second);
                continue;
            }
            // A previous grid can initialize the whole page. In that case
            // output() already required its exact V# extent to agree with
            // this snapshot. Draw writeback preserves the acquired suffix,
            // which can differ from the initial guest bytes.
            if (compute_buffers.contains(write.address)) journal.stage_compute_buffer(write.address,write.bytes);
            else journal.stage_rgba16_keys(write.address,write.bytes,key->second);
            continue;
        }
        if (mip_keys.contains(write.address)) continue; // paired with the color plane
        if (auto array = mip_arrays.find(write.address); array != mip_arrays.end()) {
            auto keys = std::ranges::find(writes,array->second,&gpu::Resource::address);
            require(keys != writes.end());
            const bool single = mip_targets.contains(write.address);
            if (single) {
                // Mip-zero rendering cannot publish changes to the tail or
                // level one, nor reinterpret unresolved compression keys.
                constexpr size_t prefix = 2*65536;
                const auto initial = gpu::materialize_packed_mips(
                    gpu::resource_range(write.address,6*65536,memory),
                    gpu::resource_range(keys->address,1536,memory));
                require(write.bytes.size() == initial.size() &&
                        std::ranges::equal(std::span(write.bytes).first(prefix),
                                           std::span(initial).first(prefix)));
            }
            journal.stage_mip_array(write.address,write.bytes,keys->address,keys->bytes,single);
            continue;
        }
        if (compute_images.contains(write.address)) {
            require(!single_mapping.contains(write.address) && !compute_buffers.contains(write.address));
            journal.stage_compute(write.address,write.bytes);
        }
        // Verified V# writes still require one whole owned mapping.
        else if (compute_buffers.contains(write.address)) journal.stage_compute_buffer(write.address,write.bytes);
        else if (single_mapping.contains(write.address)) journal.stage(write.address,write.bytes);
        else journal.stage_offscreen(write.address,write.bytes);
    }
    for (const auto& copy : reduced.copies)
        journal.stage_compute_buffer(copy.destination,gpu::resource_range(copy.source,copy.bytes,memory));
    // Consume only authenticated pairs. Both counter arrays and completion
    // labels join the same rollback journal as color and compute writes.
    for (size_t i = 0; i < occlusion.size(); ++i) {
        const auto& q = reduced.queries[i];
        const auto words = gpu::indexed_visibility_words(occlusion[i].second);
        journal.stage_compute_buffer(q.address,{reinterpret_cast<const uint8_t*>(words.data()),sizeof(words)});
        journal.stage_compute_buffer(q.address+256,{reinterpret_cast<const uint8_t*>(&q.release_value),8});
    }
    if (!chained) stage_scoped_indexed_sync(plan, journal, clock_ticks);
    else for (const auto& segment : reduced.segments) {
        // The reducer proves packet boundaries in this physical segment.
        // Only a matching scratch payload may mutate a child command word.
        const SyncStep* nop = nullptr;
        for (const auto& step : segment.queue.steps) {
            const auto* s = std::get_if<SyncStep>(&step);
            if (!s) continue;
            if (s->kind == SyncStep::nop) nop = s;
            else if (s->kind == SyncStep::dma || (s->kind == SyncStep::release && s->mask == UINT32_MAX)) {
                require(nop && nop->length == 10 && nop->offset + 10 <= segment.consumed);
                const Address payload = segment.address + (nop->offset+1)*4;
                require(s->address >= payload && s->address-payload < 36 && !(s->address%4));
                if (!segment.offset) journal.stage_scratch(nop->offset,s->address,Word(s->value),segment.consumed);
                else journal.stage(s->address,std::bit_cast<std::array<uint8_t,4>>(Word(s->value)));
            } else if (s->kind == SyncStep::release && s->address) {
                const Address value = s->timestamp ? clock_ticks() : s->value;
                journal.stage(s->address,std::bit_cast<std::array<uint8_t,8>>(value));
            }
        }
    }
    std::array<uint8_t,65536> block;
    for (const auto& [address,data] : memory)
        for (size_t off = 0; off < data.size(); off += block.size()) {
            const auto part = std::span(block).first(std::min(block.size(), data.size()-off));
            if (engine.memory().read(address+off, part) != cpu::CopyResult::ok ||
                std::memcmp(part.data(), data.data()+off, part.size()))
                throw std::runtime_error("stale_scoped_offscreen_snapshot");
        }
    auto next = registers;
    const auto final = reduced.final_state;
    for (Word reg = 0; reg < 0x400; ++reg)
        if (const auto value = gpu::register_value(final, 0x2c00 + reg))
            (void)next.update(reg, std::span(&*value, 1));
    journal.commit();
    registers = next;
    return plan.sync;
}
}
