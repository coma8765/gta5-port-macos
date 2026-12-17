#pragma once
#include "agc_cycle_sync.hpp"
#include "runtime/agc_post_surface_sampler.hpp"
#include "runtime/agc_post_sampler_copy.hpp"

inline void test_post_surface_sampler(ps5::cpu::Engine& engine,
        const ps5::runtime::PostPixelSurfaceSync::Completion& completed,
        const ps5::runtime::RegisterList& active, const ps5::runtime::PublishedList& saved,
        auto put, auto word) {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, stack = 0xb0000, frame = stack + 0x1008;
    engine.map(stack, 16384, 6);
    const auto current = completed.allocation;
    const auto dcb = current.descriptor;
    PostPixelSurfaceSyncSite site{};
    live_profile::SyncSites profile(bias, dcb, [](auto, auto trap, auto) { return trap; });
    profile.append(site.calls, frame - 0x40, frame + 0x78, 0x300, 0x340, true);
    for (auto& call : site.calls) call.sync_profile = 0;
    const auto& first = site.calls[0];
    const auto& second = site.calls[1];
    const auto& caller = *first.callers;
    const uint64_t return_slot = frame + 0xe0, verified_return = bias + 0x380;
    put(caller.rbp, caller.parent);
    put(caller.rbp + 8, caller.resume);
    put(caller.parent + 8, caller.parent_resume);
    put(return_slot, verified_return);
    const auto outer = [&](uint64_t anchor) { return anchor == caller.rbp && word(return_slot) == verified_return; };
    const cpu::Registers first_args{.rsp = first.rsp, .rdi = dcb, .rsi = 16, .rbp = caller.rbp};
    auto second_args = first_args;
    second_args.rsi = 46;
    constexpr auto packet_bytes = sizeof(addressless_event_packet(16));
    constexpr auto total_bytes = 2 * packet_bytes + sizeof(scratch_words) + 64;
    std::array<uint8_t, total_bytes> original{};
    engine.read(current.end, original);
    const auto observation = [&] {
        std::array<uint8_t, 2 * total_bytes> packets{};
        engine.read(completed.start, packets);
        return std::pair{word(dcb + 16), packets};
    };
    const auto begin = [&](std::optional<PostPixelSurfaceSync::Completion> pending, CommandAllocation allocation,
                           const RegisterList& list, bool verified, std::stop_token cancel = {}) {
        const auto before = observation();
        PostSurfaceSamplerSync sampler;
        auto allowed = sampler.begin(engine, pending, site, allocation, list, saved, cancel, verified);
        if (pending || observation() != before || sampler.pending() != allowed)
            throw std::runtime_error("sampler handoff mutated the queue or retained its one-use input");
        return sampler;
    };
    auto stale = current;
    ++stale.generation;
    auto foreign = active;
    ++foreign.count;
    std::stop_source stop;
    stop.request_stop();
    if (begin(completed, current, active, false).pending() || begin(completed, stale, active, true).pending() ||
        begin(completed, current, foreign, true).pending() ||
        begin(completed, current, active, true, stop.get_token()).pending())
        throw std::runtime_error("sampler accepted invalid predecessor evidence");
    auto insufficient = completed;
    insufficient.allocation.tail = current.end + total_bytes - 4;
    put(dcb + 24, insufficient.allocation.tail);
    if (begin(insufficient, insufficient.allocation, active, true).pending())
        throw std::runtime_error("sampler accepted insufficient capacity");
    put(dcb + 24, current.tail);
    put(dcb + 16, current.end + 8);
    if (begin(completed, current, active, true).pending())
        throw std::runtime_error("sampler accepted a changed handoff cursor");
    put(dcb + 16, current.end);

    const auto authorize = [&](PostSurfaceSamplerSync& sampler, PlatformCall call, const cpu::Registers& args,
                               const char*& reason, auto match, std::stop_token cancel = {}) {
        sampler.authorize(engine, site, call, args, true, current, active, saved, cancel, reason, word, match);
    };
    const auto reject = [&](PostSurfaceSamplerSync sampler, const PlatformCall& call,
                            const cpu::Registers& args, std::string_view expected, auto match,
                            std::stop_token cancel = {}) {
        const auto before = observation();
        const char* reason{};
        try {
            authorize(sampler, call, args, reason, match, cancel);
        } catch (const std::runtime_error& error) {
            const auto actual = reason ? std::string_view(reason) : std::string_view(error.what());
            if (actual == expected && !sampler.pending() && observation() == before && saved.retained(engine)) return;
            throw;
        }
        throw std::runtime_error("sampler accepted an invalid event");
    };
    auto sampler = begin(completed, current, active, true);
    if (sampler.select(site, first.trap_pc, first.return_pc, first.rsp) != &first ||
        sampler.select(site, second.trap_pc, second.return_pc, second.rsp))
        throw std::runtime_error("sampler selected the wrong first callback");
    reject(sampler, second, second_args, "post_surface_sampler_order", outer);
    reject(sampler, first, first_args, "post_surface_sampler_unavailable", outer, stop.get_token());
    reject(sampler, first, first_args, "unreadable_generated_edge", [](uint64_t) -> bool {
        throw std::runtime_error("unreadable_generated_edge");
    });
    put(return_slot, verified_return + 12);
    reject(sampler, first, first_args, "post_pixel_sync_update_caller", outer);
    put(return_slot, verified_return);

    const char* reason{};
    auto cancelled_return = sampler;
    authorize(cancelled_return, first, first_args, reason, outer);
    if (agc_event_write(engine, first_args) != current.end)
        throw std::runtime_error("sampler cancellation fixture failed to append its event");
    bool returned_cancelled{};
    try {
        cancelled_return.returned(engine, site, first.service, stop.get_token());
    } catch (const std::runtime_error& error) {
        returned_cancelled = std::string_view(error.what()) == "cancelled";
    }
    if (!returned_cancelled || cancelled_return.pending() || word(dcb + 16) != current.end + packet_bytes)
        throw std::runtime_error("sampler cancellation advanced the sequence or lost the committed event");
    put(current.end, original);
    put(dcb + 16, current.end);

    const auto event = [&](const PlatformCall& call, const cpu::Registers& args, uint64_t at) {
        authorize(sampler, call, args, reason, outer);
        if (agc_event_write(engine, args) != at ||
            word(at) != std::bit_cast<uint64_t>(addressless_event_packet(uint32_t(args.rsi))) ||
            word(dcb + 16) != at + packet_bytes || sampler.returned(engine, site, call.service) || reason)
            throw std::runtime_error("sampler event changed the observable ABI");
    };
    event(first, first_args, current.end);
    reject(sampler, first, first_args, "post_surface_sampler_order", outer);
    const auto old_packet = word(completed.start);
    put(completed.start, old_packet ^ 1);
    reject(sampler, second, second_args, "post_surface_sampler_predecessor", outer);
    put(completed.start, old_packet);
    const auto new_packet = word(current.end);
    put(current.end, new_packet ^ 1);
    reject(sampler, second, second_args, "post_pixel_sync_prefix", outer);
    put(current.end, new_packet);
    event(second, second_args, current.end + packet_bytes);

    CycleFlushFixture flush;
    SurfaceSyncCursor written;
    SyncBuilder builder;
    std::optional<PostPixelSurfaceSync::Completion> done;
    for (size_t i = 2; i < site.calls.size(); ++i) {
        const auto& call = site.calls[i];
        if (!builder.accepts(call) || sampler.select(site, call.trap_pc, call.return_pc, call.rsp) != &call)
            throw std::runtime_error("sampler lost its ordered scratch/acquire callback");
        flush.invoke(engine, call, current.base, dcb, written, put, word, [&](const auto& args) {
            if (call.service == Service::acquire) {
                const auto at = current.end + 2 * packet_bytes + (call.source ? 0 : sizeof(scratch_words));
                const auto packet = word(at);
                put(at, packet ^ 1);
                reject(sampler, call, args, "post_pixel_sync_retained_commands", outer);
                put(at, packet);
            }
            authorize(sampler, call, args, reason, outer);
        });
        builder.returned(call);
        done = sampler.returned(engine, site, call.service);
        if (bool(done) != (i + 1 == site.calls.size()))
            throw std::runtime_error("sampler completed at the wrong service");
    }
    if (sampler.pending() || !done || done->allocation.end != current.end + total_bytes ||
        done->matches(engine, done->allocation, active, saved) != true ||
        completed.matches_retained(engine, current, active, saved) != true)
        throw std::runtime_error("sampler failed to retain its predecessor and final packets");

    MainCall main{};
    constexpr uint64_t copy_sp = frame + 0x440, copy_return = bias + 0x900, copy_trap = 0x900;
    main.update_calls.push_back({Service::uc_copy, copy_trap, copy_return, copy_sp - 0x20, 1});
    main.uc_template = frame + 0x680;
    put(copy_sp, copy_return);
    const UcPair layout{0x242, 0x20};
    put(main.uc_template, layout);
    const auto old_state = uint32_t(word(dcb + 0x41c));
    put(dcb + 0x41c, 3u);
    put(copy_sp + 0x170, expected_uc_pair(layout, 3));
    const RegisterList uc{current.base + 32, current.base + 4 * 1024 * 1024 - 256, 1, 0, 3};
    std::array<uint8_t, sizeof(indirect::Packet)> old_header{};
    UcPair old_pair{};
    engine.read(uc.packet, old_header);
    engine.read(uc.table, {reinterpret_cast<uint8_t*>(&old_pair), sizeof(old_pair)});
    put(uc.packet, indirect::Packet{indirect::uc, uint32_t(uc.table), uint32_t(uc.table >> 32),
                                  0x80000000u, 1});
    put(uc.table, layout);
    PublishedList uc_saved{indirect::uc};
    if (!uc_saved.extend(engine, uc)) throw std::runtime_error("unpublished generated UC list");
    const cpu::Exit uc_exit{.reason = cpu::Reason::service,
        .state = {.rsp = copy_sp, .rdi = uc.table + sizeof(UcPair), .rsi = copy_sp + 0x170, .rdx = sizeof(UcPair)},
        .trap_pc = copy_trap};
    const auto diagnose = [&](const cpu::Exit& exit, RegisterList list, CommandAllocation allocation,
                              bool binding = true, std::stop_token cancel = {}, const PublishedList* other = nullptr) {
        auto pending = done;
        const auto before = observation();
        const auto old_suffix = word(uc_exit.state.rdi);
        const auto status = compare_post_sampler_copy(pending, engine, main, exit, allocation,
            active, saved, list, other ? *other : uc_saved, cancel, word, [&] { return binding; });
        if (!status || pending || observation() != before || word(uc_exit.state.rdi) != old_suffix ||
            !uc_saved.retained(engine))
            throw std::runtime_error("UC diagnosis mutated state or retained its input");
        return *status;
    };
    const auto observed = diagnose(uc_exit, uc, done->allocation);
    auto text = [](const char* value) { return std::string_view(value); };
    if (text(observed.completion) != "match" || text(observed.helper) != "match" ||
        text(observed.caller_depth) != "none" || text(observed.size) != "one_pair" ||
        text(observed.list) != "match" || text(observed.destination) != "match" ||
        text(observed.source) != "match" || text(observed.source_frame) != "state_or_topology_candidate" ||
        text(observed.dcb_template) != "match")
        throw std::runtime_error("UC diagnosis lost the generated candidate");
    main.outer_config.front() = {Service::uc_copy, copy_trap, copy_return, copy_sp, 1};
    if (text(diagnose(uc_exit, uc, done->allocation).caller_depth) != "single")
        throw std::runtime_error("UC diagnosis omitted the outer vertex registration");
    auto foreign_uc = uc;
    foreign_uc.packet = current.base + 0x30000;
    auto foreign_saved = PublishedList{indirect::uc};
    std::array<uint8_t, sizeof(indirect::Packet)> old_foreign_header{};
    engine.read(foreign_uc.packet, old_foreign_header);
    put(foreign_uc.packet, indirect::Packet{indirect::uc, uint32_t(uc.table), uint32_t(uc.table >> 32),
                                          0x80000000u, 1});
    if (!foreign_saved.extend(engine, foreign_uc) ||
        text(diagnose(uc_exit, foreign_uc, done->allocation, true, {}, &foreign_saved).list) != "mismatch")
        throw std::runtime_error("UC diagnosis accepted a packet beyond the submitted cursor");
    auto different = uc_exit;
    different.state.rdx *= 2;
    const auto multi = diagnose(different, uc, done->allocation);
    if (text(multi.size) != "multiple_pairs" || text(multi.destination) != "match" ||
        text(multi.dcb_template) != "not_checked")
        throw std::runtime_error("UC diagnosis treated a multi-pair copy as a single pair");
    different = uc_exit;
    different.state.rdi -= sizeof(UcPair);
    if (text(diagnose(different, uc, done->allocation).destination) != "mismatch")
        throw std::runtime_error("UC diagnosis matched a published slot");
    different = uc_exit;
    different.state.rsi = 0x9000;
    if (text(diagnose(different, uc, done->allocation).source) != "unreadable")
        throw std::runtime_error("UC diagnosis accepted unreadable memory");
    auto pending_uc = uc;
    pending_uc.pending = 1;
    const auto pending_copy = diagnose(uc_exit, pending_uc, done->allocation);
    auto other_generation = done->allocation;
    ++other_generation.generation;
    if (text(pending_copy.list_state) != "pending" || text(pending_copy.list) != "mismatch" ||
        text(diagnose(uc_exit, uc, done->allocation, false).helper) != "not_checked" ||
        text(diagnose(uc_exit, uc, other_generation).completion) != "mismatch" ||
        text(diagnose(uc_exit, uc, done->allocation, true, stop.get_token()).completion) != "cancelled")
        throw std::runtime_error("UC diagnosis ignored rejected evidence");
    put(dcb + 0x41c, old_state);
    put(uc.packet, old_header);
    put(uc.table, old_pair);
    put(foreign_uc.packet, old_foreign_header);
    put(current.end, original);
    put(dcb + 16, current.end);
}
