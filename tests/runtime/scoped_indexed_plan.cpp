#include "scoped_queue.hpp"
#include "scoped_feedback.hpp"
#include "scoped_automatic.hpp"
#include <iostream>
#include "../gpu/ordered_fixture.hpp"

#include <algorithm>
#include "scoped_chain_draw.hpp"
#include "ordered_color.hpp"
#include "scoped_indexed.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_indexed_plan_test_failed");
}

#include "interrupted_commit.hpp"
}

#include "scoped_indexed_import_test.hpp"
#include "scoped_ordered_indexed_test.hpp"
#include "scoped_split_compute_test.hpp"
#include "scoped_tiled_store_test.hpp"
#include "scoped_delayed_grid_test.hpp"

#include "scoped_indexed_segments_test.hpp"
#include "scoped_automatic_test.hpp"
int main() try {
    indexed_segments_test();
    for (bool shifted : {false, true}) {
        auto live = observed_fixture();
        auto& words = live.commands.words;
        for (size_t i = 0; i < words.size(); i += ((words[i] >> 16) & 0x3fff) + 2) {
            if (words[i] != 0xc0036300) continue;
            auto table = std::ranges::find(live.resources, words[i + 1], &gpu::Resource::address);
            const std::array<uint32_t, 4> counts{0x8b, 24, 0xb, words[i + 4] > 28 ? 40u : 24u};
            auto size = table->bytes.size();
            table->bytes.resize(size + sizeof(counts));
            std::memcpy(table->bytes.data() + size, counts.data(), sizeof(counts));
            words[i + 4] += 2;
        }
        // A nonzero first vertex need not be a multiple of the list size.
        // Expose only the selected bytes, ending exactly at capacity.
        const auto first_draw = std::ranges::find(words, 0xc0012d00u);
        check(first_draw != words.end());
        if (shifted) {
            auto resource = [&](uint64_t address) -> gpu::Resource& {
                auto it = std::ranges::find(live.resources, address, &gpu::Resource::address);
                check(it != live.resources.end());
                return *it;
            };
            constexpr uint32_t first = 5, count = 9, capacity = first + count;
            first_draw[1] = count;
            std::memcpy(resource(0x32000).bytes.data() + 12, &first, 4);
            auto& descriptors = resource(0x10000).bytes;
            for (size_t offset : {8, 24}) std::memcpy(descriptors.data() + offset, &capacity, 4);
            auto& vertices = resource(0x1000000);
            vertices.address += first * 32;
            vertices.bytes.resize(count * 32);
        }
        auto paused = live;
        std::erase_if(paused.resources, [](const auto& r) {
            return r.address < 0x30000 || (r.address >= 0x1000000 && r.address <= 0x2000000);
        });
        auto incomplete = paused;
        incomplete.commands.words[first_draw - words.begin() + 1] = 5;
        try {
            plan_automatic_inputs(incomplete, 0, [](uint64_t, std::span<uint8_t>) { check(false); });
            check(false);
        } catch (const gpu::Error& error) {
            check(std::string_view(error.reason) == "unsupported_draw");
        }
        auto alias = paused;
        try {
            plan_automatic_inputs(alias, 0x10000, [](uint64_t, std::span<uint8_t>) { check(false); });
            check(false);
        } catch (const gpu::Error& error) {
            check(std::string_view(error.reason) == "agc_descriptor_alias");
        }
        const auto inputs = plan_automatic_inputs(paused, 0, [&](uint64_t address, std::span<uint8_t> data) {
            // The scalar planner covers the entire V# allocation.
            if (address == 0x15000 && data.size() == 91 * 16) return;
            if (address == 0x16000 && data.size() == 16) return;
            const auto it = std::ranges::find(live.resources, address, &gpu::Resource::address);
            check(it != live.resources.end() && it->bytes.size() == data.size());
            std::ranges::copy(it->bytes, data.begin());
        });
        check(inputs.sampled.empty() && paused.resources.size() == live.resources.size());
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : paused.resources) memory.push_back({r.address, r.bytes});
        const auto& packet = std::get<gpu::CommandEvent>(inputs.frame.events.back());
        // A nonzero guest slot and terminal wait must name the registered
        // attachment regardless of the channel order used for scanout.
        auto display_frame = inputs.frame;
        display_frame.flip.buffer = 5;
        display_frame.rendering_wait = gpu::RenderingWaitRequest{0, 1, 4};
        const auto target = gpu::tiled_target(packet);
        if (!shifted) automatic_cancellation(live, target);
        services::VideoBuffers::Registration registration{1, {target.address + target.size, target.address}, {}, 4};
        for (auto format : {0u, 0x22000000u}) {
            std::array<uint32_t, 20> attrs{0, 0, 0, target.width, target.height, 0, 0, 0, format, 0x80000000};
            registration.attribute = std::bit_cast<decltype(registration.attribute)>(attrs);
            const auto match = runtime::match_registered_attachment(display_frame, registration);
            check(match.draw_offset == packet.offset && match.surface == target);
            QueueCompletion queue(gpu::video_slot_count);
            auto ticket = queue.reserve(display_frame.flip.buffer, display_frame.rendering_wait->index);
            check(ticket.slot_ticket == 1 && ticket.wait_ticket == 0);
            attrs[1] = 1;
            registration.attribute = std::bit_cast<decltype(registration.attribute)>(attrs);
            try {
                (void)runtime::match_registered_attachment(display_frame, registration);
                check(false);
            } catch (const gpu::Error& error) {
                check(std::string_view(error.reason) == "submission_registration_linear_display");
            }
        }
        const auto last = gpu::PrimitiveViews(packet, memory, gpu::FramePolicy::generic).checked_vertices();
        check(last.address == 0x2000000 + 24 * 32 && last.records == 12);
        for (const auto& event : inputs.frame.events) {
            const auto* draw = std::get_if<gpu::CommandEvent>(&event);
            if (!draw || draw->kind != gpu::CommandKind::draw) continue;
            const auto raster = gpu::resolve_raster(*draw, 320, 180, gpu::WindowOffset::unknown,
                                                     gpu::FramePolicy::generic);
            const auto view = gpu::PrimitiveViews(*draw, memory, gpu::FramePolicy::generic).checked_vertices();
            check(raster.first_vertex == (shifted ? 5 : 0) && raster.vertex_count == (shifted ? 9 : 6));
            check(view.address == 0x1000000 + 32 * raster.first_vertex && view.records == raster.vertex_count);
            break;
        }
        struct Labels {
            unsigned scratch{};
            void stage_scratch(size_t, uint64_t, uint32_t value) { check(value == scratch++ % 2); }
            void stage(uint64_t, std::span<const uint8_t>) { check(false); }
        } labels;
        auto sync = stage_automatic_labels(inputs.frame, paused.commands, labels);
        check(labels.scratch == 6 && sync.waits == 3 && sync.releases == 3 && sync.acquires == 6);
    }
    for (bool fresh : {false, true}) {
        using Work = ScopedQueueWork;
        auto frame = observed_fixture();
        auto& words = frame.commands.words;
        check(scoped_queue_work(frame, fresh) == Work::automatic);
        auto resumed = frame;
        resumed.commands.words.erase(resumed.commands.words.begin(), resumed.commands.words.begin()+2);
        check(scoped_queue_work(resumed, fresh) == Work::automatic);
        words.insert(words.end(), {0xc0021018, 1, 1, 0});
        check(scoped_queue_work(frame, fresh) == Work::automatic);
        words.insert(words.end(), {0xc0033500, 3, 0, 3, 0});
        check(scoped_queue_work(frame, fresh) == Work::indexed);
        words.insert(words.end(), {0xc0023f00, 0x700000, 0, 0x0f200003});
        check(scoped_queue_work(frame, fresh) == Work::chain);
        // A WRITE_DATA barrier can also follow an indexed draw without
        // a leading flip. Its second acquire is a separate packet.
        words = {0xc0042700, 3, 0x1000, 0, 3, 0};
        ordered_fixture::barrier(frame.commands);
        check(scoped_queue_work(frame, fresh) == Work::indexed);
        words.pop_back();
        try {
            (void)scoped_queue_work(frame, fresh);
            throw std::logic_error("accepted truncated acquire");
        } catch (const std::runtime_error& error) {
            check(std::string_view(error.what()) == "unsupported_scoped_submission");
        }
        words = {0xc004105c, 1, 0, 1, 0, 0, 0xc0064900, 0, 0, 0, 0, 0, 0, 0};
        check(scoped_queue_work(frame, fresh) == Work::sync);
        // Header-shaped data in a register write cannot select automatic work.
        words = {0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0, 0xc0017600, 9, 0xc0012d00};
        check(scoped_queue_work(frame, fresh) == (fresh ? Work::initial : Work::indexed));
        words.insert(words.end(), {0xc0012d00, 3, 2});
        frame.queue_id = 2;
        check(scoped_queue_work(frame, fresh) == Work::sync);
    }
    constexpr uint32_t base = 0x1000000, dcb = base + 0x100, label = base + 0x1000;
    constexpr uint32_t pred = base + 0x2000, descriptor = base + 0x3000;
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::live;
    capture.queue_id = capture.sequence = 1;
    capture.submit_pc = 0x400000;
    capture.resources.push_back({pred, std::vector<uint8_t>(8)});
    capture.commands.address = dcb;
    auto& w = capture.commands.words;
    w = {0xc0107600, 0x240};
    w.resize(18, 0xc0033500); // header-like data
    w.insert(w.end(), {0xc0064900, 0x528, 0x60000000, label, 0, 0, 0, 0,
                       0xc0021018, 4, 1, 0, 0xc0004600, 0x407});
    const auto nop = w.size();
    const auto scratch = dcb + uint32_t(nop + 1) * 4;
    w.insert(w.end(), {
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0x40000000, 0, 0, scratch, 0, 4,
        0xc0064900, 0x514, 0x20000000, scratch, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, scratch,
        0xc0053c00, 0x13, scratch, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x103e0});
    delayed_grid_tests(std::span(w).subspan(nop,47));
    std::vector<size_t> offsets;
    for (auto first : {0u, 6u}) {
        w.insert(w.end(), {0xc0036300, 0x900000, 0, 0x80000000, 2, 0xc0087600, 0x8c});
        w.resize(w.size() + 8);
        offsets.push_back(w.size() + 10);
        w.insert(w.end(), {0xc0002f00, 1, 0xc0012600, 0x800000, 0, 0xc0001300, 12,
                           0xc0017a00, 0x20000243, 0x401, 0xc0033500, 6, first, 6, 0});
    }
    const auto call = w.size();
    w.insert(w.end(), {0xc0022000, 0x31100, pred, 0, 0xc0023f01, 0x700000, 0, 0x0f200003,
                       0xc0022000, 0x1100, 0, 0});
    const auto flip = w.size();
    w.insert(w.end(), {0xc004105c, 4, 1, 1, 7, 9,
                       0xc0064900, 0x528, 0x40000000, label + 8, 0, 31, 2, 0,
                       0xc0064900, 0x528, 0x42000000, label + 16, 0, 42, 0, 0});
    for (bool fresh : {false, true}) check(scoped_queue_work(capture, fresh) == ScopedQueueWork::indexed);
    bool independent_inputs = true;
    check(scoped_feedback_offsets(capture,&independent_inputs) == std::pair<size_t,size_t>{0,0});
    check(!independent_inputs);
    const auto plan = plan_scoped_indexed(capture);
    check(plan.handle == 4 && plan.index == 1 && plan.argument == (9ull << 32 | 7) &&
          plan.draws == offsets && plan.sync.releases == 4 && plan.sync.acquires == 1 &&
          plan.sync.waits == 1 && plan.sync.dma == 1 && plan.sync.interrupt);
    auto reject = [&](const auto& bad) {
        try { (void)plan_scoped_indexed(bad); }
        catch (const gpu::Error&) { return; }
        throw std::runtime_error("indexed_plan_accepted_invalid_stream");
    };
    auto diagnostic = [&](const auto& input, bool preflight, size_t offset, std::string_view reason,
                          std::string_view stage = "packet") {
        try {
            if (preflight) (void)scoped_feedback_offsets(input);
            else (void)plan_scoped_indexed(input);
        } catch (const gpu::Error& e) {
            check(e.reason == reason && e.offset == offset && e.stage && e.stage == stage);
            if (offset < input.commands.words.size()) check(e.operation == input.commands.words[offset]);
            else check(offset == input.commands.words.size() && !e.operation);
            return e;
        }
        throw std::runtime_error("missing_indexed_diagnostic");
    };
    constexpr auto unsupported = "unsupported_scoped_indexed_submission";
    for (bool preflight : {true, false}) {
        auto bad = capture;
        bad.commands.words[offsets.front()] = 0xc0031500;
        diagnostic(bad, preflight, offsets.front(), unsupported);
        bad = capture;
        bad.commands.words[offsets.front()-9] = 0;
        diagnostic(bad, preflight, offsets.front()-10, "invalid_instances");
        bad = capture;
        bad.commands.words[offsets.back()+2] = UINT32_MAX;
        const auto extent = diagnostic(bad, preflight, offsets.back(), "invalid_index_extent");
        check(extent.address == 0x800000 && extent.bytes == 48);
        bad = capture;
        bad.commands.words[call+9] = 0;
        diagnostic(bad, preflight, call, "invalid_scoped_jump");
        bad = capture;
        bad.commands.words[nop+33] = 2;
        diagnostic(bad, preflight, nop+25, unsupported);
        bad = capture;
        bad.commands.words.resize(w.size()-8);
        diagnostic(bad, preflight, bad.commands.words.size(), unsupported);
    }
    check(plan.dispatches.empty());
    auto reject_marked = [&](const auto& bad) {
        reject(bad);
        try { (void)scoped_feedback_offsets(bad); }
        catch (const gpu::Error&) { return; }
        throw std::logic_error("accepted invalid marked flush");
    };
    {
        // A DCB marker can enclose the flush following a direct grid.
        std::vector<uint32_t> prefix{0xc0036300, 0x900000, 0, 0x80000000, 2, 0xc0087600, 0x240};
        prefix.resize(15, 0xc0031500);
        prefix.insert(prefix.end(), {0xc0031500, 4, 1, 1, 0x41,
            0xc001102c, 0x64636261, 0, 0xc0004600, 0x410,
            0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x380,
            0xc0017904, 0x342, 0xc2000000});
        auto marked = capture;
        marked.commands.words.insert(marked.commands.words.begin(), prefix.begin(), prefix.end());
        marked.commands.address -= prefix.size() * 4;
        (void)scoped_feedback_offsets(marked);
        const auto checked = plan_scoped_indexed(marked);
        check(checked.dispatches == std::vector<size_t>{15} && checked.sync.acquires == 2 &&
              checked.effects[0].kind == SyncStep::event && checked.effects[0].offset == 23 &&
              checked.effects[1].kind == SyncStep::acquire && checked.effects[1].offset == 25 &&
              checked.effects[1].value == 0x380 && checked.draws.front() == offsets.front() + prefix.size());
        auto renamed = marked;
        renamed.commands.words[21] = 0x78797a;
        renamed.commands.words.erase(renamed.commands.words.begin() + 22);
        renamed.commands.words[20] = 0xc000102c;
        renamed.commands.address += 4;
        check(plan_scoped_indexed(renamed).effects[1].offset == 24);
        for (size_t pos : {1, 6, 16, 17, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35}) {
            auto bad = marked;
            if (pos == 16) bad.commands.words[pos] = 0;
            else bad.commands.words[pos] ^= pos == 22 ? UINT32_MAX : 1u;
            reject_marked(bad);
        }
        for (size_t end = 21; end < prefix.size(); ++end) {
            auto bad = marked;
            bad.commands.words.resize(end);
            reject_marked(bad);
        }
    }
    {
        auto opening = capture;
        auto& commands = opening.commands;
        commands.address -= 16 * 4;
        commands.words.insert(commands.words.begin(), {
            0xc0065800, 0, 8, 0, base >> 8, 0, 0x19, 0x280,
            0xc0064900, 0x528, 0x60010000, label, 0, 0, 0, 0});
        (void)scoped_feedback_offsets(opening);
        const auto ordered = plan_scoped_indexed(opening);
        check(ordered.sync.acquires == plan.sync.acquires + 1 &&
              ordered.sync.releases == plan.sync.releases + 1 &&
              ordered.effects[0].kind == SyncStep::acquire && ordered.effects[0].value == 0x280 &&
              ordered.effects[1].kind == SyncStep::release && ordered.effects[1].timestamp &&
              ordered.effects[1].address == label && ordered.effects[1].offset == 8);
        auto invalid = [&](size_t pos, uint32_t value) {
            auto bad = opening;
            bad.commands.words[pos] = value;
            for (bool early : {true, false})
                diagnostic(bad, early, pos < 8 ? 0 : 8, "unsupported_scoped_submission");
        };
        invalid(1, 1);
        invalid(2, 0);
        invalid(3, 0x100);
        invalid(5, 0x100);
        invalid(6, 0);
        invalid(7, 0x103e0);
        invalid(10, 0x60030000);
        invalid(11, 0);
        invalid(11, label + 4);
        invalid(12, 0x10000);
        commands.words[4] = UINT32_MAX;
        commands.words[5] = 0xff;
        reject(opening); // End past the 48-bit address space.
        commands.words.resize(7);
        reject(opening);
    }
    {
        // Set type before the remaining state. The second draw reuses all
        // four parameters across unrelated shader writes.
        auto reordered = capture;
        auto& stream = reordered.commands.words;
        const auto first = offsets.front(), second = offsets.back() - 10;
        std::rotate(stream.begin() + first - 10, stream.begin() + first - 3, stream.begin() + first);
        stream.erase(stream.begin() + second, stream.begin() + offsets.back());
        check(plan_scoped_indexed(reordered).draws == std::vector<size_t>{first, second});
        auto short_buffer = reordered;
        short_buffer.commands.words[first - 1] = 11; // second draw needs indices [6, 12)
        reject(short_buffer);
        auto direct = reordered;
        auto& words = direct.commands.words;
        words.erase(words.begin() + second, words.begin() + second + 5);
        words.insert(words.begin() + second, {0xc0042700, 6, 0x800018, 0, 6, 0});
        check(plan_scoped_indexed(direct).draws == std::vector<size_t>{first, second});
        words[second + 2] += 2;
        reject(direct);
    }
    {
        auto restore = capture;
        auto& b = restore.commands;
        b.words.insert(b.words.begin(), 10, 0xc0031500);
        b.words[0] = 0xc0087600;
        b.words[1] = 0x240;
        b.address -= 40;
        check(plan_scoped_indexed(restore).dispatches.empty());
        b.words[10] = 0xc0031500;
        reject(restore);
    }
    {
        std::vector<uint32_t> prefix{0xc00c7600, 0x240};
        prefix.resize(14, 0xc0031500); // payload never authorizes a dispatch
        auto restore = capture;
        restore.commands.words.insert(restore.commands.words.begin(), prefix.begin(), prefix.end());
        restore.commands.address -= prefix.size()*4;
        check(plan_scoped_indexed(restore).dispatches.empty());
        prefix.insert(prefix.end(), {0xc0031500, 128, 128, 1, 0x41, 0xc0004600, 0x407,
                                     0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103c0});
        auto mixed = capture;
        for (unsigned i = 0; i < 2; ++i) {
            auto& buffer = mixed.commands;
            buffer.words.insert(buffer.words.begin(), prefix.begin(), prefix.end());
            buffer.address -= prefix.size()*4; // retain scratch address
        }
        const auto checked = plan_scoped_indexed(mixed);
        check(checked.dispatches == std::vector<size_t>{14, 43} &&
              checked.draws.size() == 2 && checked.draws.front() == offsets.front() + 58 &&
              checked.sync.acquires == 3 && checked.sync.releases == plan.sync.releases);
        for (auto pos : {1, 14, 15, 16, 17, 18, 19, 20, 21, 28}) {
            auto malformed = mixed;
            malformed.commands.words[pos] = 0;
            reject(malformed);
        }
        auto offscreen = mixed;
        offscreen.commands.words.resize(2 * prefix.size());
        const auto stores = plan_scoped_indexed(offscreen);
        check(!stores.handle && !stores.sync.interrupt && stores.dispatches == checked.dispatches);
        // State setup belongs to the next draw. Packet-like payloads must
        // neither end the state interval nor authorize another launch.
        auto staged = offscreen;
        auto& stream = staged.commands.words;
        stream.insert(stream.begin()+19, {
            0xc0039f00, 0x920000, 0, 0x80000000, 2,
            0xc0036300, 0x930000, 0, 0x80000000, 2,
            0xc0036400, 0x940000, 0, 0x80000000, 1,
            0xc0087600, 0x8c, 0xc0004600, 0x407, 0xc0031500, 0, 0, 0, 0, 0});
        (void)scoped_feedback_offsets(staged);
        reject(staged); // Executable planning must resolve the UC table.
        staged.resources.push_back({0x940000, std::vector<uint8_t>(8)});
        const auto ordered = plan_scoped_indexed(staged);
        check(ordered.dispatches == std::vector<size_t>{14,68} && ordered.sync.acquires == 2 &&
              ordered.effects.size() == 4 && ordered.effects[0].kind == SyncStep::event &&
              ordered.effects[0].offset == 44 && ordered.effects[1].kind == SyncStep::acquire &&
              ordered.effects[1].offset == 46 && ordered.effects[2].offset == 73 &&
              ordered.effects[3].offset == 75);
        auto invalid = [&](size_t pos, uint32_t value, size_t packet) {
            auto bad = staged;
            bad.commands.words[pos] = value;
            for (bool preflight : {true,false}) diagnostic(bad, preflight, packet, unsupported);
        };
        invalid(20, 1, 19); // unaligned CX
        invalid(27, 0, 24); // malformed SH
        invalid(33, 0, 29); // empty UC
        invalid(35, 0xa5, 34); // crosses the graphics user bank
        invalid(35, 0x240, 34); // compute state
        for (auto op : {0xc0031500u, 0xc0033500u, 0xc0064900u, 0xc0065800u, 0xc0081000u})
            invalid(34, op, 34);
        invalid(45, 0x410, 44);
        invalid(46, 0xc0036300, 46); // no state between flush and acquire
        invalid(47, 0x4000, 46);
        auto ranged = staged;
        ranged.commands.words[53] = 0x280;
        for (bool early : {true, false})
            diagnostic(ranged, early, 46, "unsupported_scoped_submission");
        auto stronger = staged;
        stronger.commands.words[53] = 0x103e0;
        for (bool preflight : {true,false})
            diagnostic(stronger, preflight, 46, "unsupported_scoped_submission");
        constexpr std::pair<size_t,size_t> truncations[] = {
            {19,19}, {28,24}, {43,34}, {44,44}, {45,44}, {46,46}, {53,46}};
        for (auto [end, packet] : truncations) {
            auto bad = staged;
            bad.commands.words.resize(end);
            for (bool preflight : {true,false}) diagnostic(bad, preflight, packet, unsupported);
        }
        auto completed = offscreen;
        completed.commands.words.insert(completed.commands.words.end(), w.end() - 8, w.end());
        check(plan_scoped_indexed(completed).sync.interrupt);
        offscreen.commands.words.pop_back();
        reject(offscreen);
        auto late = capture;
        late.commands.words.insert(late.commands.words.begin() + offsets.front() + 5,
                                   prefix.begin(), prefix.end());
        reject(late);
    }
    {
        std::vector<uint32_t> prefix{0xc00e7600, 0x240};
        prefix.resize(16, 0xc0031500);
        std::vector<size_t> launches;
        for (auto groups : {4u, 16u, 8u, 32u}) {
            prefix.insert(prefix.end(), {0xc0036300, 0x900000, 0, 0x80000000, 2, 0xc0087600, 0x240});
            prefix.resize(prefix.size() + 8, 0xc0031500);
            launches.push_back(prefix.size());
            prefix.insert(prefix.end(), {0xc0031500, groups, 1, 1, 0x41});
        }
        const auto flush = prefix.size();
        prefix.insert(prefix.end(), {0xc0004600, 0x407, 0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103e0});
        auto mixed = capture;
        mixed.commands.words.insert(mixed.commands.words.begin(), prefix.begin(), prefix.end());
        mixed.commands.address -= prefix.size() * 4;
        const auto checked = plan_scoped_indexed(mixed);
        check(checked.dispatches == launches && checked.draws.front() == offsets.front() + prefix.size() &&
              checked.sync.acquires == 2 && checked.sync.interrupt);
        for (size_t pos : {size_t(1), launches[0]-9, launches[0]+1, launches[1]+2,
                           launches[2]+3, launches[3]+4, flush+1, flush+2, flush+9}) {
            auto bad = mixed;
            bad.commands.words[pos] = 0;
            reject(bad);
        }
        auto bad = mixed;
        bad.commands.words[flush+1] = 0;
        for (bool preflight : {true, false}) diagnostic(bad, preflight, flush, unsupported);
        bad = mixed;
        bad.commands.words[flush+9] = 0;
        for (bool preflight : {true, false})
            diagnostic(bad, preflight, flush+2, "unsupported_scoped_submission");
        bad = mixed;
        bad.commands.words[16] = 0xc0039f00; // missing first SH table
        reject(bad);

        // Only one complete CX restore may separate the grid from its flush.
        auto restored = mixed;
        auto& commands = restored.commands.words;
        commands.insert(commands.begin() + flush, {0xc0039f00, 0x920000, 0, 0x80000000, 2});
        restored.commands.address -= 20;
        check(plan_scoped_indexed(restored).dispatches == launches);
        for (auto op : {0xc0036300u, 0xc0036400u}) {
            bad = restored;
            bad.commands.words[flush] = op;
            reject(bad);
        }
        bad = restored;
        bad.commands.words[flush+4] = 0;
        reject(bad);
        bad = restored;
        bad.commands.words.resize(flush + 14);
        for (bool preflight : {true, false}) diagnostic(bad, preflight, flush+7, unsupported);
        bad.commands.words.resize(flush + 7);
        for (bool preflight : {true, false}) diagnostic(bad, preflight, flush+7, unsupported);
        bad = restored;
        bad.commands.words.insert(bad.commands.words.begin()+flush+5,
                                  {0xc0039f00, 0x920000, 0, 0x80000000, 2});
        bad.commands.address -= 20;
        reject(bad);
        // The stronger acquire is authorized exactly once at the next packet.
        bad = restored;
        bad.commands.words.insert(bad.commands.words.begin()+flush+7,
                                  {0xc0039f00, 0x920000, 0, 0x80000000, 2});
        bad.commands.address -= 20;
        reject(bad);
        bad = restored;
        bad.commands.words.insert(bad.commands.words.begin()+flush+15,
                                  commands.begin()+flush+7, commands.begin()+flush+15);
        bad.commands.address -= 32;
        reject(bad);
        commands.insert(commands.begin(), {0xc0039f00, 0, 0, 0x80000000, 0});
        restored.commands.address -= 20;
        for (auto& offset : launches) offset += 5;
        const auto shifted = plan_scoped_indexed(restored);
        check(shifted.dispatches == launches && shifted.draws.front() == checked.draws.front()+10 &&
              shifted.sync.acquires == 2 && shifted.sync.interrupt);
        for (size_t i = 0; i < 5; ++i) {
            bad = restored;
            bad.commands.words[i] ^= 1;
            reject(bad);
        }
    }
    gpu::SubmissionCapture feedback;
    {
        std::vector<uint32_t> prefix{0xc01e7600, 0xc};
        prefix.resize(32, 0xc0031500);
        prefix.insert(prefix.end(), {
            0xc0036400, 0x900000, 0, 0x80000000, 1,
            0xc0002f00, 1, 0xc0012600, 0x800002, 0, 0xc0001300, 9,
            0xc0017a00, 0x20000243, 0x400, 0xc0033500, 6, 0, 6, 0,
            0xc0036300, 0x910000, 0, 0x80000000, 10, 0xc00e7600, 0x240});
        prefix.resize(prefix.size() + 14);
        prefix.insert(prefix.end(), {0xc0004600, 0x407, 0xc0004600, 0x410,
                                    0xc0004600, 0x2e, 0xc0004600, 0x2c});
        const auto pad = prefix.size();
        prefix.insert(prefix.end(), w.begin() + nop, w.begin() + nop + 47);
        const auto dispatch = prefix.size();
        prefix.insert(prefix.end(), {0xc0031500, 16, 16, 1, 0x41});
        auto mixed = capture;
        auto& b = mixed.commands;
        b.address -= prefix.size() * 4;
        for (auto pos : {14, 20, 28, 31}) prefix[pad + pos] = uint32_t(b.address + (pad + 1) * 4);
        b.words.insert(b.words.begin(), prefix.begin(), prefix.end());
        mixed.resources.push_back({0x900000, {0x42, 2, 0, 0, 4, 0, 0, 0}});
        const auto checked = plan_scoped_indexed(mixed);
        auto raw = mixed;
        raw.resources.clear();
        independent_inputs = true;
        check(scoped_feedback_offsets(raw,&independent_inputs) == std::pair<size_t,size_t>{47,dispatch});
        check(!independent_inputs);
        const auto missing = diagnostic(raw, false, 32, "missing_range", "resource");
        check(missing.address == 0x900000 && missing.bytes == 8);
        check(checked.offscreen_draw == 47 && checked.offscreen_dispatch == dispatch &&
              checked.dispatches.empty() && checked.draws.size() == 2 &&
              checked.draws.front() == offsets.front() + prefix.size() &&
              checked.sync.acquires == 2 && checked.sync.waits == 2 &&
              checked.sync.releases == plan.sync.releases + 1 && checked.sync.interrupt);
        for (auto pos : {1, 32, 35, 40, 43, 46, 47, 48, 50, 52, 55, 56, 57, 58, 74, 81,
                         114, 128, 129, 130, 131, 132}) {
            auto bad = mixed;
            bad.commands.words[pos] = 0;
            reject(bad);
        }
        // Structural scans admit alternate bounded grids. The copy proof
        // later requires exact equality with both live image views.
        for (const auto x : {16u,32u}) {
            auto rectangle = mixed;
            auto& words = rectangle.commands.words;
            words[dispatch+1] = x;
            words[dispatch+2] = 512/x;
            check(scoped_feedback_offsets(rectangle).second == dispatch);
            check(plan_scoped_indexed(rectangle).offscreen_dispatch == dispatch);
            words[dispatch+3] = 2;
            reject(rectangle);
            words[dispatch+3] = 1;
            words[dispatch+1] = UINT32_MAX;
            reject(rectangle);
        }
        // Structural eligibility does not imply the feedback evaluator
        // supports this geometry. Keep the copy and barrier offsets intact.
        auto varied = mixed;
        auto& v = varied.commands.words;
        v[0] = 0xc00e7600;
        v[16] = 0xc00e7600;
        v[17] = 0x1a;
        v[38] = 2;
        v[40] = 0x800000;
        v[46] = 0x401;
        v[48] = v[50] = 3;
        v[49] = 6;
        check(plan_scoped_indexed(varied).offscreen_draw == 47);
        ++v[49];
        reject(varied);
        // The last indirect UC write sets width, overriding an earlier
        // direct write even when snapshots are unavailable in pass one.
        auto indirect = mixed;
        auto& u = indirect.commands.words;
        std::rotate(u.begin()+32, u.begin()+37, u.begin()+47);
        u[41] = 0x401; // unaligned for 32-bit, valid after the UC load
        indirect.resources.back().bytes = {0x43, 2, 0, 0, 0, 4, 0, 0};
        check(scoped_feedback_offsets(indirect).first == 47);
        check(plan_scoped_indexed(indirect).offscreen_draw == 47);
        indirect.resources.back().bytes[4] = 1;
        check(scoped_feedback_offsets(indirect).first == 47);
        const auto fault = diagnostic(indirect, false, 47, "invalid_index_extent");
        check(fault.address == 0x800002 && fault.bytes == 36);
        auto reordered = mixed;
        auto& stream = reordered.commands.words;
        std::rotate(stream.begin() + 37, stream.begin() + 42, stream.begin() + 47);
        check(scoped_feedback_offsets(reordered) == std::pair<size_t,size_t>{47,dispatch});
        auto duplicate = mixed;
        duplicate.commands.words.insert(duplicate.commands.words.begin() + prefix.size(),
                                         prefix.begin(), prefix.end());
        reject(duplicate);
        feedback = mixed;
        feedback.commands.address = base + 0x4000;
        for (auto start : {pad, prefix.size() + nop})
            for (auto pos : {14, 20, 28, 31})
                feedback.commands.words[start + pos] = uint32_t(feedback.commands.address + (start + 1) * 4);
        b.words.resize(dispatch + 5);
        const auto offscreen = plan_scoped_indexed(mixed);
        check(!offscreen.handle && !offscreen.sync.interrupt && offscreen.draws.empty() &&
              offscreen.offscreen_draw == 47 && offscreen.offscreen_dispatch == dispatch);
        b.words.pop_back();
        reject(mixed);
    }
    auto mutate = [&](size_t at, uint32_t value) {
        auto bad = capture;
        bad.commands.words.at(at) = value;
        reject(bad);
    };
    mutate(1, 0x241);
    mutate(20, 0x42000000); // premature interrupt
    mutate(21, pred); // release invalidates predicate
    mutate(nop + 33, 2); // unsatisfied wait
    for (auto type : {0x400u, 0x401u, 0x402u}) {
        auto varied = capture;
        varied.commands.words[offsets[0] - 9] = 2;
        varied.commands.words[offsets[0] - 1] = type;
        check(plan_scoped_indexed(varied).draws == offsets);
    }
    mutate(offsets[0] - 9, 0);
    mutate(offsets[0] - 9, gpu::generic_vertex_budget / 6); // second draw exceeds total
    mutate(offsets[0] - 1, 0x440); // byte swap
    mutate(offsets[0] - 1, 0x403);
    mutate(offsets[0] + 4, 0x20); // unsupported initiator modifier
    mutate(offsets[0], 0xc0031500); // dispatch
    mutate(offsets[1] + 2, UINT32_MAX); // index overrun
    mutate(call + 9, 0); // missing predicate disable
    mutate(flip + 2, 0);
    mutate(w.size() - 6, 0x40000000); // no EOP
    auto bad = capture;
    bad.resources.front().bytes[7] = 1;
    reject(bad);
    bad.resources.clear();
    reject(bad);
    bad = capture;
    bad.commands.words.resize(offsets[1] + 4);
    reject(bad);

    // Generated guest memory only. Prove staging is separate from publication.
    auto engine = cpu::unicorn();
    constexpr uint64_t slot = 0x100000, page = 0x4000;
    engine->map(slot, page, 6);
    engine->protect_data(slot, page, 6);
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(uint64_t(base)));
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    constexpr size_t tile = 65536, image = base + tile, extent = gpu::max_submission_bytes + tile;
    check(!mappings.map(*engine, {.rdi=slot, .rsi=extent + 2*tile, .rdx=0x32, .rcx=0x10}, all, all));
    engine->write(dcb, std::span(reinterpret_cast<const uint8_t*>(w.data()), w.size() * 4));
    auto snapshot = [&] {
        std::array<uint8_t, page> bytes{};
        engine->read(base, bytes);
        return bytes;
    };
    auto expected = snapshot();
    std::vector<uint8_t> pixels(extent, 0xa5);
    const auto block = std::span(pixels).first(tile);
    auto fails = [&](std::string_view reason, auto&& action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && snapshot() == expected);
            return;
        }
        throw std::runtime_error("accepted_invalid_attachment");
    };
    {
        // Reuse the same UC and index state across a long offscreen run.
        // The display suffix retains its own two draws, jump and flip.
        auto mixed_run = [&](size_t count) {
            auto input = capture;
            input.commands.address = base + 0x4000;
            input.resources.push_back({0x940000, {0x43,2,0,0,0,4,0,0}});
            auto& v = input.commands.words;
            v = {0xc00c7600,0x240};
            v.resize(14);
            v.insert(v.end(), {0xc0031500,8,8,1,0x41, 0xc0017600,0x8c,7,
                0xc0004600,0x407, 0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
                0xc0002f00,2, 0xc0012600,0x800000,0, 0xc0001300,12});
            for (size_t j = 0; j < count; ++j)
                v.insert(v.end(), {0xc0017600,0x8c,uint32_t(j), 0xc0036400,0x940000,0,0x80000000,1,
                                   0xc0033500,6,0,6,0});
            v.insert(v.end(), {0xc0039f00,0x930000,0,0x80000000,1,
                0xc0064900,0x528,0x60000000,label,0,0,0,0,
                0xc0021018,4,1,0, 0xc0064900,0x528,0x60000000,label+8,0,0,0,0,
                0xc0004600,0x407, 0xc0004600,0x410, 0xc0004600,0x2e, 0xc0004600,0x2c});
            const auto start = v.size();
            v.insert(v.end(), w.begin()+nop, w.end());
            for (auto j : {14,20,28,31}) v[start+j] = input.commands.address + 4*(start+1);
            return input;
        };
        const auto split = plan_scoped_indexed(mixed_run(482));
        check(split.mixed_display() && split.pre_wait_count == 482 && split.draws.size() == 484 &&
              split.draws[481] < split.render_wait && split.draws[482] > split.render_wait);
        auto input = mixed_run(4094);
        check(scoped_feedback_offsets(input,&independent_inputs) == std::pair<size_t,size_t>{0,0});
        check(!independent_inputs);
        const auto ordered = plan_scoped_indexed(input);
        const auto wait = ordered.render_wait;
        check(ordered.handle == 4 && ordered.pre_wait_count == 4094 && ordered.draws.size() == 4096 &&
              ordered.draws.front() == 47 && ordered.draws[4093]+18 == wait &&
              ordered.draws[4094] == wait+20+offsets.front()-nop &&
              ordered.draws.back() == wait+20+offsets.back()-nop &&
              ordered.dispatches == std::vector<size_t>{14} && !ordered.offscreen_draw &&
              ordered.effects[2].timestamp && ordered.effects[2].offset == wait-8 &&
              ordered.effects[3].timestamp && ordered.effects[3].offset == wait+4 &&
              ordered.sync.waits == 1 && ordered.sync.interrupt);
        ScopedWriteSet journal(*engine,mappings,capture,descriptor);
        fails("invalid_scoped_operation_order", [&] {
            stage_scoped_runs(ordered,journal,[] { check(false); return 0ull; },
                              [](auto) { check(false); }, [](auto) { check(false); });
        });
        auto invalid = [&](const auto& stream) {
            reject(stream);
            try { (void)scoped_feedback_offsets(stream); }
            catch (const gpu::Error&) { return; }
            throw std::runtime_error("invalid_mixed_preflight");
        };
        invalid(mixed_run(4095));
        auto corrupt = [&](size_t pos, uint32_t value) {
            auto changed = input;
            changed.commands.words[pos] = value;
            invalid(changed);
        };
        corrupt(33,gpu::generic_vertex_budget / 6); // unresolved UC still costs expanded indices
        corrupt(53,0x240); // not a complete compute user restore
        {
            auto changed=input;
            auto& pending=changed.commands.words;
            pending.resize(55);
            pending.insert(pending.end(),{0xc00c7600,0x240});
            pending.resize(69);
            invalid(changed); // restore cannot replace the pending draw
            pending.insert(pending.end(),{0xc0031500,1,1,1,0x41});
            invalid(changed); // no launch between the graphics bank and draw
        }
        corrupt(55,0xc0064900); // release inside an unfinished draw run
        corrupt(wait-6,0x40000000);
        corrupt(wait,0xc0021019);
        corrupt(wait+6,0x40000000);
        corrupt(wait+13,0x410);
        auto& v = input.commands.words;
        v.erase(v.begin()+wait+67, v.begin()+wait+20+flip-nop);
        invalid(input); // pre-wait draws cannot satisfy a display flip
        v.resize(55);
        invalid(input); // dangling graphics bank
    }
    {
        // No effect at the rendering wait. The wait itself must end the
        // offscreen run. A dispatch and sync packets split other runs.
        const ScopedIndexedPlan runs{.handle=1, .dispatches={16},
            .draws={1,7,24,32,48,64,72,88}, .pre_wait_count=5, .render_wait=56,
            .effects={{SyncStep::acquire,40,8}, {SyncStep::release,80,8,label,0,UINT64_MAX,true}}};
        std::string trace;
        auto stage = [&](const auto& input, ScopedWriteSet& journal) {
            stage_scoped_runs(input,journal,
                [&] { trace += "T"; return uint64_t{7}; },
                [&](size_t at) { trace += "C" + std::to_string(at); },
                [&](auto run) { trace += "O" + std::to_string(run.size()); },
                [&](auto run) { trace += "D" + std::to_string(run.size()); });
        };
        ScopedWriteSet journal(*engine,mappings,capture,descriptor);
        stage(runs,journal);
        check(trace == "O2C16O2O1D2TD1" && journal.size() == 1 && snapshot() == expected);
        auto invalid = [&](auto mutate) {
            auto bad = runs;
            mutate(bad);
            ScopedWriteSet pending(*engine,mappings,capture,descriptor);
            fails("invalid_scoped_operation_order",[&] { stage(bad,pending); });
            fails("closed_scoped_write_set",[&] { pending.commit(); });
        };
        invalid([](auto& p) { p.handle = 0; });
        invalid([](auto& p) { p.pre_wait_count = 0; });
        invalid([](auto& p) { --p.pre_wait_count; });
        invalid([](auto& p) { p.pre_wait_count = p.draws.size(); });
        invalid([](auto& p) { p.render_wait = SIZE_MAX; });
        invalid([](auto& p) { p.offscreen_draw = 3; p.offscreen_dispatch = 9; });
        invalid([](auto& p) { p.draws[5] = p.render_wait+3; });
        invalid([](auto& p) { p.dispatches.push_back(p.render_wait+4); });
        invalid([](auto& p) { p.effects[0].offset = p.render_wait-4; });
        invalid([](auto& p) { p.effects[0].offset = p.render_wait; });
        invalid([](auto& p) { p.effects[0].offset = p.render_wait+1; });
        invalid([](auto& p) { p.draws.back() = p.draws[5]; });
    }
    // Independent draws bracket a full linear clear. Observe the private
    // result at the second draw without supplying a production renderer.
    {
        auto input = capture;
        auto& stream = input.commands.words;
        constexpr uint32_t constants = base + 0x5000, cx = base + 0x5100, sh = base + 0x5200;
        input.commands.address = base + 0x4000;
        auto add = [&](uint32_t address, std::vector<uint32_t> data) {
            auto& r = input.resources.emplace_back();
            r.address = address;
            r.bytes.resize(data.size()*4);
            std::memcpy(r.bytes.data(), data.data(), r.bytes.size());
        };
        // Independent draws use the same triangle but different PS programs.
        constexpr uint32_t table=base+0x7000, attrs=table+0x100, positions=attrs+0x100, indices=positions+0x100;
        for (uint32_t stage : {1u,2u,3u}) {
            const auto address = base + 0x6000 + stage*0x200;
            const auto code = address + 0x100;
            const bool vertex = stage == 2;
            std::vector<uint32_t> h(56);
            h[0]=0x34333231; h[1]=0x18; h[2]=address+128; h[4]=code; h[8]=address+96;
            h[16]=h.size()*4; h[17]=16; h[22]=(vertex?2:1)<<16; h[23]=2;
            h[24]=vertex?0xc8:8; h[25]=code>>8; h[26]=h[24]+1; h[32]=address+184; h[43]=11;
            std::fill_n(h.begin()+46,6,UINT32_MAX);
            if (vertex) {
                h[50]=0xffff0000; h[51]=2; h[12]=address+208; h[20]=1; h[52]=0x00020900;
            } else if (stage==3) {
                h[34]=address+208; h[38]=address+212; h[43]|=1<<16;
                h[44]=1<<16; h[52]=4; h[53]=12;
            }
            add(address,h);
            add(code,{stage,0,0,0});
        }
        add(indices,{0x10000,0x20002,1});
        add(table,{positions,8<<16,3,0x4022c});
        add(attrs,{0});
        add(positions,{0xbf800000,0xbf800000,0x40400000,0xbf800000,0xbf800000,0x40400000});
        for (const auto& r : input.resources)
            if (r.address>=table && r.address<=indices) engine->write(r.address,r.bytes);
        add(base+0x5400,{0xc8,(base+0x6500)>>8,0xc9,0,8,(base+0x6300)>>8,9,0,
            0x8b,8,0x8c,table,0x8d,0,0x8e,attrs,0x8f,0,11,2});
        add(base+0x5500,{8,(base+0x6700)>>8,9,0,11,32,13,0,14,0,15,0,
            16,(image+tile)>>8,17,0xc3200000,18,(127u<<14)|31,19,0x91b00fac,
            20,0,21,0x700000,22,0x6b0000,23,(image+2*tile)>>16,
            24,0x92,25,0xfff000,26,0x06500000,27,0});
        constexpr uint32_t initial_cx = base + 0x5800;
        add(initial_cx, {0x8e,15,0x8f,15,0x1c5,4,0x318,(image+tile)>>8,0x390,0,
            0x31b,0,0x31c,0x10008024,0x31d,0,0x31e,0x180028,0x31f,0,0x398,0,
            0x321,0,0x3a0,0,0x325,(image+2*tile)>>8,0x3a8,0,0x3b0,(127u<<14)|127,0x3b8,0x4dc6c000,
            0x200,0,0x201,0,0x203,0x10,0x204,0x01080000,0x205,0x240,0x207,0,0x2f8,0,
            0x2d5,0x02002000,0x292,2,0x1e0,0x20010001,0xb4,0,0xb5,0x3f800000,
            0x10f,0x42800000,0x110,0x42800000,0x111,0xc2800000,0x112,0x42800000,0x113,0x3f800000,0x114,0,
            0xc,0,0xd,0x800080,0x94,0,0x95,0x800080});
        add(cx, {0x318,image>>8,0x31c,0x8828,0x31e,0x48,0x325,0,0x3b8,0x4dc00000,0x95,0x800040});
        add(sh, {0x20c, 0x120, 0x20d, 0, 0x213, 0xb98, 0x207, 8, 0x208, 8, 0x209, 1});
        add(constants, {0x3f800000, 0, 0, 0x3f800000});
        auto barrier = [&] {
            stream.insert(stream.end(), {0xc0004600, 0x407, 0xc0004600, 0x410,
                                         0xc0004600, 0x2e, 0xc0004600, 0x2c});
            const auto start = stream.size();
            stream.insert(stream.end(), w.begin()+nop, w.begin()+nop+47);
            for (auto j : {14,20,28,31}) stream[start+j] = input.commands.address + 4*(start+1);
        };
        stream = {0xc0017a00,0x10000242,4, 0xc0017900,0x24a,0, 0xc0002f00,1,
                  0xc0012600,indices,0, 0xc0001300,6, 0xc0017a00,0x20000243,0x400,
                  0xc0036300,base+0x5400,0,0x80000000,10,
                  0xc0017600,0xc,17, 0xc0039f00,initial_cx,0,0x80000000,39};
        const auto first = stream.size();
        stream.insert(stream.end(), {0xc0033500,3,0,3,0, 0xc0039f00,cx,0,0x80000000,6});
        barrier();
        stream.insert(stream.end(), {0xc0036300,sh,0,0x80000000,6, 0xc00c7600,0x240,
            image>>8,0xc3800000,(127u<<14)|31,0xd0000f2e,0,0,0,0,constants,16<<16,1,0x4dfac});
        const auto grid = stream.size();
        stream.insert(stream.end(), {0xc0031500,16,16,1,0x41, 0xc0004600,0x407,
                                     0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
        barrier();
        stream.insert(stream.end(), {0xc0036300,base+0x5500,0,0x80000000,18, 0xc0017600,0xc,23});
        const auto second = stream.size();
        stream.insert(stream.end(), {0xc0033500,3,3,3,0});
        barrier();
        stream.insert(stream.end(), {0xc0064900,0x528,0x40000000,label,0,31,0,0});
        check(scoped_feedback_offsets(input,&independent_inputs) == std::pair<size_t,size_t>{0,0});
        check(independent_inputs);
        const auto ordered = plan_scoped_indexed(input);
        check(!ordered.mixed_display() && ordered.pre_wait_count == ordered.draws.size());
        check(!ordered.handle && !ordered.sync.interrupt && !ordered.offscreen_draw &&
              ordered.draws == std::vector<size_t>{first,second} &&
              ordered.dispatches == std::vector<size_t>{grid} &&
              ordered.sync.waits == 3 && ordered.sync.acquires == 4 && ordered.sync.releases == 4);
        // A true conditional call between independent draws. The child
        // pushes cleared CX, emits a zero-input primitive and restores CX.
        // Its SH, UC and instance writes survive the pop.
        {
            using W = uint32_t;
            const auto saved = input;
            constexpr W body = base+0x8000, regs = body+0x200, control = regs+0x100;
            constexpr W header = body+0x400, code = header+0x100;
            std::vector<W> program{0xbf900009,0xf8000941,0,0xbf8cff0f,
                                   0x7e000280,0xf80008cf,0,0xbf810000};
            std::vector<W> h(52);
            h[0]=0x34333231; h[1]=0x18; h[2]=header+128; h[4]=code; h[8]=header+96;
            h[16]=h.size()*4; h[17]=program.size()*4; h[22]=2u<<16; h[23]=4;
            h[24]=0xc8; h[25]=code>>8; h[26]=0xc9; h[28]=0x8a; h[29]=1;
            h[30]=0x8b; h[31]=0x30000; h[32]=header+184; h[43]=11;
            std::fill_n(h.begin()+46,6,UINT32_MAX);
            add(header,h);
            add(code,program);
            add(regs,{0,0x60,0x200,0x70,0x202,0xcc0000,0x10,3,0x2f8,0,
                      0x12,1,0x13,2,0x14,1,0x15,2,0x1a,0,0x1b,0,0x1c,0,0x1d,0,0x203,0});
            add(control,{0xc8,code>>8,0xc9,0,0x8a,1,0x8b,0x30000,0x80,42});
            std::vector<W> child{0xc0031068,3,0,0,0,0xc0001000,0,0xc0004600,0x2c,
                                 0xc0039f00,regs,0,0x80000000,14,
                                 0xc0036300,control,0,0x80000000,5,
                                 0xc0017900,0x242,17,0xc0017900,0x24a,5,
                                 0xc0002f00,2,0xc0012d00,3,2,0xc0011068,2,0};
            add(body,child);
            input.resources.front().bytes.back() = 1; // upper half of the u64 predicate
            stream.resize(stream.size()-8);
            const auto at = stream.size();
            stream.insert(stream.end(), {0xc0022000,0x31100,pred,0,0xc0023f01,body,0,
                0x0f200000u|W(child.size()),0xc0022000,0x1100,0,0});
            barrier();
            stream.insert(stream.end(), {0xc0017a00,0x10000242,4});
            const auto third = stream.size();
            stream.insert(stream.end(), {0xc0033500,3,0,3,0});
            barrier();
            stream.insert(stream.end(), {0xc0064900,0x528,0x40000000,label,0,31,0,0});
            check(scoped_feedback_offsets(input)==std::pair<size_t,size_t>{0,0});
            const auto plan = plan_scoped_indexed(input);
            check(plan.draws==std::vector<size_t>{first,second,third} && plan.dispatches==ordered.dispatches);
            auto reduce = [&](const auto& frame) {
                std::vector<IndexedPassBindings> passes;
                indexed_detail::Bank final;
                scoped_indexed_draws(frame,0,0,0,0,0,&final,plan.dispatches,nullptr,&passes);
                check(passes.size()==3 && passes[1].cx==passes[2].cx && passes[1].index.instances==1 &&
                      passes[1].sh.at(8)==passes[2].sh.at(8) && passes[2].sh==final);
                return passes.back();
            };
            const auto last = reduce(input);
            check(last.uc.at(0x24a)==5 && last.index.instances==2 && last.sh.at(0x80)==42 &&
                  last.sh.at(0xc8)==code>>8);
            const auto next = IndexedRasterQueue::initial().pending(input);
            auto successor = input;
            ++successor.sequence;
            check(next.inherited(successor).at(0x203)==0x10);
            auto patch = [&](auto& frame, W address, size_t i, W value) {
                auto r=std::ranges::find(frame.resources,address,&gpu::Resource::address);
                check(r!=frame.resources.end() && (i+1)*4<=r->bytes.size());
                std::memcpy(r->bytes.data()+i*4,&value,4);
            };
            auto invalid = [&](W addr,size_t i,W value) {
                auto bad = input;
                patch(bad,addr,i,value);
                reject(bad);
            };
            invalid(body,31,3); // missing pop
            invalid(body,26,UINT32_MAX); // exceeds vertex budget
            invalid(body,28,0); // zero vertices
            invalid(regs,3,0x72); // depth enabled
            invalid(regs,5,0xcc0010); // color enabled
            invalid(regs,15,3); // out-of-place depth expand
            invalid(regs,27,0x40); // pixel kill
            invalid(control,2,0x8a); // incomplete primitive
            invalid(control,8,0x240); // compute write
            invalid(control,7,0x30002); // nonempty bank
            invalid(code,0,0xbf900001); // unrelated send message
            invalid(code,4,0xe0702000); // buffer store
            invalid(code,4,0xbf820000); // branch
            invalid(code,7,0xbf800000); // no END
            auto bad = input;
            patch(bad,regs,26,0x8f);
            patch(bad,regs,27,1);
            reject(bad);
            bad = input;
            bad.commands.words[at+7]--;
            reject(bad);
            bad = input;
            bad.commands.words[bad.commands.words.size()-5]=pred;
            reject(bad);
            bad = input;
            patch(bad,regs,26,0x2dc);
            patch(bad,regs,27,1);
            reject(bad);
            bad = input;
            bad.resources.front().bytes.resize(16);
            reject(bad);
            bad = input;
            patch(bad,base+0x5500,2,0x80);
            patch(bad,base+0x5400,6,0x80);
            bool partial = false;
            try { (void)reduce(bad); }
            catch (const std::runtime_error& e) {
                partial = std::string_view(e.what()) == "unsupported_scoped_indexed_draw";
            }
            check(partial);
            auto skipped = input;
            skipped.resources.front().bytes.back()=0;
            patch(skipped,code,4,0xe0702000);
            check(plan_scoped_indexed(skipped).draws==plan.draws);
            const auto untouched = reduce(skipped);
            check(untouched.index.instances==1 && !untouched.sh.contains(0x80));
            input = saved;
        }
        {
            auto tail = input;
            auto& words = tail.commands.words;
            const auto start = words.size()-8;
            constexpr uint32_t controls = 0x940000;
            tail.resources.push_back({controls, std::vector<uint8_t>(8)});
            auto control = [&](uint32_t value) {
                const std::array pair{0x213u, value};
                std::memcpy(tail.resources.back().bytes.data(), pair.data(), 8);
            };
            control(0x992);
            words.insert(words.begin()+start, {
                0xc0036300, controls, 0, 0x80000000, 1,
                0xc0097600, 0x240, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                0xc0031500, 4, 5, 1, 0x41,
                0xc0004600, 0x407, 0xc0004600, 0x410,
                0xc0065800, 0x02007fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x8000,
                0xc0064900, 0x528, 0x60010000, label+8, 0, 0, 0, 0});
            (void)scoped_feedback_offsets(tail);
            const auto checked = plan_scoped_indexed(tail);
            check(checked.dispatches == std::vector<size_t>{grid, start+16} && checked.draws == ordered.draws &&
                  checked.sync.acquires == ordered.sync.acquires+1 && checked.buffer_continuations.empty());
            const auto effects = std::span(checked.effects).last(5);
            check(effects[0].offset == start+21 && effects[0].value == 0x407 &&
                  effects[1].offset == start+23 && effects[1].value == 0x410 &&
                  effects[2].offset == start+25 && effects[2].value == 0x8000 &&
                  effects[3].offset == start+33 && effects[3].timestamp);
            for (size_t pos : {0, 1, 4, 5, 6, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 31, 32}) {
                auto bad = tail;
                bad.commands.words[start+pos] = 0;
                reject(bad);
            }
            for (size_t pos = 6; pos < 33; ++pos) {
                auto bad = tail;
                bad.commands.words.resize(start+pos);
                reject(bad);
            }
            control(0x990);
            reject(tail);
            tail.resources.pop_back();
            reject(tail);
        }
        {
            auto marked = input;
            auto& commands = marked.commands;
            auto& words = commands.words;
            words.resize(second+5);
            words.insert(words.end(), {0xc000102c, 0x61, 0xc0004600, 0x407});
            const auto scratch = words.size()+4;
            ordered_fixture::barrier(commands);
            words.back() = 0x300;
            words.insert(words.end(), {0xc0017904, 0x342, 0xc2000000});
            words.insert(words.end(), stream.end()-8, stream.end());
            (void)scoped_feedback_offsets(marked);
            const auto checked = plan_scoped_indexed(marked);
            check(checked.draws == ordered.draws && checked.dispatches == ordered.dispatches &&
                  checked.sync.waits == 3 && checked.sync.dma == 2 && checked.sync.acquires == 5 &&
                  checked.sync.releases == 4 && checked.effects[checked.effects.size()-2].value == 0x300);
            for (size_t pos : {0, 4, 10, 11, 12, 14, 16, 18, 20, 25, 26, 28, 29, 31, 32, 36,
                               38, 39, 41, 44, 45, 48, 52, 53, 54, 55}) {
                auto bad = marked;
                bad.commands.words[scratch+pos] ^= 1;
                reject_marked(bad);
            }
            auto external = marked;
            for (auto i : {12, 18, 26, 29}) external.commands.words[scratch+i] = label;
            reject_marked(external);
            for (size_t end = scratch; end < scratch+56; ++end) {
                auto bad = marked;
                bad.commands.words.resize(end);
                reject_marked(bad);
            }
            auto original = snapshot();
            engine->write(commands.address, {reinterpret_cast<const uint8_t*>(words.data()), words.size()*4});
            ScopedWriteSet journal(*engine, mappings, marked, descriptor);
            stage_scoped_ordered(checked, journal, [] { return uint64_t{0}; }, [](size_t) {});
            const auto target = words[scratch+12];
            auto read_label = [&] {
                std::array<uint8_t,4> data{};
                engine->read(target, data);
                return std::bit_cast<uint32_t>(data);
            };
            check(read_label() == 0);
            journal.commit();
            check(read_label() == 1);
            engine->write(base, original);
        }
        {
            auto rebound = input;
            constexpr uint32_t uc = 0x940000;
            const std::array<uint32_t, 2> stale{0x243, UINT32_MAX};
            rebound.resources.push_back({uc, std::vector<uint8_t>(8)});
            std::memcpy(rebound.resources.back().bytes.data(), stale.data(), 8);
            // Complete the CX/SH/UC rebind, replacing the indirect index
            // type before the user bank. Preserve the physical scratch.
            const auto pos = first + 10;
            const std::vector<uint32_t> block{
                0xc0036300, sh, 0, 0x80000000, 6, 0xc0036400, uc, 0, 0x80000000, 1,
                0xc0017a00, 0x20000243, 0x400, 0xc0002f00, 2,
                0xc0017600, 0x8c, 17, 0xc0033500, 3, 0, 3, 0};
            auto& commands = rebound.commands;
            commands.words.insert(commands.words.begin()+pos, block.begin(), block.end());
            commands.address -= 4 * block.size();
            (void)scoped_feedback_offsets(rebound);
            check(plan_scoped_indexed(rebound).draws ==
                  std::vector<size_t>{first, pos+18, second+block.size()});
            auto malformed = [&](size_t index, uint32_t value) {
                auto bad = rebound;
                bad.commands.words[pos+index] = value;
                reject(bad);
                try { (void)scoped_feedback_offsets(bad); }
                catch (const gpu::Error&) { return; }
                throw std::logic_error("accepted malformed rebind");
            };
            malformed(11, 0x10000242);
            malformed(12, UINT32_MAX);
            malformed(13, 0xc0004600);
            malformed(14, 0);
            malformed(14, UINT32_MAX);
            malformed(16, 0x240);
            malformed(18, 0xc0031500);
            auto swapped = rebound;
            auto it = swapped.commands.words.begin()+pos+10;
            std::rotate(it, it+3, it+5);
            reject(swapped);
            auto missing = rebound;
            missing.resources.pop_back();
            reject(missing);
            commands.words.resize(pos+14);
            reject(rebound);
        }
        {
            std::vector<uint32_t> prefix{0xc0036300, 0x900000, 0, 0x80000000, 2};
            for (auto groups : {2u, 3u}) {
                prefix.insert(prefix.end(), {0xc00c7600, 0x240});
                prefix.resize(prefix.size() + 12, 0xc0031500);
                prefix.insert(prefix.end(), {0xc0031500, groups, 2, 1, 0x41});
            }
            prefix.insert(prefix.end(), {0xc000102c, 0x747374,
                0xc0004600, 0x407, 0xc0004600, 0x410,
                0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x380,
                0xc0017904, 0x342, 0xc2000000});
            auto paired = input;
            paired.commands.words.insert(paired.commands.words.begin(), prefix.begin(), prefix.end());
            paired.commands.address -= 4 * prefix.size(); // Preserve physical scratch labels.
            (void)scoped_feedback_offsets(paired);
            const auto checked = plan_scoped_indexed(paired);
            check(checked.dispatches == std::vector<size_t>{19, 38, grid + prefix.size()} && checked.buffer_continuations.empty() &&
                  checked.effects[0].offset == 45 && checked.effects[0].value == 0x407 &&
                  checked.effects[1].offset == 47 && checked.effects[1].value == 0x410 &&
                  checked.effects[2].offset == 49 && checked.effects[2].value == 0x380 &&
                  checked.sync.acquires == 5 && checked.draws.front() == prefix.size() + first);
            for (size_t pos : {0, 1, 6, 19, 20, 21, 22, 23, 24, 25, 38, 39, 40, 41, 42,
                               43, 45, 46, 47, 48, 49, 56, 57, 58, 59}) {
                auto bad = paired;
                bad.commands.words[pos] = 0;
                reject_marked(bad);
            }
            for (size_t end = 25; end < prefix.size(); ++end) {
                auto bad = paired;
                bad.commands.words.resize(end);
                reject_marked(bad);
            }
            // A single wider bank can finish with the same two-event flush.
            auto single = paired;
            auto& words = single.commands.words;
            words.erase(words.begin() + 5, words.begin() + 24);
            words[5] = 0xc00e7600;
            words.insert(words.begin() + 19, 2, 0);
            single.commands.address += 17 * 4;
            const auto wide = plan_scoped_indexed(single);
            check(wide.dispatches == std::vector<size_t>{21, grid + prefix.size() - 17} && wide.effects[2].offset == 32);
            // Repeated flushes must not drop an effect or authorize an
            // unrelated bank. Only a complete same-width update follows.
            auto repeated = single;
            auto& group = repeated.commands;
            const size_t end = prefix.size() - 17;
            group.words.insert(group.words.begin() + end, words.begin() + 5, words.begin() + end);
            group.words.insert(group.words.begin() + end, words.begin() + 26, words.begin() + end);
            group.address -= (group.words.size() - words.size()) * 4;
            const auto more = plan_scoped_indexed(repeated);
            check(more.dispatches.size() == 3 && more.dispatches[0] == 21 && more.dispatches[1] == 76 &&
                  more.effects[5].offset == 49 && more.effects[8].offset == 87 && more.sync.acquires == 7);
            auto bad = repeated;
            bad.commands.words[46] = 0x410; // missing partial flush
            reject_marked(bad);
            bad = repeated;
            bad.commands.words[61] = 0x241; // incomplete replacement
            reject_marked(bad);
            words.erase(words.begin(), words.begin() + 5);
            single.commands.address += 5 * 4;
            reject_marked(single);
        }
        {
            // Move only the final scratch unit and releases into a physical
            // child. User restores must survive reduction but not alter draws.
            auto joined=input;
            auto& words=joined.commands.words;
            constexpr uint32_t child=0x37000000;
            const auto at=second+5+8;
            std::vector<uint32_t> restore{0xc00c7600,0x240};
            restore.resize(14,29);
            restore.insert(restore.end(),{0xc0017600,12,31,0xc0017600,0x8c,37});
            words.insert(words.begin()+at,restore.begin(),restore.end());
            for (auto j : {14,20,28,31})
                words[at+restore.size()+j]=child+4*(restore.size()+1);
            words.insert(words.end()-8,{0xc0064900,0x528,0x60000000,label+8,0,0,0,0});
            std::vector<uint32_t> link{0xc00c3f00,1,0,0,0,0,0,0,child,0,uint32_t(words.size()-at),0,0,0};
            auto scan=[&]() {
                const auto chain=IndexedCommandChain::compiler_tail(joined.commands,link);
                return scoped_detail::scan_indexed(joined,false,nullptr,&chain);
            };
            const auto restored=scan();
            check(restored.draws==ordered.draws && restored.dispatches==ordered.dispatches &&
                  !restored.handle && restored.sync.waits==3 && restored.sync.releases==5);
            indexed_detail::Bank final;
            std::vector<IndexedPassBindings> passes;
            scoped_indexed_draws(joined,0,0,0,0,0,&final,restored.dispatches,nullptr,&passes);
            check(passes.size()==2 && passes.back().sh.at(12)==23 && final.at(12)==31 &&
                  final.at(0x8c)==37 && final.at(0x240)==29);
            auto bad=[&](uint32_t& field,uint32_t value) {
                auto old=field;
                field=value;
                bool caught=false;
                try { (void)scan(); } catch (const gpu::Error&) { caught=true; }
                field=old;
                check(caught);
            };
            bad(link[8],child+256);
            bad(link[10],link[10]-1);
            bad(link[11],1);
            bad(words[at+1],0x213);
            bad(words[at+15],8);
            bad(words[at+restore.size()+31],child);
        }
        for (auto at : {first+9, first+11, grid+1, second+6}) {
            auto invalid = input;
            invalid.commands.words[at] = 0;
            reject(invalid);
        }
        auto invalid = input;
        invalid.commands.words.resize(stream.size()-8);
        reject(invalid);
        invalid = input;
        invalid.commands.words.insert(invalid.commands.words.end(), {0xc0021018,4,1,0});
        reject(invalid);
        std::vector<IndexedPassBindings> bindings;
        check(scoped_indexed_draws(input,0,0,0,0,0,nullptr,ordered.dispatches,nullptr,&bindings).empty());
        check(bindings.size() == 2 && bindings[0].sh.at(12) == 17 && bindings[1].sh.at(12) == 23 &&
              bindings[0].cx.at(0x318) == (image+tile)>>8 && bindings[1].cx.at(0x318) == image>>8 &&
              bindings[0].index.first == 0 && bindings[1].index.first == 3);
        const auto states = capture_indexed_compute(input,ordered.dispatches,[&](auto pair) {
            check(pair[1] == 0x120);
            // Assemble a scalar float4 broadcast and 8x8 image store.
            auto move = [](uint32_t dst, uint32_t src) { return 0x7e000200u | (dst << 17) | src; };
            return std::array<uint32_t,scoped_extra_words>{
                0xd7460004,12|(131<<9)|(256<<18),0xf4280404,125u<<25,
                0xd7460005,13|(131<<9)|(257<<18),move(6,14),0xbf8cc07f,
                move(0,16),move(1,17),move(2,18),move(3,19),0xf0200f28,4,0xbf810000};
        });
        engine->write(input.commands.address, {reinterpret_cast<const uint8_t*>(stream.data()), stream.size()*4});
        tiled_store_test(*engine,mappings,input,descriptor,cx,image,states.at(0));
        ordered_indexed_test(*engine,mappings,input,descriptor,ordered,bindings,states.at(0));
        split_compute_test(input,descriptor,label,states.at(0));
        ScopedWriteSet journal(*engine,mappings,input,descriptor);
        std::vector<size_t> trace;
        std::optional<ScopedWriteSet::DenseProducer> producer;
        auto clear = [&](ScopedWriteSet& writes) {
            return writes.stage_dense_compute([&] { stage_scoped_compute(input,states.at(0),writes); });
        };
        auto tick = [] { return 0ull; };
        stage_indexed_passes(ordered,journal,tick,[&](size_t at) {
            trace.push_back(at);
            producer = clear(journal);
        },bindings,[&](const auto& pass, size_t ordinal) {
            check(ordinal == (pass.draw == first ? 0u : 1u));
            trace.push_back(pass.draw);
            if (pass.draw == second) {
                std::vector<uint8_t> data(tile);
                journal.read_ordered_image(image,data);
                for (size_t i = 0; i < tile; i += 4)
                    check(!data[i] && !data[i+1] && data[i+2] == 255 && data[i+3] == 255);
                auto drawn = data;
                drawn[0] = 17;
                drawn[tile-1] = 91;
                const auto count = journal.size(), bytes = journal.bytes();
                journal.replace_dense_image(producer.value(),image,data,drawn);
                check(journal.size() == count && journal.bytes() == bytes);
                journal.read_ordered_image(image,data);
                check(data == drawn);
                engine->read(image,data);
                check(std::ranges::all_of(data,[](auto v) { return !v; }));
            }
        });
        check(trace == std::vector<size_t>{first,grid,second} && snapshot() == expected);
        std::vector<uint8_t> latest(tile), live(tile), zero(tile);
        journal.read_ordered_image(image,latest);
        check(latest.front() == 17 && latest.back() == 91);
        journal.commit();
        engine->read(image,live);
        check(live == latest);
        engine->write(image,zero);
        engine->write(label,std::span(expected).subspan(label-base,8));
        engine->write(input.commands.address, {reinterpret_cast<const uint8_t*>(stream.data()), stream.size()*4});

        // Use the real clear dispatch for every producer. A failed
        // replacement must also prevent publication of the earlier clear.
        constexpr auto invalid_producer = "invalid_scoped_image_producer";
        enum class Fault { foreign, address, length, stale, captured, reused };
        for (auto mode : {Fault::foreign, Fault::address, Fault::length, Fault::stale, Fault::captured, Fault::reused}) {
            ScopedWriteSet denied(*engine,mappings,input,descriptor);
            const auto key = clear(denied);
            std::vector<uint8_t> prior(tile);
            denied.read_ordered_image(image,prior);
            if (mode == Fault::stale) prior.back() ^= 1;
            if (mode == Fault::captured) denied.capture_chain_surface(image,tile);
            if (mode == Fault::reused) denied.replace_dense_image(key,image,prior,latest);
            fails(mode == Fault::stale ? "stale_scoped_image_version" :
                  mode == Fault::captured ? "scoped_write_input_alias" : invalid_producer, [&] {
                denied.replace_dense_image(mode == Fault::foreign ? *producer : key, image + (mode == Fault::address ? tile : 0),
                                           prior, std::span(latest).first(mode == Fault::length ? tile-1 : tile));
            });
            fails("closed_scoped_write_set",[&] { denied.commit(); });
        }
        for (bool copy : {false,true}) {
            ScopedWriteSet denied(*engine,mappings,input,descriptor);
            fails(invalid_producer,[&] {
                (void)denied.stage_dense_compute([&] {
                    if (copy) denied.stage_standard_slice(image,block);
                    else denied.stage_wave_image(image,block);
                });
            });
        }
        {
            ScopedWriteSet alias(*engine,mappings,input,descriptor);
            const auto key = clear(alias);
            alias.read_ordered_image(image,live);
            alias.replace_dense_image(key,image,live,latest);
            fails("scoped_write_input_alias",[&] { alias.stage(image+tile-8,block.first(8)); });
        }
        {
            ScopedWriteSet stale(*engine,mappings,input,descriptor);
            const auto key = clear(stale);
            stale.read_ordered_image(image,live);
            engine->write(image,block);
            stale.replace_dense_image(key,image,live,latest);
            fails("stale_scoped_write_target",[&] { stale.commit(); });
            engine->read(image,live);
            check(std::ranges::equal(live,block));
            engine->write(image,zero);
        }
        {
            InterruptedCommit interrupted(*engine);
            ScopedWriteSet rollback(interrupted,mappings,input,descriptor);
            rollback.stage(label,block.first(8));
            const auto key = clear(rollback);
            rollback.stage(label+8,block.first(8));
            rollback.read_ordered_image(image,live);
            rollback.replace_dense_image(key,image,live,latest);
            fails("scoped_write_failed",[&] { rollback.commit(); });
            engine->read(image,live);
            check(interrupted.calls() == 6 && live == zero);
        }
        std::swap(bindings.front(), bindings.back());
        ScopedWriteSet mismatched(*engine,mappings,input,descriptor);
        fails("mismatched_indexed_pass", [&] {
            stage_indexed_passes(ordered,mismatched,tick,[](size_t) { check(false); },bindings,
                                 [](const auto&, size_t) { check(false); });
        });
        check(!mismatched.size());
        std::swap(bindings.front(), bindings.back());
        ScopedWriteSet refused(*engine,mappings,input,descriptor);
        try {
            stage_indexed_passes(ordered,refused,tick,[](size_t){ check(false); },bindings,
                [&](const auto& pass, size_t){ reject_unbound_indexed_pass(input,pass); });
            check(false);
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "unsupported_indexed_offscreen_draw" &&
                  e.offset == first && e.operation == stream[first] && !refused.size());
        }
    }
    // A consumer must see the latest complete version, even when neither
    // producer has reached guest memory. Offset 65536 begins tile two.
    {
        const auto dst = gpu::color_tiles(image + 2*tile, 256, 128, gpu::TiledPixelFormat::rg16_float);
        std::vector<uint8_t> source(dst.size), mask(dst.size), observed(dst.size);
        const std::array<uint8_t,4> off{};
        mask[tile] = 255;
        source[1] = 0x34;
        const auto latest = feedback_pixels(dst, source, mask, off, {0.5f,0.f}, 1u<<21);
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage(image, std::span(pixels).first(dst.size));
        journal.stage(image, latest);
        stage_scoped_feedback_copy(journal, {image, dst});
        journal.read_ordered_image(dst.address, observed);
        check(observed[1] == 0x34 && observed[tile+1] == 0x38 && observed[tile+5] == 0);
        auto pristine = [&] {
            for (auto address : {uint64_t(image), dst.address}) {
                engine->read(address, observed);
                check(std::ranges::all_of(observed, [](auto b) { return !b; }));
            }
        };
        pristine();
        ScopedWriteSet partial(*engine, mappings, capture, descriptor);
        partial.stage_dense_image(image, block);
        fails("partial_scoped_image_dependency", [&] { stage_scoped_feedback_copy(partial, {image, dst}); });
        pristine();
        ScopedWriteSet alias(*engine, mappings, capture, descriptor);
        alias.protect_draw_input(dst.address + tile, 4);
        alias.stage_dense_image(image, latest);
        fails("scoped_write_input_alias", [&] { stage_scoped_feedback_copy(alias, {image, dst}); });
        pristine();
    }
    // CMASK is both an input to blending and a journal output. A stale
    // byte must veto earlier labels, even if the final mask is uniform.
    {
        using Load = ScopedWriteSet::ColorLoad;
        constexpr size_t n = 4096;
        const std::vector<uint8_t> expanded(n,0xff), cleared(n);
        engine->write(image, expanded);
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage(label, block.first(8));
        check(journal.stage_color_mask(image,n,image+tile) == Load::preserve);
        engine->write(image+n-1, std::array<uint8_t,1>{0});
        fails("stale_scoped_write_target", [&] { journal.commit(); });
        ScopedWriteSet mixed(*engine, mappings, capture, descriptor);
        fails("unsupported_scoped_color_mask", [&] { (void)mixed.stage_color_mask(image,n,image+tile); });
        fails("closed_scoped_write_set", [&] { mixed.commit(); });
        const auto display = image + tile;
        for (bool reader : {true, false}) {
            ScopedWriteSet alias(*engine, mappings, capture, descriptor);
            if (reader) alias.protect_draw_input(display+4,4);
            else alias.stage(display+4,block.first(4));
            alias.capture_chain_surface(display,tile);
            fails(reader ? "scoped_write_input_alias" : "partial_scoped_write_overlap",
                  [&] { (void)alias.stage_color_mask(image,n,display); });
        }
        ScopedWriteSet unresolved(*engine, mappings, capture, descriptor);
        unresolved.capture_chain_surface(display,tile);
        check(unresolved.stage_color_mask(image,n,display) == Load::require_overwrite);
        fails("incomplete_scoped_attachment", [&] { unresolved.commit(); });

        ScopedWriteSet ordered(*engine, mappings, capture, descriptor);
        ordered.stage(image,cleared);
        check(ordered.stage_color_mask(image,n,image+tile) == Load::clear_zero);
        ordered.commit();
        std::vector<uint8_t> readback(n);
        engine->read(image,readback);
        check(readback == expanded);
        engine->write(image,cleared);
    }
    // Two adjacent draws, a timestamp, a draw, compute and a final draw.
    // A failed second run must leave no guest output and never retry.
    using Route = gpu::metal::OrderedRuns::Route;
    for (auto [route, reject_run] : {std::pair{Route::specialized, false},
                                    std::pair{Route::shared, true}, std::pair{Route::shared, false}}) {
        IndexedDispatchAudit audit;
        struct Layers final : gpu::metal::OrderedRuns {
            std::string& trace;
            bool reject;
            Layers(Route route, std::string& trace, bool reject)
                : OrderedRuns(route), trace(trace), reject(reject) {}
            void append(size_t n) override {
                trace += std::to_string(n);
                if (reject && n == 1) throw std::runtime_error("rejected_layer");
            }
            std::vector<uint8_t> finish() override {
                trace += 'F';
                return std::vector<uint8_t>(8, 0x27);
            }
        };
        ScopedIndexedPlan mixed{.handle=1, .dispatches={32}, .draws={1,7,24,40},
            .effects={{SyncStep::release,14,8,label,0,UINT64_MAX,true}}};
        std::string trace;
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        const auto surface = gpu::rgba_tiles(image,2,1);
        engine->write(image,block);
        auto stage = [&] {
            const auto result = stage_ordered_color(mixed, journal, surface,
                [&] { trace += 'T'; return uint64_t{11}; },
                [&](size_t at) { check(at == 32); trace += 'C'; },
                [&](auto original) {
                    check(std::ranges::equal(original,block));
                    trace += 'P';
                    return std::make_unique<Layers>(route, trace, reject_run);
                }, &audit);
            check(result == std::vector<uint8_t>(8,0x27));
        };
        if (route == Route::specialized) {
            fails("menu_probe_specialized_indexed", stage);
            check(trace == "P"); // No encode, journal commit or retry.
        } else if (reject_run) {
            fails("rejected_layer",stage);
            check(trace == "P2T1");
        } else {
            stage();
            check(trace == "P2T1C1F" && snapshot() == expected);
            journal.commit();
            engine->write(base,expected);
        }
        std::vector<uint8_t> actual(tile);
        engine->read(image,actual);
        check(audit.specialized_attempts == (route == Route::specialized));
        const bool rejected = reject_run || route == Route::specialized;
        check(actual.front() == (rejected ? 0xa5 : 0x27) && actual.back() == 0xa5);
        engine->write(image,std::vector<uint8_t>(tile));
    }
    // Forward a draw result to compute and then to both display draws.
    // The false conditional jump adds no work. Scratch stores and timestamps
    // must be interleaved with the callbacks, even without a display.
    for (bool display : {false, true}) {
        auto input = feedback;
        if (!display) input.commands.words.resize(plan_scoped_indexed(input).offscreen_dispatch + 5);
        check(scoped_queue_work(input, true) == ScopedQueueWork::indexed);
        const auto ordered = plan_scoped_indexed(input);
        engine->write(input.commands.address, {reinterpret_cast<const uint8_t*>(input.commands.words.data()),
                                               input.commands.words.size() * 4});
        ScopedWriteSet journal(*engine, mappings, input, descriptor);
        std::vector<size_t> executed;
        std::vector<uint8_t> data(tile);
        const auto sampled = gpu::color_tiles(image + tile, 128, 128, gpu::TiledPixelFormat::rg16_float);
        const std::array<uint8_t,4> on{128}, off{};
        std::vector<uint8_t> mask(tile);
        mask[0xf0fc] = 255; // Pixel (127,127) in the tiled image.
        auto clock = [&] {
            check(display && executed.size() == 2);
            return uint64_t{11};
        };
        auto execute = [&](size_t offset) {
            executed.push_back(offset);
            if (offset == ordered.offscreen_draw) {
                check(journal.size() == 0);
                const auto rows = feedback_pixels(sampled, data, on, mask, {0.5f,0.25f}, 1u<<21);
                check(rows[1] == 0x38 && rows[3] == 0 && rows.back() == 0x34);
                journal.stage_dense_image(image, rows);
            } else if (offset == ordered.offscreen_dispatch) {
                check(journal.size() == 3);
                stage_scoped_feedback_copy(journal, {image, sampled});
            } else {
                check(journal.size() == 7);
                journal.read_ordered_image(image + tile, data);
                check(data[1] == 0x38 && data[0xf0ff] == 0x34 && data.back() == 0);
                // The next Metal draw must see the private copy, not the
                // still-zero guest image, at both ends of the swizzled tile.
                auto next = feedback_pixels(sampled, data, off, on, {1.f,0.5f}, 1u<<21);
                check(next[1] == 0x38 && next[3] == 0x38 && next.back() == 0x3a);
            }
        };
        if (display) {
            stage_scoped_runs(ordered, journal, clock, execute, [&](auto offsets) {
                for (auto offset : offsets) execute(offset);
            });
        } else {
            auto unavailable = [](auto) -> std::unique_ptr<gpu::metal::OrderedRuns> {
                throw std::runtime_error("unexpected_display_renderer");
            };
            check(stage_ordered_color(ordered, journal, {}, clock, execute, unavailable).empty());
        }
        std::vector<size_t> wanted{ordered.offscreen_draw, ordered.offscreen_dispatch};
        wanted.insert(wanted.end(), ordered.draws.begin(), ordered.draws.end());
        check(executed == wanted && journal.size() == (display ? 9 : 4) && snapshot() == expected);
        engine->read(image + tile, data);
        check(std::ranges::all_of(data, [](auto b) { return !b; }));
        if (!display) {
            journal.commit();
            engine->read(image + tile, data);
            check(data[1] == 0x38 && data[0xf0ff] == 0x34 && data.back() == 0);
            engine->write(image, std::vector<uint8_t>(tile * 2));
        }
    }
    {
        auto malformed = plan;
        auto stage = [&] {
            ScopedWriteSet journal(*engine, mappings, capture, descriptor);
            stage_scoped_ordered(malformed, journal, [] { return uint64_t{10}; }, [](size_t) {});
        };
        malformed.draws.push_back(offsets.back());
        fails("invalid_scoped_operation_order", stage);
        malformed = plan;
        malformed.effects.back().kind = SyncStep::blank_flip;
        fails("unsupported_scoped_operation", stage);
    }
    // A GPU-only tile can participate in a mixed submission without ever
    // becoming visible to CPU services. Include the final padding byte.
    {
        constexpr uint64_t device=base+extent+2*tile;
        engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(device));
        check(!mappings.map(*engine,{.rdi=slot,.rsi=tile,.rdx=0x30,.rcx=0x10,.r8=extent+2*tile},all,all));
        std::vector<uint8_t> prior(tile,0x58), actual(tile);
        engine->write(device,prior);
        auto denied=[&] {
            check(engine->memory().read(device,actual)==cpu::CopyResult::protected_access);
            check(engine->memory().write(device,block)==cpu::CopyResult::protected_access);
        };
        denied();
        ScopedWriteSet stale(*engine,mappings,capture,descriptor);
        stale.stage(label,block.first(8));
        check(std::ranges::equal(stale.capture_chain_surface(device,tile),prior));
        stale.stage_owned_chain_surface(device,std::vector<uint8_t>(tile,0x37));
        engine->write(device+tile-1,std::array<uint8_t,1>{0x21});
        prior.back()=0x21;
        fails("stale_scoped_write_target",[&]{ stale.commit(); });
        engine->read(device,actual);
        check(actual==prior);
        InterruptedCommit interrupted(*engine,device);
        ScopedWriteSet mixed(interrupted,mappings,capture,descriptor);
        mixed.stage_chain_surface(device,block);
        mixed.stage(label,block.first(8));
        mixed.stage_chain_surface(image,block);
        fails("scoped_write_failed",[&]{ mixed.commit(); });
        engine->read(device,actual);
        check(interrupted.calls()==6 && actual==prior);
        engine->read(image,actual);
        check(std::ranges::all_of(actual,[](auto x){ return x==0; }));
        ScopedWriteSet journal(*engine,mappings,capture,descriptor);
        journal.read_wave_range(device,actual,true);
        check(actual==prior);
        journal.stage_strided_fill(device,tile/256,256,block.first(4));
        journal.commit();
        engine->read(device,actual);
        for (size_t i=0;i<tile;++i) check(actual[i]==(i%256<4 ? block[0] : prior[i]));
        denied();
        ScopedWriteSet alias(*engine,mappings,capture,descriptor);
        alias.read_wave_range(device,actual,false);
        fails("scoped_write_input_alias",[&]{ alias.stage(device,block.first(4)); });
        ScopedWriteSet revoked(*engine,mappings,capture,descriptor);
        revoked.stage_chain_surface(device,block);
        engine->protect_data(device,tile,4);
        fails("invalid_scoped_write_target",[&]{ revoked.commit(); });
        engine->protect_gpu_only(device,tile);
        denied();
    }
    // A verified zero base may avoid materializing the first triangle.
    // A full transparent overwrite cancels it, a partial clear must not.
    for (unsigned mode = 0; mode < 5; ++mode) {
        InterruptedCommit observed(*engine);
        ScopedWriteSet journal(observed,mappings,capture,descriptor);
        ScopedChainState state;
        auto& target = state.images[image];
        target.surface = gpu::rgba_tiles(image,129,3);
        const auto n = target.surface.size;
        check(n == 2*tile);
        const std::array<uint8_t,1> changed{0x5a};
        if (mode == 4) engine->write(image+n-1,changed); // nonzero padding on capture
        target.original = journal.capture_chain_surface(image,n,&target.zero_base);
        check(target.zero_base == (mode != 4));
        ScopedChainTriangle tri{{{{-1,1,0,1},{-1,-3,0,1},{3,1,0,1}}},0xff000000};
        target.triangle(tri);
        check(target.deferred.has_value() == (mode != 4));
        auto guest = [](uint64_t,size_t) -> std::span<const uint8_t> {
            throw std::logic_error("unexpected_texture_read");
        };
        if (mode == 1) {
            const auto src = state.read(image+n,image,n,guest);
            check(src[3] == 255 && !target.deferred && !src.back());
        }
        std::array<scoped_detail::ScopedEffectVertex,3> corners{};
        for (unsigned i=0; i<3; ++i) {
            const float u=i==2, v=i!=0;
            corners[i]={{2*u-1,1-2*v,mode==2 ? v*2 : 0,1},{0,0,0,0},{u,v}};
        }
        std::map<uint32_t,uint32_t> regs{{0x205,0x100024a},{0x204,0x80000},{0x1e0,0x20010001}};
        scoped_detail::raster_effect_to(corners,{},regs,guest,target.surface,
            [&](bool clear) { return target.writable(clear); });
        const auto view = state.read(image+n,image,n,guest);
        check(!view[3] && view[gpu::guest_surface_offset(target.surface,128,2)+3] == (mode==2 ? 255 : 0));
        check(view.back() == (mode==4 ? 0x5a : 0));
        const std::vector<uint8_t> result(view.begin(),view.end());
        if (mode == 3) journal.stage(label,block.first(8));
        state.stage(journal);
        if (mode == 3) {
            engine->write(image+n-1,changed);
            fails("stale_scoped_write_target",[&] { journal.commit(); });
            check(!observed.calls());
        } else {
            check(journal.size()==1 && journal.bytes()==n);
            journal.commit();
            std::vector<uint8_t> actual(n);
            engine->read(image,actual);
            check(actual==result && observed.calls()==(mode==0 ? 0u : 1u));
        }
        engine->write(image,std::vector<uint8_t>(n));
    }
    {
        InterruptedCommit observed(*engine);
        ScopedWriteSet journal(observed,mappings,capture,descriptor);
        bool zero{};
        journal.capture_chain_surface(image,tile,&zero);
        check(zero);
        journal.stage_unchanged_zero(image);
        fails("scoped_write_input_alias",[&] { journal.stage(image+4,block.first(4)); });
    }
    {
        // A skipped write must not be rolled back. A real publication
        // from a compressed zero base must restore every byte on failure.
        InterruptedCommit observed(*engine);
        ScopedWriteSet journal(observed,mappings,capture,descriptor);
        bool zero{};
        journal.capture_chain_surface(image,tile,&zero);
        check(zero);
        journal.stage_unchanged_zero(image);
        journal.stage(label,block.first(8));
        journal.stage(label+8,block.first(8));
        journal.capture_chain_surface(image+tile,tile,&zero);
        check(zero);
        journal.stage_owned_chain_surface(image+tile,std::vector<uint8_t>(tile,0xfe));
        fails("scoped_write_failed",[&] { journal.commit(); });
        std::vector<uint8_t> restored(2*tile);
        engine->read(image,restored);
        check(observed.calls()==6 && std::ranges::all_of(restored,[](auto b){return !b;}));
    }
    // A sampled transparent image may skip a premultiplied blend only
    // while it still borrows this journal's immutable, verified zero span.
    for (bool stale : {false,true}) {
        InterruptedCommit observed(*engine);
        ScopedWriteSet journal(observed,mappings,capture,descriptor);
        ScopedChainState state;
        const auto dest = image + tile;
        for (auto at : {image,dest}) {
            auto& entry = state.images[at];
            entry.surface = gpu::rgba_tiles(at,4,4);
            entry.original = journal.capture_chain_surface(at,tile,&entry.zero_base);
            check(entry.zero_base);
        }
        auto& src = state.images[image];
        auto& dst = state.images[dest];
        check(journal.is_zero_capture(image,src.original) &&
              !journal.is_zero_capture(image,src.original.first(tile-1)) &&
              !journal.is_zero_capture(dest+tile,src.original) &&
              !journal.is_zero_capture(image,std::vector<uint8_t>(tile)));
        ScopedChainTriangle tri{{{{-1,1,0,1},{-1,-3,0,1},{3,1,0,1}}},0xff0000ff};
        dst.triangle(tri);
        std::array<scoped_detail::ScopedEffectVertex,3> corners{};
        for (unsigned i=0; i<3; ++i) {
            const float u=i==2, v=i!=0;
            corners[i]={{2*u-1,1-2*v,0,1},{1,1,1,1},{u,v}};
        }
        std::map<uint32_t,uint32_t> regs{{0x205,0x100024a},{0x204,0x80000},{0x1e0,0x65010501}};
        scoped_detail::EffectPixel pixel;
        pixel.textured=true;
        pixel.image={uint32_t(image>>8),0xc3800000,3<<14,0x91b00fac,0,0x700000,0,0};
        unsigned reads{}, writes{};
        auto draw = [&] {
            auto sample = [&](uint64_t at,size_t n) {
                ++reads;
                return state.read(dest,at,n,[](uint64_t,size_t) -> std::span<const uint8_t> {
                    throw std::logic_error("unexpected_guest_read");
                });
            };
            scoped_detail::raster_effect_to(corners,pixel,regs,sample,dst.surface,
                [&](bool clear) { ++writes; return dst.writable(clear); }, &journal);
        };
        pixel.factor[0]=2;
        fails("unsupported_scoped_effect_raster",draw);
        pixel.factor[0]=1;
        draw();
        check(reads==2 && !writes && dst.deferred && dst.pixels.empty());
        if (!stale) {
            // Without blending even a proven transparent texture must
            // replace the earlier opaque destination.
            regs[0x1e0]=0x20010001;
            draw();
            check(writes==1 && !dst.deferred && dst.pixels[0]==0 && dst.pixels[3]==0);
            // A later opaque draw replaces the initial zero texture.
            regs[0x1e0]=0x65010501;
            tri.rgba=0xff00ff00;
            src.triangle(tri);
            draw();
            check(writes==2 && dst.pixels[1]==255 && dst.pixels[3]==255);
        }
        state.stage(journal);
        if (stale) {
            engine->write(image+tile-1,std::array<uint8_t,1>{1});
            fails("stale_scoped_write_target",[&] { journal.commit(); });
            check(!observed.calls());
            engine->write(image+tile-1,std::array<uint8_t,1>{});
        } else {
            journal.commit();
            engine->write(image,std::vector<uint8_t>(2*tile));
        }
    }
    // Chained draws share a budget across all distinct tiled attachments.
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_chain_surface(image, block);
        std::vector<uint8_t> full(64u<<20);
        fails("invalid_scoped_attachment", [&] { journal.stage_chain_surface(image+tile, full); });
        ScopedWriteSet mixed(*engine, mappings, capture, descriptor);
        mixed.stage_chain_surface(image, block);
        fails("invalid_scoped_attachment", [&] {
            mixed.stage_owned_chain_surface(image+tile, std::move(full));
        });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_chain_surface(image, block);
        fails("scoped_write_input_alias", [&] { journal.stage_chain_surface(image, block); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.protect_draw_input(image+tile-4,8);
        fails("scoped_write_input_alias", [&] { journal.stage_chain_surface(image+tile, block); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_chain_surface(image, block);
        fails("scoped_draw_read_after_write", [&] { journal.protect_draw_input(image+tile-4,8); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.capture_chain_surface(image, tile);
        fails("incomplete_scoped_attachment", [&] { journal.commit(); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.capture_chain_surface(image, tile);
        fails("invalid_scoped_attachment", [&] {
            journal.stage_owned_chain_surface(image,std::vector<uint8_t>(2*tile));
        });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.capture_chain_surface(image, tile);
        journal.protect_draw_input(image+tile-4,8);
        fails("scoped_write_input_alias", [&] {
            journal.stage_owned_chain_surface(image,std::vector<uint8_t>(tile));
        });
    }
    {
        // A mutation between capture and staging must not become the new
        // baseline, even if only the last padding byte changed.
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage(label,block.first(8));
        auto before=journal.capture_chain_surface(image,tile);
        engine->write(image+tile-1,std::array<uint8_t,1>{0xa5});
        check(before.back()==0);
        journal.stage_owned_chain_surface(image,std::vector<uint8_t>(tile,0x37));
        fails("stale_scoped_write_target", [&] { journal.commit(); });
        std::vector<uint8_t> observed(tile);
        engine->read(image,observed);
        check(observed.front()==0 && observed.back()==0xa5);
        engine->write(image+tile-1,std::array<uint8_t,1>{0});
    }
    for (unsigned owned : {0u,1u,2u,3u}) {
        InterruptedCommit interrupted(*engine);
        ScopedWriteSet journal(interrupted, mappings, capture, descriptor);
        std::vector<uint8_t> before(2*tile), after(before.size());
        engine->read(image, before);
        journal.stage(label, block.first(8));
        for (unsigned i=1; i<=2; ++i) {
            const auto target=image+(i-1)*tile;
            if (owned==3) journal.capture_chain_surface(target,tile);
            if (owned==i || owned==3) journal.stage_owned_chain_surface(target,std::vector<uint8_t>(tile,0x37));
            else journal.stage_chain_surface(target,block);
        }
        check(journal.size()==3 && journal.bytes()==2*tile+8);
        fails("scoped_write_failed", [&] { journal.commit(); });
        engine->read(image, after);
        check(interrupted.calls()==6 && before==after);
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_owned_chain_surface(image,std::vector<uint8_t>(tile,1));
        fails("scoped_write_input_alias", [&] { journal.stage(image+tile-8,block.first(8)); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.protect_draw_input(image+tile-4,8);
        fails("scoped_write_input_alias", [&] {
            journal.stage_owned_chain_surface(image+tile,std::vector<uint8_t>(tile,1));
        });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage(label,block.first(8));
        journal.stage_owned_chain_surface(image,std::vector<uint8_t>(extent,0xa7));
        journal.stage_chain_surface(image+extent,block);
        // A changed byte in the last tile must veto even the first store.
        engine->write(image+extent-1,std::array<uint8_t,1>{0xb1});
        fails("stale_scoped_write_target", [&] { journal.commit(); });
        std::vector<uint8_t> observed(extent+tile);
        engine->read(image,observed);
        check(observed[extent-1]==0xb1);
        observed[extent-1]=0;
        check(std::ranges::all_of(observed,[](auto x) { return !x; }));
        engine->write(image+extent-1,std::array<uint8_t,1>{0});
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        // The caller discards its source before commit, then stages more
        // data. Owned and borrowed inputs retain independent byte ranges.
        ScopedChainState state;
        auto& source=state.images[image].pixels;
        source.assign(extent,0x17);
        state.bytes=extent;
        auto guest=[](uint64_t,size_t) -> std::span<const uint8_t> {
            throw std::logic_error("forwarded pixels unexpectedly read from guest");
        };
        const auto borrowed=state.read(image+extent,image+16,128,guest);
        check(borrowed.data()==source.data()+16 && borrowed.size()==128);
        state.stage(journal);
        check(state.images.empty() && !state.bytes);
        journal.stage_chain_surface(image+extent,block);
        check(journal.size()==2 && journal.bytes()==extent+tile);
        journal.commit();
        std::vector<uint8_t> observed(extent+tile);
        engine->read(image,observed);
        check(std::ranges::all_of(std::span(observed).first(extent),[](auto x) { return x==0x17; }));
        check(std::ranges::equal(std::span(observed).last(tile),block));
        engine->write(image,std::vector<uint8_t>(observed.size()));
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_chain_surface(image, block);
        journal.stage_chain_surface(image+tile, std::span(pixels).subspan(tile));
        journal.commit();
        std::vector<uint8_t> after(pixels.size());
        engine->read(image,after);
        check(after==pixels);
        engine->write(image,std::vector<uint8_t>(after.size()));
    }
    // The extra allowance is available to only one display attachment.
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        fails("scoped_write_budget", [&] { journal.stage(image, pixels); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_attachment(image, block);
        fails("scoped_write_budget", [&] { journal.stage(image + tile, pixels); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_attachment(image, block);
        fails("invalid_scoped_attachment", [&] { journal.stage_attachment(image + tile, block); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        fails("scoped_write_command_alias", [&] { journal.stage_attachment(base, block); });
    }
    {
        auto aliased = capture;
        aliased.resources.push_back({image + tile - 8, std::vector<uint8_t>(8)});
        ScopedWriteSet journal(*engine, mappings, aliased, descriptor);
        fails("scoped_write_input_alias", [&] { journal.stage_attachment(image, block); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        journal.stage_attachment(image, block);
        fails("partial_scoped_write_overlap", [&] { journal.stage(image + 8, block.first(8)); });
    }
    {
        ScopedWriteSet journal(*engine, mappings, capture, descriptor);
        stage_scoped_ordered(plan, journal, [] { return uint64_t{10}; }, [](size_t) {});
        journal.stage_attachment(image, block);
        std::vector<uint8_t> prior(tile);
        engine->read(image, prior);
        prior.back() ^= 1;
        engine->write(image + tile - 1, std::span(prior).last(1));
        fails("stale_scoped_write_target", [&] { journal.commit(); });
        std::vector<uint8_t> after(tile);
        engine->read(image, after);
        check(after == prior);
    }
    ScopedWriteSet writes(*engine, mappings, capture, descriptor);
    unsigned samples = 0;
    stage_scoped_ordered(plan, writes, [&] { return uint64_t{55} + samples++; }, [](size_t) {});
    check(writes.size() == 5 && samples == 1 && snapshot() == expected);
    writes.stage_attachment(image, pixels);
    writes.commit();
    std::vector<uint8_t> actual(extent);
    engine->read(image, actual);
    check(actual == pixels);
    const std::array<uint64_t, 3> values{55, 2ull << 32 | 31, 42};
    std::memcpy(expected.data() + (label - base), values.data(), sizeof(values));
    expected[scratch - base] = 1;
    check(snapshot() == expected && !engine->began_execution());
    for (bool mixed : {false,true}) {
        // Command-only live input. Distinct UC lists put the last index
        // type and the jump predicate outside the diagnostic projection.
        constexpr uint32_t lists = base + 0x200000, indices = lists + 0x2000;
        constexpr uint32_t guard = lists + 0x3000, child = guard + 16;
        constexpr uint32_t count = 482, last = lists + 8*(count-1);
        auto root = capture;
        root.resources.clear();
        root.commands.address = base + 0x100000;
        auto& v = root.commands.words;
        v.clear();
        if (!mixed) v.insert(v.end(), {0xc0021018,4,1,0});
        v.insert(v.end(), {0xc0002f00,2, 0xc0012600,indices,0, 0xc0001300,12});
        size_t first_missing = SIZE_MAX, wait = 0;
        for (uint32_t j = 0; j < count; ++j) {
            if (j == gpu::max_submission_resources) first_missing = v.size()+3;
            engine->write(lists+8*j, std::bit_cast<std::array<uint8_t,8>>(std::array{0x243u,0x400u}));
            v.insert(v.end(), {0xc0017600,0x8c,j, 0xc0036400,lists+8*j,0,0x80000000,1,
                               0xc0033500,6,0,6,0});
        }
        if (mixed) {
            v.insert(v.end(), {0xc0039f00,indices+64,0,0x80000000,1,
                0xc0064900,0x528,0x60000000,label,0,0,0,0});
            wait = v.size();
            v.insert(v.end(), {0xc0021018,4,1,0, 0xc0064900,0x528,0x60000000,label+8,0,0,0,0,
                0xc0004600,0x407, 0xc0004600,0x410, 0xc0004600,0x2e, 0xc0004600,0x2c});
            const auto start = v.size();
            v.insert(v.end(), w.begin()+nop, w.begin()+nop+47);
            for (auto j : {14,20,28,31}) v[start+j] = root.commands.address + 4*(start+1);
        }
        const auto suffix = v.size();
        for (uint32_t first : {0u,6u})
            v.insert(v.end(), {0xc0017a00,0x20000243,0x401, 0xc0033500,6,first,6,0});
        const auto jump = v.size();
        v.insert(v.end(), w.begin()+call, w.end());
        v[jump+2] = guard;
        v[jump+5] = child;
        services::ScopedShader shaders;
        services::ScopedVm vm;
        auto observe = [&] {
            engine->write(root.commands.address,{reinterpret_cast<const uint8_t*>(v.data()),v.size()*4});
            return IndexedLiveInventory::capture(*engine,mappings,shaders,root,descriptor,vm,false);
        };
        if (mixed) {
            auto single = root;
            auto& commands = single.commands;
            auto& words = commands.words;
            words.resize(7+13); // Initial index state, one user bank, UC and draw.
            words.insert(words.end(), {0xc001102c, 0x64636261, 0, 0xc0004600, 0x407});
            const auto start = words.size()+4;
            ordered_fixture::barrier(commands);
            words.insert(words.end(), {0xc0017904, 0x342, 0xc2000000,
                                       0xc0064900, 0x528, 0x40000000, label, 0, 1, 0, 0});
            auto capture_label = [&] {
                engine->write(commands.address, {reinterpret_cast<const uint8_t*>(words.data()), words.size()*4});
                return IndexedLiveInventory::capture(*engine, mappings, shaders, single, descriptor, vm, true);
            };
            const auto verified = capture_label();
            verified.validate(*engine);
            check(plan_scoped_indexed(verified).sync.waits == 1);
            words[start+29] ^= 4; // Unproved wait must take the normal alias check.
            try {
                (void)capture_label();
                throw std::logic_error("accepted unproved command alias");
            } catch (const gpu::Error& e) {
                check(std::string_view(e.reason) == "missing_indexed_dependency" && e.offset == start+10);
            }
        }
        engine->write(guard,std::array<uint8_t,32>{});
        const auto inventory = observe();
        inventory.validate(*engine);
        const auto& projection = inventory.diagnostic();
        const auto encoded = gpu::encode_submission(projection);
        check(projection.resources.size() == gpu::max_submission_resources &&
              gpu::find_resource_range(last,8,inventory.memory()).size() == 8 &&
              std::ranges::none_of(projection.resources,[&](const auto& r) { return r.address >= last; }));
        diagnostic(projection,false,first_missing,"missing_range","resource");
        const auto ordered = plan_scoped_indexed(inventory);
        check(ordered.pre_wait_count == (mixed ? count : 0) && ordered.draws.size() == count+2 &&
              ordered.render_wait == wait && ordered.sync.waits == unsigned(mixed) &&
              ordered.draws[count] == suffix+3 &&
              ordered.draws.back() == suffix+11 && ordered.sync.interrupt &&
              gpu::encode_submission(projection) == encoded);
        if (mixed) {
            const std::array<uint64_t,2> packet{root.commands.address,v.size()};
            engine->write(descriptor,std::bit_cast<std::array<uint8_t,16>>(packet));
            engine->write(label,std::array<uint8_t,40>{});
            expected = snapshot();
            const auto scratch_word = root.commands.address + 4*(wait+21);
            auto scratch_value = [&] {
                std::array<uint8_t,4> bytes;
                engine->read(scratch_word,bytes);
                return std::bit_cast<uint32_t>(bytes);
            };
            auto stage = [&](ScopedWriteSet& journal, bool fail) {
                unsigned ticks = 0;
                stage_scoped_runs(ordered,journal,
                    [&] {
                        check(journal.size() == 1+ticks);
                        return uint64_t{100} + ticks++;
                    },
                    [](size_t) { check(false); },
                    [&](auto run) {
                        check(!ticks && !journal.size() && run.size() == count &&
                              std::ranges::equal(run,std::span(ordered.draws).first(count)));
                        journal.stage(label+24,std::array<uint8_t,8>{7});
                    },
                    [&](auto run) {
                        // The two timestamps, scratch clear and scratch release
                        // are already staged. The final releases are still pending.
                        check(ticks == 2 && journal.size() == 5 && !scratch_value() &&
                              std::ranges::equal(run,std::span(ordered.draws).last(2)));
                        journal.stage(label+32,std::array<uint8_t,8>{9});
                        if (fail) throw std::runtime_error("late_display_failure");
                    });
                check(journal.size() == 8 && snapshot() == expected && !scratch_value());
            };
            ScopedWriteSet aborted(*engine,mappings,inventory,descriptor,&vm,{});
            fails("late_display_failure",[&] { stage(aborted,true); });
            fails("closed_scoped_write_set",[&] { aborted.commit(); });
            check(!scratch_value());
            // A release cannot overwrite an input omitted from PS5S.
            auto alias = ordered;
            alias.effects.back().address = last;
            ScopedWriteSet denied(*engine,mappings,inventory,descriptor,&vm,{});
            fails("scoped_write_input_alias",[&] {
                stage_scoped_runs(alias,denied,[] { return 1ull; },[](size_t) { check(false); },
                                  [](auto) {},[](auto) {});
            });
            fails("closed_scoped_write_set",[&] { denied.commit(); });
            check(!scratch_value());
            // Partial failure on the final interrupt label restores both
            // attachment outputs, the clock stores and the command scratch.
            InterruptedCommit interrupted(*engine,0,8);
            ScopedWriteSet rollback(interrupted,mappings,inventory,descriptor,&vm,{});
            stage(rollback,false);
            fails("scoped_write_failed",[&] { rollback.commit(); });
            check(interrupted.failed_address() == label+16 && !scratch_value());
            ScopedWriteSet publish(*engine,mappings,inventory,descriptor,&vm,{});
            stage(publish,false);
            publish.commit();
            const std::array<uint64_t,5> result{100,2ull << 32 | 31,42,7,9};
            std::memcpy(expected.data() + (label-base),result.data(),sizeof(result));
            check(snapshot() == expected && scratch_value() == 1 && !engine->began_execution());
        }
        auto refused = [&](size_t offset) {
            const auto changed = observe();
            try { (void)plan_scoped_indexed(changed); }
            catch (const gpu::Error& e) {
                check(e.offset == offset && e.operation == v[offset]);
                return;
            }
            check(false);
        };
        engine->write(last,std::bit_cast<std::array<uint8_t,8>>(std::array{0x243u,0x440u}));
        refused(ordered.draws[count-1]);
        engine->write(last,inventory.table(last,1));
        engine->write(guard,std::array<uint8_t,8>{1});
        refused(jump);
        engine->write(guard,std::array<uint8_t,8>{});
        v[jump+5] = guard; // a larger zero allocation cannot prove an exact predicate
        refused(jump);
    }
    return 0;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << " " << e.offset << '\n';
    return 1;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable" ||
        std::string_view(e.what()) == "indexed_metal_unavailable" ||
        std::string_view(e.what()) == "feedback_uma_unavailable") return 77;
    throw;
}
