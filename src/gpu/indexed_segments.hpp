#pragma once
#include "gpu/buffer_view.hpp"
#include "gpu/conditional_indirect.hpp"
#include "gpu/indexed_queue.hpp"
#include "gpu/predicated_jump.hpp"
#include "gpu/submission.hpp"

#include <cstring>

namespace ps5::gpu {
// Queue steps retain physical segment-local offsets for scratch validation.
// Control records use logical offsets in issue order across all segments.
struct IndexedSegment {
    Address address;
    size_t offset;
    IndexedQueue queue;
    size_t words, consumed;
};

struct IndexedSegments {
    std::vector<IndexedSegment> segments;
    std::optional<RenderingWaitRequest> wait;
    std::optional<FlipRequest> flip;
    size_t draws{};
    // Only permitted immediately before a flip. Execution still has to
    // sample this predicate and handle its child before presenting.
    std::optional<PredicatedJump> before_flip;
};

inline IndexedSegments plan_indexed_segments(Submission input, Address base) {
    IndexedSegments plan;
    CommandReducer reducer;
    size_t total = 0, expansion = max_submission_words, vertices = generic_vertex_budget;
    size_t before_wait = 0;
    std::vector<Word> child;
    std::vector<std::pair<Address,size_t>> tables;
    auto overlaps = [](Address a, size_t n, Address b, size_t m) {
        return a < b ? b-a < n : a-b < m;
    };
    auto words = input.words;
    for (;;) {
        if (!base || base % 4 || words.empty() || words.size() > max_submission_words-total ||
            plan.segments.size() >= 9)
            throw Error{"invalid_indexed_segment",total,base,words.size_bytes()};
        check_resource_range(base,words.size_bytes());
        for (const auto& prev : plan.segments)
            if (overlaps(prev.address,prev.words*4,base,words.size_bytes()))
                throw Error{"indexed_segment_alias",total,base,words.size_bytes()};
        auto& segment = plan.segments.emplace_back(IndexedSegment{base,total,{},words.size(),words.size()});
        size_t start = 0;
        auto flush = [&](size_t end) {
            if (start == end) return;
            auto part = words.subspan(start,end-start);
            for (const auto& p : inspect({part,input.snapshots}, RegisterTables::indexed)) {
                if (p.pairs.empty()) continue;
                if (p.pairs.size() > expansion) throw Error{"table_limit",total+start+p.offset};
                expansion -= p.pairs.size();
                tables.emplace_back(p.address,p.pairs.size()*4);
            }
            auto queue = reducer.reduce_indexed({part,input.snapshots},base+start*4);
            for (auto& step : queue.steps) {
                if (auto* draw = std::get_if<IndexedDrawStep>(&step)) {
                    auto& indices = draw->indices;
                    indices.draw_offset += start;
                    indices.next_offset += start;
                    const auto cost = uint64_t(indices.count)*indices.instances;
                    if (cost > vertices) throw Error{"index_limit",total+indices.draw_offset};
                    vertices -= cost;
                    ++plan.draws;
                } else if (auto* grid = std::get_if<GridStep>(&step)) {
                    grid->offset += start;
                } else {
                    auto& sync = std::get<SyncStep>(step);
                    sync.offset += start;
                    if (sync.interrupt && end != words.size())
                        throw Error{"unsupported_sync",total+sync.offset};
                }
                segment.queue.steps.push_back(std::move(step));
            }
        };
        std::optional<ConditionalIndirect> next;
        for (size_t i = 0; i < words.size();) {
            const auto h = words[i];
            const size_t n = h == 0x80000000 ? 1 : 2+((h>>16)&0x3fff);
            if (n > words.size()-i) throw Error{"truncated_packet",total+i};
            if (plan.flip && !graphics_sync_words(words.subspan(i)))
                throw Error{"invalid_flip_tail",total+i};
            if (const auto sync = graphics_sync_words(words.subspan(i))) {
                if (sync > words.size()-i) throw Error{"unsupported_sync",total+i};
                i += sync;
                continue;
            }
            if (h == 0xc00c3f00) {
                const auto target = decode_conditional_indirect(words.subspan(i,n));
                if (!target) throw Error{"unsupported_indexed_branch",total+i};
                flush(i);
                if (target->words) {
                    next = target;
                    segment.consumed = i+n;
                    break;
                }
            } else if (h == 0xc0021018) {
                flush(i);
                if (plan.wait || !words[i+1] || words[i+3]) throw Error{"invalid_rendering_wait",total+i};
                plan.wait = RenderingWaitRequest{total+i,words[i+1],words[i+2]};
                before_wait = plan.draws;
            } else if (h == 0xc0022000) {
                flush(i);
                if (words.size()-i <= 12 || words[i+12] != 0xc004105c)
                    throw Error{"unsupported_indexed_predicate",total+i};
                try {
                    plan.before_flip = decode_predicated_jump(words.subspan(i,12));
                } catch (const std::runtime_error&) {
                    throw Error{"unsupported_indexed_predicate",total+i};
                }
                start = i += 12;
                continue;
            } else if (h == 0xc004105c) {
                flush(i);
                if (!plan.wait || plan.draws == before_wait || words[i+1] != plan.wait->handle ||
                    words[i+2] != plan.wait->index || words[i+3] != 1)
                    throw Error{"invalid_indexed_flip",total+i};
                plan.flip = FlipRequest{total+i,words[i+1],words[i+2],words[i+3],
                                        words[i+4] | (Address(words[i+5])<<32)};
            } else {
                i += n;
                continue;
            }
            start = i += n;
        }
        if (!next) {
            flush(words.size());
            break;
        }
        total += segment.consumed;
        if (next->words > max_submission_words-total) throw Error{"invalid_count",total};
        base = next->address;
        const auto bytes = resource_range(base,Address(next->words)*4,input.snapshots);
        child.resize(next->words);
        std::memcpy(child.data(),bytes.data(),bytes.size());
        words = child;
    }
    if (plan.wait && !plan.flip) throw Error{"missing_indexed_flip",plan.wait->offset};
    if (plan.flip) {
        const auto& steps = plan.segments.back().queue.steps;
        const auto* last = steps.empty() ? nullptr : std::get_if<SyncStep>(&steps.back());
        if (!last || !last->interrupt) throw Error{"missing_flip_release",plan.flip->offset};
    }
    for (const auto& [address,size] : tables)
        for (const auto& segment : plan.segments)
            if (overlaps(address,size,segment.address,segment.words*4))
                throw Error{"sync_table_alias",segment.offset,address,size};
    return plan;
}
}
