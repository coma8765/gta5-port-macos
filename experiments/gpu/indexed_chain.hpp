#pragma once
#include "indexed_execution.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_surface.hpp"

#include <set>

namespace ps5::gpu {
// The plan belongs to this immutable capture. Keep physical DCBs separate,
// but carry one resource version map and draw ordinal across the chain.
// The caller owns display registration, label effects and atomic retirement.
inline IndexedExecution execute_indexed_chain(const SubmissionCapture& capture,
        const IndexedSegments& plan, Address display_address, auto&& render) {
    if (plan.existing_display || !plan.wait || !plan.flip || !display_address || plan.segments.empty() ||
        plan.segments.front().address != capture.commands.address ||
        plan.segments.front().words != capture.commands.words.size())
        throw Error{"invalid_indexed_display_chain",0};

    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    auto overlaps = [](Address a, size_t n, Address b, size_t m) {
        return a < b ? b-a < n : a-b < m;
    };
    auto command_alias = [&](Address a, size_t n) {
        if (plan.before_flip && overlaps(a,n,plan.before_flip->child,plan.before_flip->count*4))
            return true;
        return std::ranges::any_of(plan.segments,[&](const auto& s) {
            return overlaps(a,n,s.address,s.words*4);
        });
    };
    const Address predicate = plan.before_flip ? plan.before_flip->predicate : 0;
    std::set<Address> labels;
    std::vector<BufferRange> tables, indices;
    for (const auto& segment : plan.segments) {
        if (!segment.consumed || segment.consumed > segment.words || segment.words > max_submission_words ||
            (!segment.offset && segment.words > capture.commands.words.size()))
            throw Error{"invalid_indexed_segment",segment.offset};
        std::vector<Word> child;
        std::span<const Word> words = capture.commands.words;
        if (segment.offset) {
            const auto bytes = resource_range(segment.address,segment.words*4,memory);
            child.resize(segment.words);
            std::memcpy(child.data(),bytes.data(),bytes.size());
            words = child;
        }
        for (const auto& p : inspect({words.first(segment.consumed),memory}, RegisterTables::indexed))
            if (!p.pairs.empty()) tables.push_back({p.address,p.pairs.size()*4});
        for (const auto& step : segment.queue.steps) {
            if (const auto* draw = std::get_if<IndexedDrawStep>(&step)) {
                const auto& packet = draw->indices;
                if (packet.automatic) throw Error{"unsupported_chain_draw",packet.draw_offset};
                if (command_alias(packet.address,packet.bytes))
                    throw Error{"indexed_index_alias",packet.draw_offset};
                indices.push_back({packet.address,packet.bytes});
            }
            const auto* sync = std::get_if<SyncStep>(&step);
            if (!sync || sync->kind != SyncStep::release || sync->mask != UINT64_MAX || !sync->address)
                continue;
            if (command_alias(sync->address,8)) throw Error{"indexed_label_alias",sync->offset};
            if (predicate && overlaps(predicate,8,sync->address,8))
                throw Error{"indexed_predicate_alias",sync->offset};
            labels.insert(sync->address);
        }
    }
    // No renderer may observe pre-release label bytes or mutable scratch.
    for (auto label : labels) {
        const auto it = std::ranges::find(memory,label,&Snapshot::address);
        if (it == memory.end() || it->data.size() != 8) throw Error{"indexed_label_alias",0,label,8};
    }
    std::erase_if(memory,[&](const auto& s) {
        return labels.contains(s.address) || command_alias(s.address,s.data.size());
    });

    // Preflight the whole dependency graph before invoking a renderer.
    // A global acquire ends a batch. A DCB transition alone does not.
    struct Pass {
        const GridStep* grid{};
        IndexedTiledBgraTarget target{};
        std::vector<IndexedBatchItem> draws;
    };
    std::vector<Pass> passes;
    size_t remaining = 128u << 20;
    auto output = [&](Address a, size_t n, size_t at) {
        if (!n || n > remaining) throw Error{"indexed_working_set_limit",at};
        remaining -= n;
        if (predicate && overlaps(a,n,predicate,8)) throw Error{"indexed_predicate_alias",at};
        if (command_alias(a,n)) throw Error{"indexed_command_alias",at};
        for (auto t : tables)
            if (overlaps(a,n,t.address,t.bytes)) throw Error{"indexed_write_table_alias",at};
        for (auto i : indices)
            if (overlaps(a,n,i.address,i.bytes)) throw Error{"indexed_index_alias",at};
        const auto it = std::ranges::find(memory,a,&Snapshot::address);
        if (it == memory.end() || it->data.size() != n)
            throw Error{"indexed_write_extent_mismatch",at,a,n};
    };
    bool pending = false, displayed = false;
    size_t ordinal = 0;
    for (const auto& segment : plan.segments) for (const auto& step : segment.queue.steps) {
        if (const auto* sync = std::get_if<SyncStep>(&step)) {
            if (sync->kind == SyncStep::acquire && (sync->value == 0x103c0 || sync->value == 0x103e0))
                pending = false;
            continue;
        }
        if (const auto* grid = std::get_if<GridStep>(&step)) {
            if (pending) throw Error{"missing_indexed_acquire",grid->offset};
            if (segment.offset || grid->offset >= plan.wait->offset)
                throw Error{"unsupported_indexed_chain_grid",grid->offset};
            std::array<Word,8> image;
            for (Word j = 0; j < image.size(); ++j) {
                const auto value = register_value(grid->registers,0x2e40+j);
                if (!value) throw Error{"missing_indexed_clear_register",grid->offset};
                image[j] = *value;
            }
            const auto range = indexed_clear_extent(image);
            if (range.address == display_address) throw Error{"indexed_display_alias",grid->offset};
            output(range.address,range.bytes,grid->offset);
            passes.emplace_back().grid = grid;
            pending = true;
            continue;
        }
        const auto& draw = std::get<IndexedDrawStep>(step);
        const auto at = segment.offset + draw.indices.draw_offset;
        const auto target = indexed_tiled_bgra_target_from_cx([&](Word reg) {
            return register_value(draw.registers,0xa000+reg);
        });
        const bool display = at > plan.wait->offset;
        // All post-wait draws must form one final pass on the same surface.
        // A second pass could read a display version withheld until the last batch.
        if ((displayed && (!display || !pending)) || at >= plan.flip->offset ||
            display != (target.color.address == display_address) ||
            target.cmask == display_address)
            throw Error{"indexed_display_mismatch",at};
        displayed = display;
        if (pending) {
            const auto& prev = passes.back().target;
            if (passes.back().grid || prev.color != target.color || prev.cmask != target.cmask)
                throw Error{"missing_indexed_acquire",at};
        } else {
            output(target.color.address,target.color.size,at);
            if (target.cmask) output(target.cmask,target.cmask_bytes,at);
            passes.emplace_back().target = target;
            pending = true;
        }
        passes.back().draws.push_back({&draw,segment.address,ordinal++});
    }
    if (!displayed || ordinal != plan.draws) throw Error{"missing_indexed_display_draw",0};
    // A zero predicate is stable only after excluding every prior writer.
    if (predicate) {
        if (command_alias(predicate,8)) throw Error{"indexed_predicate_alias",plan.flip->offset};
        const auto bytes = resource_range(predicate,8,memory);
        if (std::ranges::any_of(bytes,[](uint8_t b) { return b != 0; }))
            throw Error{"unsupported_indexed_predicate",plan.flip->offset};
        std::erase_if(memory,[&](const auto& s) {
            return overlaps(s.address,s.data.size(),predicate,8);
        });
    }
    // The display wait grants access to the final pass only. Keep the
    // selected surface and its metadata out of every earlier read view.
    const auto& screen = passes.back().target;
    std::vector<Snapshot> withheld;
    std::erase_if(memory,[&](const Snapshot& r) {
        if (r.address != display_address && (!screen.cmask || r.address != screen.cmask)) return false;
        withheld.push_back(r);
        return true;
    });
    for (const auto& t : tables) resource_range(t.address,t.bytes,memory);
    for (const auto& i : indices) resource_range(i.address,i.bytes,memory);

    IndexedExecution result;
    auto stage = [&](Resource write) {
        auto prior = std::ranges::find(memory,write.address,&Snapshot::address);
        if (prior == memory.end() || prior->data.size() != write.bytes.size())
            throw Error{"indexed_write_extent_mismatch",0};
        auto current = std::ranges::find(result.writes,write.address,&Resource::address);
        if (current == result.writes.end()) {
            result.writes.push_back(std::move(write));
            prior->data = result.writes.back().bytes;
        } else {
            current->bytes = std::move(write.bytes);
            prior->data = current->bytes;
        }
    };
    for (const auto& pass : passes) {
        if (pass.grid) {
            stage(indexed_clear(capture,*pass.grid,memory));
            ++result.grids;
            continue;
        }
        if (&pass == &passes.back())
            memory.insert(memory.end(),withheld.begin(),withheld.end());
        auto batch = render(std::span<const IndexedBatchItem>(pass.draws),std::span<const Snapshot>(memory));
        const auto& t = pass.target;
        if (batch.writes.size() != (t.cmask ? 2u : 1u) ||
            batch.writes[0].address != t.color.address || batch.writes[0].bytes.size() != t.color.size ||
            (t.cmask && (batch.writes[1].address != t.cmask || batch.writes[1].bytes.size() != t.cmask_bytes ||
                !std::ranges::all_of(batch.writes[1].bytes,[](uint8_t b) { return b == 0xff; }))))
            throw Error{"indexed_write_extent_mismatch",pass.draws.front().draw->indices.draw_offset};
        for (auto& write : batch.writes) stage(std::move(write));
        result.changed_pixels.push_back(batch.changed_pixels);
        result.distinct_rgb.push_back(batch.distinct_rgb);
    }
    return result;
}
}
