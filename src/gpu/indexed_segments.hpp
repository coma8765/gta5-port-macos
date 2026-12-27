#pragma once
#include "gpu/buffer_view.hpp"
#include "gpu/conditional_indirect.hpp"
#include "gpu/indexed_display_metadata.hpp"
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

// Only the live journal can retire these guest memory operations. Other
// execution consumers must reject them until they have an equivalent owner.
enum class IndexedTailPolicy { reject, uma };
// Each disjoint source and destination needs its own snapshot within the
// shared 128 MiB live working set. Other resources still consume that limit.
inline constexpr size_t indexed_copy_budget = 64u << 20;
struct IndexedTailCopy {
    size_t offset;
    Address source, destination;
    size_t bytes;
    bool operator==(const IndexedTailCopy&) const = default;
};

// ZPASS_DONE writes interleaved beginning and ending counter slots.
// The live journal owns the 256-byte result and the following 64-bit label.
struct IndexedOcclusionQuery {
    Address address;
    size_t offset, draw_offset, release_offset;
    uint64_t release_value;
    bool operator==(const IndexedOcclusionQuery&) const = default;
};

struct IndexedSegments {
    std::vector<IndexedTailCopy> copies;
    std::vector<IndexedSegment> segments;
    std::optional<RenderingWaitRequest> wait;
    std::optional<FlipRequest> flip;
    size_t draws{};
    size_t skipped_context_pairs{};
    // All rendering precedes the wait. Scan out existing registered bytes
    // only after the earlier offscreen work and labels retire.
    bool existing_display{};
    // Only permitted immediately before a flip. The repeated-wait path
    // protects this predicate and records active metadata for the journal.
    std::optional<PredicatedJump> before_flip;
    // Inline calls are speculative until queue history and all writes have
    // been checked. A scratch or output alias invalidates the whole plan.
    std::vector<BufferRange> guard_inputs;
    std::vector<std::pair<size_t,std::shared_ptr<const RegisterFile>>> depth_entries;
    std::shared_ptr<const RegisterFile> final_state;
    std::vector<IndexedOcclusionQuery> queries;
    // A second wait may confirm the original display slot after a
    // synchronized dispatch and draw. It never reclassifies that draw.
    std::optional<RenderingWaitRequest> repeated_wait;
    std::optional<IndexedTiledBgraTarget> display_metadata;

    // Ordered same-slot confirmations after guarded display phases.
    // The first two waits still delimit the clear and base draw.
    std::vector<RenderingWaitRequest> overlay_waits;

    void check_guard_write(Address a, size_t n, size_t offset) const {
        for (const auto& r : guard_inputs)
            if (a < r.address ? r.address - a < n : a - r.address < r.bytes)
                throw Error{"indexed_guard_alias",offset,a,n};
    }
};

inline IndexedSegments plan_indexed_segments(Submission input, Address base,
                                             IndexedTailPolicy tail = IndexedTailPolicy::reject,
                                             IndexedRegisterPolicy registers = IndexedRegisterPolicy::strict) {
    IndexedSegments plan;
    CommandReducer reducer;
    size_t total = 0, expansion = max_submission_words, vertices = generic_vertex_budget;
    size_t before_wait = 0, wait_step = 0, call_words = 0;
    auto protect = [&](Address address, size_t size) {
        check_resource_range(address,size);
        for (const auto& segment : plan.segments)
            if (address < segment.address ? segment.address-address < size :
                address-segment.address < segment.words*4)
                throw Error{"indexed_guard_alias",segment.offset,address,size};
        if (plan.guard_inputs.size() >= 128) throw Error{"indexed_guard_limit",total,address,size};
        plan.guard_inputs.push_back({address,size});
        return resource_range(address,size,input.snapshots);
    };
    std::vector<Word> child;
    std::vector<std::pair<Address,size_t>> tables;
    auto overlaps = [](Address a, size_t n, Address b, size_t m) {
        return a < b ? b-a < n : a-b < m;
    };
    // Allocation callbacks may replace the DCB while a query is open.
    // Carry logical offsets only. The measured step stays in its own segment.
    enum class QueryPhase { draw, end, release };
    struct PendingQuery { IndexedOcclusionQuery query; QueryPhase phase; };
    std::optional<PendingQuery> pending_query;
    auto complete_query = [&](IndexedOcclusionQuery q, std::span<const Word> r, size_t at) {
        const Address label = q.address + 256;
        if (r.size() < 8 || r[0] != 0xc0064900 || r[1] != 0x06200514 || r[2] != 0x40000000 ||
            r[3] != Word(label) || r[4] != Word(label >> 32) || r[7])
            throw Error{"unsupported_indexed_occlusion",q.offset};
        q.release_offset = at;
        q.release_value = r[5] | (uint64_t(r[6]) << 32);
        plan.queries.push_back(q);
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
            auto queue = reducer.reduce_indexed({part,input.snapshots},base+start*4,registers);
            segment.queue.skipped_context_pairs += queue.skipped_context_pairs;
            plan.skipped_context_pairs += queue.skipped_context_pairs;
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
        // Only locate the packet boundaries here. Both register spans
        // still go through the normal reducer and table accounting.
        auto registers_end = [&](size_t at, Error invalid) {
            while (at < words.size()) {
                const Word header = words[at];
                if (header != 0xc0039f00 && header != 0xc0036300 &&
                    header != 0xc0036400 && (header & 0xc000ffffu) != 0xc0007600)
                    break;
                const size_t length = 2+((header>>16)&0x3fff);
                if (length > words.size()-at) throw invalid;
                at += length;
            }
            return at;
        };
        std::optional<ConditionalIndirect> next;
        auto event_end = [&](size_t at, Address slot, Error invalid) {
            if (words.size()-at < 4 || words[at] != 0xc0024600 ||
                words[at+1] != 0x139 || words[at+2] != Word(slot) ||
                words[at+3] != Word(slot >> 32)) throw invalid;
            return at+4;
        };
        auto measure = [&](IndexedOcclusionQuery q, QueryPhase phase) {
            const Error invalid{"unsupported_indexed_occlusion",q.offset};
            auto& steps = segment.queue.steps;
            auto resume = [&](size_t at, QueryPhase wanted) {
                // Only a terminal, unconditional, nonempty successor can
                // continue the current phase. No intervening queue effects.
                const auto rest = words.subspan(at);
                const auto target = decode_conditional_indirect(rest);
                if (!target || rest.front() != 0xc00c3f00 || !target->words) return false;
                const auto previous = steps.size();
                flush(at);
                if (steps.size() != previous) throw invalid;
                next = target;
                pending_query = PendingQuery{q,wanted};
                return true;
            };
            if (phase == QueryPhase::draw) {
                const auto at = registers_end(start,invalid);
                if (resume(at,phase)) return;
                const auto draw = decode_indexed_packet(words,at);
                if (!draw) throw invalid;
                const auto previous = steps.size();
                flush(draw->next_offset);
                if (steps.size() != previous+1) throw invalid;
                auto* step = std::get_if<IndexedDrawStep>(&steps.back());
                if (!step || step->indices.draw_offset != draw->draw_offset) throw invalid;
                step->occlusion_address = q.address;
                q.draw_offset = total+draw->draw_offset;
                start = draw->next_offset;
                phase = QueryPhase::end;
            }
            if (phase == QueryPhase::end) {
                if (resume(start,phase)) return;
                start = event_end(start,q.address+8,invalid);
            }
            const auto release = registers_end(start,invalid);
            if (resume(release,QueryPhase::release)) return;
            const auto previous = steps.size();
            flush(release);
            if (steps.size() != previous) throw invalid;
            complete_query(q,words.subspan(release),total+release);
            start = release+8;
        };
        if (pending_query) {
            const auto pending = *pending_query;
            pending_query.reset();
            measure(pending.query,pending.phase);
        }
        // Locate only complete acquire units and indexed batches. flush()
        // validates the payloads, scratch addresses and register tables.
        auto overlay_acquire_end = [&](size_t at, Error invalid) {
            while (words.size()-at >= 2 && words[at] == 0xc0004600) at += 2;
            if (at == words.size() || (words[at] != 0xc0081000 && words[at] != 0xc0065800))
                throw invalid;
            const auto length = graphics_sync_words(words.subspan(at));
            if (!length || length > words.size()-at || !graphics_scratch_acquire(words[at+length-1]))
                throw invalid;
            return at+length;
        };
        auto overlay_batch_end = [&](size_t at, Error invalid) {
            at = registers_end(at,invalid);
            const auto first = at;
            while (const auto packet = decode_indexed_packet(words,at))
                at = registers_end(packet->next_offset,invalid);
            if (at == first) throw invalid;
            return at;
        };
        bool phase_guard = false, final_overlay = false;
        for (size_t i = start; !next && i < words.size();) {
            const auto h = words[i];
            const size_t n = h == 0x80000000 ? 1 : 2+((h>>16)&0x3fff);
            if (n > words.size()-i) throw Error{"truncated_packet",total+i};
            if (plan.flip && !graphics_sync_words(words.subspan(i)))
                throw Error{"invalid_flip_tail",total+i};
            // Additional phases open with an acquired metadata guard. The
            // final overlay instead ends at the guard preceding the flip.
            if (!plan.overlay_waits.empty() && !plan.flip && !final_overlay && !phase_guard &&
                (h == 0xc004105c || h == 0xc0022000))
                throw Error{"invalid_rendering_wait",total+i};
            if (plan.repeated_wait && !plan.flip && h != 0xc004105c && h != 0xc0022000 &&
                !(h == 0xc0064900 && words[i+2] == 0x60000000)) {
                const Error invalid{"invalid_rendering_wait",total+i};
                size_t at = overlay_acquire_end(i,invalid);
                if (at < words.size() && words[at] == 0xc0022000) {
                    phase_guard = true;
                } else {
                    at = overlay_batch_end(at,invalid);
                    if (words.size()-at < 13 || words[at] != 0xc0022000 || words[at+12] != 0xc004105c)
                        throw invalid;
                    final_overlay = true;
                }
                flush(at);
                start = i = at;
                continue;
            }
            if (const auto sync = graphics_sync_words(words.subspan(i))) {
                if (sync > words.size()-i) throw Error{"unsupported_sync",total+i};
                i += sync;
                continue;
            }
            if (h == 0xc0423700 && tail == IndexedTailPolicy::uma) {
                const Error invalid{"unsupported_indexed_occlusion",total+i};
                const auto w = words.subspan(i,68);
                const Address address = w[2] | (Address(w[3]) << 32);
                if (plan.wait || !plan.copies.empty() || plan.queries.size() >= 256 ||
                    w[1] != 0x40100200 || !address || address%8 ||
                    address > (Address{1} << 48)-264 ||
                    std::ranges::any_of(w.subspan(4), [](Word x) { return x != 0; }))
                    throw invalid;
                flush(i);
                start = event_end(i+68,address,invalid);
                measure({address,total+i,0,0,0},QueryPhase::draw);
                i = start;
                continue;
            }
            // A graphics WAIT_REG_MEM64 equality tag may read a completed
            // earlier queue's label. Require the entire canonical wrapper
            // and a satisfied, immutable snapshot. Never spin or signal it.
            if (h == 0xc0027904 && words.size()-i >= 16 && words[i+4] == 0xc0079300) {
                flush(i);
                const auto w = words.subspan(i,16);
                const Address label = w[6] | (Address(w[7])<<32);
                const Address reference = w[8] | (Address(w[9])<<32);
                if (total || plan.wait || w[1] != 0x342 || w[7] > 65535 ||
                    w[2] != (0xc8020000u | w[7]) || w[3] != w[6] || !label || label%8 ||
                    w[5] != 0x113 || w[10] != UINT32_MAX || w[11] != UINT32_MAX ||
                    w[12] != 0x19 || w[13] != 0xc0017904 || w[14] != 0x342 ||
                    w[15] != 0xc8000000 || plan.guard_inputs.size() >= 128)
                    throw Error{"unsupported_indexed_wait",i};
                const auto value = protect(label,8);
                uint64_t observed;
                std::memcpy(&observed,value.data(),sizeof(observed));
                if (observed != reference) throw Error{"unsatisfied_indexed_wait",i,label,8};
                segment.queue.steps.emplace_back(SyncStep{SyncStep::wait,i,16,label,reference,UINT64_MAX});
                start = i += 16;
                continue;
            }
            // Command/src/Memory.cpp WriteDma, blocking memory-to-memory
            // only. Keep these separate from the immediate scratch operation.
            // A disjoint batch can retire atomically with the final writes.
            if (h == 0xc0055000 && tail == IndexedTailPolicy::uma) {
                flush(i);
                if (plan.wait || !plan.draws || !plan.copies.empty())
                    throw Error{"unsupported_indexed_copy_order",total+i};
                size_t budget = indexed_copy_budget;
                std::vector<BufferRange> seen;
                while (i < words.size() && words[i] == h) {
                    if (words.size()-i < 7) throw Error{"truncated_packet",total+i};
                    const auto w = words.subspan(i,7);
                    const size_t bytes = w[6] & 0x3ffffff;
                    if (w[1] != 0x80000000 || (w[6] >> 26) != 16 || !bytes || bytes%4 ||
                        bytes > budget || plan.copies.size() >= 128)
                        throw Error{"invalid_indexed_copy",total+i};
                    auto endpoint = [&](size_t at) {
                        const auto a = Address(w[at]) | (Address(w[at+1]) << 32);
                        check_resource_range(a,bytes);
                        if (!a || a%4 ||
                            std::ranges::any_of(plan.segments,[&](const auto& part) {
                                return overlaps(a,bytes,part.address,part.words*4);
                            }) ||
                            std::ranges::any_of(seen,[&](auto r){ return overlaps(a,bytes,r.address,r.bytes); }))
                            throw Error{"indexed_copy_alias",total+i,a,bytes};
                        const auto data = resource_range(a,bytes,input.snapshots);
                        if (!std::ranges::any_of(input.snapshots,[&](const Snapshot& r) {
                                return r.address == a && r.data.size() == data.size();
                            })) throw Error{"indexed_copy_extent",total+i,a,bytes};
                        seen.push_back({a,bytes});
                        return a;
                    };
                    plan.copies.push_back({total+i,endpoint(2),endpoint(4),bytes});
                    budget -= bytes;
                    i += 7;
                }
                size_t wait = i;
                if (words.size()-i >= 8 && words[i] == 0xc0064900 && words[i+2] == 0x60000000)
                    wait += 8;
                if (wait == words.size() || words[wait] != 0xc0021018)
                    throw Error{"unsupported_indexed_copy_order",total+i};
                start = i;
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
                const Error invalid{"invalid_rendering_wait",total+i};
                if (!words[i+1] || words[i+3]) throw invalid;
                if (!plan.queries.empty()) throw Error{"unsupported_indexed_query_flip",total+i};
                const RenderingWaitRequest wait{total+i,words[i+1],words[i+2]};
                if (!plan.wait) {
                    plan.wait = wait;
                    wait_step = segment.queue.steps.size();
                    before_wait = plan.draws;
                } else {
                    // The display sequence may follow command buffer growth.
                    // wait_step indexes only this physical queue. Reject a
                    // previous segment's wait before using its step index.
                    if (tail != IndexedTailPolicy::uma || plan.wait->offset < segment.offset || plan.repeated_wait ||
                        !plan.copies.empty() || plan.wait->handle != wait.handle ||
                        plan.wait->index != wait.index) throw invalid;
                    // The first wait remains the display ownership boundary.
                    // No flip, signal, branch or additional draw can intervene.
                    // The consumer separately verifies the display address.
                    bool grid = false, draw = false, acquired = false;
                    for (const auto& step : std::span(segment.queue.steps).subspan(wait_step)) {
                        if (const auto* sync = std::get_if<SyncStep>(&step)) {
                            if (sync->kind == SyncStep::release && sync->mask == UINT64_MAX &&
                                !sync->timestamp) throw invalid;
                            if (sync->kind == SyncStep::acquire && graphics_scratch_acquire(sync->value))
                                acquired = true;
                        } else if (std::holds_alternative<GridStep>(step)) {
                            if (!acquired || grid) throw invalid;
                            grid = true;
                            acquired = false;
                        } else {
                            if (!grid || !acquired || draw ||
                                std::get<IndexedDrawStep>(step).indices.automatic) throw invalid;
                            draw = true;
                            acquired = false;
                        }
                    }
                    if (!draw || !acquired) throw invalid;
                    plan.repeated_wait = wait;
                }
            } else if (h == 0xc0022000) {
                flush(i);
                if (words.size()-i < 12) throw Error{"unsupported_indexed_predicate",total+i};
                PredicatedJump jump;
                try {
                    jump = decode_predicated_jump(words.subspan(i,12));
                } catch (const std::runtime_error&) {
                    throw Error{"unsupported_indexed_predicate",total+i};
                }
                const bool terminal = words.size()-i > 12 && words[i+12] == 0xc004105c;
                if (phase_guard && terminal) throw Error{"invalid_rendering_wait",total+i};
                const bool display_guard = terminal || phase_guard;
                if (terminal) plan.before_flip = jump;
                if (!terminal || plan.repeated_wait) {
                    if ((plan.wait && !(display_guard && plan.repeated_wait)) ||
                        jump.count > max_submission_words-total-words.size()-call_words ||
                        plan.guard_inputs.size() >= 128)
                        throw Error{"unsupported_indexed_predicate",total+i};
                    call_words += jump.count;
                    const auto predicate = protect(jump.predicate,8);
                    if (std::ranges::any_of(predicate, [](auto b) { return b != 0; })) {
                        // The child's push-clear disables pixel execution. Any
                        // local PS binding must still be complete and verified.
                        if (!display_guard && register_value(reducer.register_state(),0x2c08).has_value() !=
                            register_value(reducer.register_state(),0x2c09).has_value())
                            throw Error{"unproven_depth_shader_state",i};
                        const auto bytes = protect(jump.child,jump.count*4);
                        std::vector<Word> body(jump.count);
                        std::memcpy(body.data(),bytes.data(),bytes.size());
                        const Submission call{body,input.snapshots};
                        auto packets = [&] {
                            if (!display_guard) return depth_pass_packets(call);
                            for (auto it = segment.queue.steps.rbegin(); it != segment.queue.steps.rend(); ++it)
                                if (const auto* draw = std::get_if<IndexedDrawStep>(&*it)) {
                                    const auto previous = plan.display_metadata;
                                    auto metadata = indexed_display_metadata_pass(call,*draw,plan.display_metadata);
                                    if (previous && (previous->color != plan.display_metadata->color ||
                                        previous->cmask != plan.display_metadata->cmask ||
                                        previous->cmask_bytes != plan.display_metadata->cmask_bytes))
                                        throw Error{"invalid_display_metadata_target",total+i};
                                    return metadata;
                                }
                            throw Error{"missing_display_draw",total+i};
                        }();
                        for (const auto& packet : packets) {
                            if (packet.pairs.empty()) continue;
                            if (packet.pairs.size() > expansion) throw Error{"table_limit",i};
                            expansion -= packet.pairs.size();
                            protect(packet.address,packet.pairs.size()*4);
                            // CX is restored on return. NUM_INSTANCES is
                            // explicit in every subsequent indexed packet.
                            if (packet.opcode == 0x63 || packet.opcode == 0x64)
                                reducer.reduce({call.words.subspan(packet.offset,5),input.snapshots});
                        }
                        if (!display_guard) plan.depth_entries.emplace_back(total+i,reducer.register_state());
                    }
                }
                start = i += 12;
                if (phase_guard) {
                    // A wait never substitutes for an acquire. Each batch
                    // needs its own acquire after the guard or prior draws.
                    const Error invalid{"invalid_rendering_wait",total+i};
                    size_t at = registers_end(i,invalid);
                    do {
                        at = overlay_batch_end(overlay_acquire_end(at,invalid),invalid);
                    } while (at < words.size() && (words[at] == 0xc0004600 ||
                             words[at] == 0xc0081000 || words[at] == 0xc0065800));
                    while (words.size()-at >= 8 && words[at] == 0xc0064900 &&
                           words[at+2] == 0x60000000) at += 8;
                    if (words.size()-at < 4 || words[at] != 0xc0021018 ||
                        words[at+1] != plan.wait->handle || words[at+2] != plan.wait->index ||
                        words[at+3]) throw Error{"invalid_rendering_wait",total+at};
                    flush(at);
                    // Each phase consumes at least one protected predicate,
                    // bounded by the shared guard-input and call budgets.
                    plan.overlay_waits.push_back({total+at,words[at+1],words[at+2]});
                    phase_guard = false;
                    start = i = at+4;
                }
                continue;
            } else if (h == 0xc004105c) {
                flush(i);
                if (!plan.wait || !plan.draws || words[i+1] != plan.wait->handle ||
                    words[i+2] != plan.wait->index || words[i+3] != 1)
                    throw Error{"invalid_indexed_flip",total+i};
                if (plan.draws == before_wait) {
                    for (const auto& part : plan.segments)
                        for (const auto& step : part.queue.steps)
                            if (const auto* grid = std::get_if<GridStep>(&step);
                                grid && part.offset + grid->offset >= plan.wait->offset)
                                throw Error{"invalid_indexed_flip",total+i};
                    plan.existing_display = true;
                    if (plan.before_flip) {
                        const auto predicate = protect(plan.before_flip->predicate,8);
                        if (std::ranges::any_of(predicate, [](auto b) { return b != 0; }))
                            throw Error{"unsupported_indexed_predicate",total+i};
                    }
                }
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
        if (next->words > max_submission_words-total-call_words) throw Error{"invalid_count",total};
        base = next->address;
        for (const auto& r : plan.guard_inputs)
            if (overlaps(base,Address(next->words)*4,r.address,r.bytes))
                throw Error{"indexed_guard_alias",total,r.address,r.bytes};
        const auto bytes = resource_range(base,Address(next->words)*4,input.snapshots);
        child.resize(next->words);
        std::memcpy(child.data(),bytes.data(),bytes.size());
        words = child;
    }
    // Copies must be in the final physical buffer. No transfer may
    // consume their destinations before the live journal publishes them.
    if (!plan.copies.empty() && (!plan.existing_display ||
        plan.copies.front().offset < plan.segments.back().offset))
        throw Error{"unsupported_indexed_copy_order",plan.copies.front().offset};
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
    if (!plan.guard_inputs.empty()) {
        if (plan.flip && !plan.existing_display && !plan.repeated_wait)
            throw Error{"unsupported_indexed_predicate",0};
        for (const auto& part : plan.segments) for (const auto& step : part.queue.steps)
            if (auto sync = std::get_if<SyncStep>(&step);
                sync && sync->kind == SyncStep::release && sync->address)
                plan.check_guard_write(sync->address,8,part.offset+sync->offset);
    }
    // Later segments can introduce new dependencies, so validate the entire
    // write footprint only after the whole chain has been inspected.
    for (const auto& query : plan.queries) {
        auto disjoint = [&](Address address, size_t bytes) {
            if (bytes && overlaps(query.address,264,address,bytes))
                throw Error{"indexed_occlusion_alias",query.offset,query.address,264};
        };
        for (const auto& other : plan.queries)
            if (other.offset < query.offset) disjoint(other.address,264);
        for (const auto& [address,size] : tables) disjoint(address,size);
        for (const auto& r : plan.guard_inputs) disjoint(r.address,r.bytes);
        for (const auto& copy : plan.copies) {
            disjoint(copy.source,copy.bytes);
            disjoint(copy.destination,copy.bytes);
        }
        for (const auto& part : plan.segments) {
            disjoint(part.address,part.words*4);
            for (const auto& step : part.queue.steps) {
                if (const auto* draw = std::get_if<IndexedDrawStep>(&step))
                    disjoint(draw->indices.address,draw->indices.bytes);
                if (const auto* sync = std::get_if<SyncStep>(&step); sync && sync->address)
                    disjoint(sync->address,8);
            }
        }
    }
    plan.final_state = reducer.register_state();
    return plan;
}
}
