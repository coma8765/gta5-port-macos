#pragma once
#include "runtime/agc_cycle_sync.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_patch.hpp"
#include "runtime/agc_relocate.hpp"
#include "runtime/agc_sampler_handoff.hpp"
#include "sync.hpp"
#include <map>

// Generated guest inputs for the normal flush following EVENT_WRITE(44).
// Execute each operation separately so the next callback sees the real DCB.
struct CycleFlushFixture {
    uint64_t relocated{};
    ps5::runtime::AcquireBuffer allocation;

    void invoke(ps5::cpu::Engine& engine, const ps5::runtime::PlatformCall& site, uint64_t base,
                uint64_t dcb, ps5::runtime::SurfaceSyncCursor& cursor, auto put, auto word) {
        invoke(engine, site, base, dcb, cursor, put, word, [](const auto&) {});
    }

    void invoke(ps5::cpu::Engine& engine, const ps5::runtime::PlatformCall& site, uint64_t base,
                uint64_t dcb, ps5::runtime::SurfaceSyncCursor& cursor, auto put, auto word, auto authorize) {
        using namespace ps5;
        using namespace ps5::runtime;
        const auto sp = site.rsp;
        if (site.service == Service::scratch) {
            const auto desc = site.output, frame = desc + 0x468, bottom = desc + 56;
            const auto op = ScratchOp(site.length);
            cpu::Registers args{.rsp = sp, .rdi = desc, .rbp = frame};
            switch (op) {
            case ScratchOp::nop:
                put(desc, std::array<uint64_t, 7>{bottom, bottom + 1024, bottom, bottom + 1024, site.source});
                put(frame, frame + 0x80);
                put(frame + 8, site.parent_return);
                args.rsi = 10;
                break;
            case ScratchOp::write:
                args.rsi = 4;
                args.r8 = desc - 4;
                args.r9 = 1;
                put(args.r8, 0u);
                put(sp + 8, std::array<uint64_t, 2>{0, 1});
                break;
            case ScratchOp::release:
                args.rsi = site.surface_sync ? 0x2d : 0x14;
                args.rcx = 1;
                args.rbp = sp + 0x48;
                put(sp + 8, std::array<uint64_t, 6>{1, 1, 0, 1, 0, 0});
                put(args.rbp, frame);
                put(args.rbp + 8, site.source + 0x1007d);
                break;
            case ScratchOp::wait:
                args.rdx = 3;
                put(sp + 8, std::array<uint64_t, 3>{1, UINT32_MAX, 0x190});
                break;
            }
            const auto before = word(desc + 16);
            authorize(args);
            if (agc_scratch(engine, args, op, desc, site.source, site.surface_sync) != before)
                throw std::runtime_error("wrong scratch append");
            return;
        }
        const auto& caller = site.callers.value();
        cpu::Registers args{.rsp = sp, .rbp = caller.rbp};
        if (site.service == Service::scratch_copy) {
            put(args.rbp, caller.parent);
            put(args.rbp + 8, caller.resume);
        }
        if (!caller.matches(args, word)) throw std::runtime_error("wrong cycle builder frame");
        const auto label = (relocated + 11) & ~uint64_t{7};
        if (site.service == Service::scratch_copy) {
            args.rdi = word(dcb + 16);
            args.rsi = site.source + 56;
            args.rdx = sizeof(scratch_words);
            put(sp + 8, std::array{dcb, args.rsi + 60, args.rsi, args.rsi + 40});
            authorize(args);
            if (!valid_scratch_copy(engine, args, dcb, base, site.source, site.surface_sync))
                throw std::runtime_error("invalid cycle scratch copy");
            allocation.pin(engine, dcb);
            relocated = services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
            put(dcb + 16, relocated + args.rdx);
            cursor.scratch_copied();
        } else if (site.service == Service::scratch_patch) {
            const auto op = PatchOp(site.length);
            args.rdi = op == PatchOp::payload ? site.output :
                       relocated + 4 * (op == PatchOp::write ? 10 : op == PatchOp::wait ? 23 : 15);
            args.rsi = op == PatchOp::payload ? relocated : label;
            authorize(args);
            if (agc_patch(engine, args, op, relocated, site.surface_sync)) throw std::runtime_error("cycle patch failed");
        } else if (site.service == Service::acquire) {
            const bool range = site.source != 0;
            put(sp + 8, 0x190u);
            args.rdi = dcb;
            args.rsi = range;
            args.rdx = range ? 0 : 0x7fc0;
            args.rcx = range ? 0x9000 : site.surface_sync ? 0x320 : 0xc3a1;
            args.r8 = range ? label : 0x100;
            args.r9 = range ? 32 : UINT64_MAX;
            authorize(args);
            allocation.verify(engine, dcb);
            const auto before = word(dcb + 16);
            if (agc_acquire(engine, args, range ? label : 0, site.surface_sync) != before)
                throw std::runtime_error("cycle acquire failed");
            allocation.appended(range);
            cursor.acquired(range);
        } else throw std::runtime_error("unrelated cycle service");
    }
};

inline void test_sampler_handoff(ps5::cpu::Engine& engine, const ps5::runtime::PostPixelSurfaceSync::Completion& completed,
                                const ps5::runtime::RegisterList& active, const ps5::runtime::PublishedList& saved,
                                auto put, auto word) {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, frame = 0xb0008, owner = 0xc0000;
    const auto allocation = completed.allocation;
    const auto dcb = allocation.descriptor;
    MainCall main{};
    main.topology_bias = bias;
    main.nested_surface.sp = frame;
    main.nested_surface.storage = owner;
    live_profile::SyncSites profile(bias, dcb, [](auto, auto trap, auto) { return trap; });
    profile.append(main.update_calls, frame - 0x40, frame + 0x78, 0x1a2f0, 0x1a371, true, 0x2616ed);
    const auto& call = main.update_calls.front();
    const auto& callers = *call.callers;
    cpu::Exit exit{.reason = cpu::Reason::service,
                   .state = {.rsp = call.rsp, .rdi = dcb, .rsi = 16, .rbp = callers.rbp},
                   .trap_pc = call.trap_pc};
    const auto source = bias + 0x2d7663c, target = bias + 0x2d766f4;
    const uint64_t registered_return = bias + stream_sequence(StreamStep::sample).profile;
    const uint64_t alternate_return = registered_return + 0x40, unrelated_return = registered_return + 0x80;
    const uint64_t helper = registered_return + 0x100;
    const DtInit init{.text_begin = registered_return - 32, .text_end = registered_return + 0x400};
    auto text = [&](uint64_t address, auto& bytes) {
        const auto next = address + bytes.size();
        if (next != registered_return && next != alternate_return && next != unrelated_return)
            throw std::runtime_error("unreadable generated sampler call");
        bytes[0] = 0xe8;
        const auto displacement = std::bit_cast<std::array<uint8_t, 4>>(
            int32_t((next == unrelated_return ? helper + 8 : helper) - next));
        std::ranges::copy(displacement, bytes.begin() + 1);
    };
    std::map<uint64_t, uint64_t> stack{
        {call.rsp, call.return_pc}, {callers.rbp, callers.parent},
        {callers.rbp + 8, callers.resume}, {callers.parent + 8, callers.parent_resume},
        {owner + 0x6e0, target}, {owner + 0x6e8, source}, {frame + 0x118, target},
        {frame + 0x120, owner}, {frame + 0x178, owner}, {frame + 0x180, owner},
        {frame + 0x50, dcb}, {frame + 0x58, source}, {frame + 0x68, source}, {frame + 0x98, source},
        {frame + 0xc0, source}, {frame + 0x70, 6ull << 32}, {frame + 0xa0, dcb | (6ull << 32)},
        {frame + 0xa8, frame + 0xd8}, {frame + 0xb0, bias + 0x35ca}, {frame + 0xd8, frame + 0x128},
        {frame + 0xe0, bias + 0x2616ed}, {frame + 0x128, frame + 0x198}, {frame + 0x130, bias + 0x262d09},
        {frame + 0x198, frame + 0x218}, {frame + 0x1a0, bias + 0x263b32}
    };
    auto snapshot = [&] {
        std::array<uint64_t, 7> descriptor{};
        std::array<uint8_t, 2 * sizeof(addressless_event_packet(16)) + sizeof(scratch_words) + 64 + 8> packets{};
        engine.read(dcb, {reinterpret_cast<uint8_t*>(descriptor.data()), sizeof(descriptor)});
        engine.read(completed.start, packets);
        return std::pair{descriptor, packets};
    };
    auto observe = [&](CommandAllocation current, const RegisterList& list, std::stop_token cancel = {},
                       bool snapshot_available = true) {
        std::optional pending{completed};
        if (!snapshot_available) pending->retained.reset();
        const auto before = snapshot();
        const auto call = [&] {
            return compare_sampler_handoff(pending, engine, main, init, exit, current, list, saved, cancel,
                                           [&](uint64_t at) { return stack.at(at); }, text);
        };
        const auto check = call();
        if (pending || std::string_view(call().completion) != "not_checked" || snapshot() != before ||
            !saved.retained(engine)) throw std::runtime_error("sampler observation changed state or could be reused");
        return check;
    };
    auto statuses = [](SamplerHandoffChecks value) {
        return std::array<std::string_view, 5>{value.completion, value.key, value.frame,
                                               value.owner_relation, value.outer_update_link};
    };
    const std::array<std::string_view, 5> all_match{"match", "match", "match", "match", "match"};
    if (statuses(observe(allocation, active)) != all_match)
        throw std::runtime_error("registered sampler frame evidence did not agree");
    struct Change {
        uint64_t at;
        const char* SamplerHandoffFields::* field;
        uint64_t delta{1};
    };
    const Change changes[]{
        {frame + 0x120, &SamplerHandoffFields::owner_identity},
        {frame + 0x178, &SamplerHandoffFields::owner_identity},
        {frame + 0x180, &SamplerHandoffFields::owner_identity},
        {owner + 0x6e0, &SamplerHandoffFields::target_identity},
        {frame + 0x118, &SamplerHandoffFields::target_identity},
        {frame + 0x68, &SamplerHandoffFields::source_copies},
        {frame + 0x98, &SamplerHandoffFields::source_copies},
        {frame + 0xc0, &SamplerHandoffFields::source_copies},
        {owner + 0x6e8, &SamplerHandoffFields::owner_source_relation},
        {frame + 0x50, &SamplerHandoffFields::dcb_copy},
        {frame + 0x70, &SamplerHandoffFields::legacy_selector, 1ull << 32},
        {frame + 0xa0, &SamplerHandoffFields::packed_dcb_selector},
        {frame + 0xa8, &SamplerHandoffFields::bind_frame_link},
        {frame + 0xb0, &SamplerHandoffFields::bind_return},
        {frame + 0xd8, &SamplerHandoffFields::sampler_frame_link},
        {frame + 0xe0, &SamplerHandoffFields::sampler_return},
        {frame + 0x128, &SamplerHandoffFields::update_frame_link},
        {frame + 0x130, &SamplerHandoffFields::update_return},
        {frame + 0x198, &SamplerHandoffFields::enclosing_frame_link},
        {frame + 0x1a0, &SamplerHandoffFields::enclosing_return},
    };
    for (const auto& change : changes) {
        stack.at(change.at) ^= change.delta;
        const auto result = observe(allocation, active);
        stack.at(change.at) ^= change.delta;
        if (std::string_view(result.fields.*change.field) != "mismatch")
            throw std::runtime_error("sampler observation did not isolate a changed field");
    }
    const auto no_snapshot = observe(allocation, active, {}, false);
    if (std::string_view(no_snapshot.completion) != "unreadable" ||
        std::string_view(no_snapshot.key) != "not_checked")
        throw std::runtime_error("sampler observation used unavailable final acquire bytes");

    for (const auto at : {0x58, 0x68, 0x98, 0xc0}) stack[frame + at] = source + 8;
    stack[frame + 0x70] = 0;
    stack[frame + 0xe0] = alternate_return;
    const auto alternate = observe(allocation, active);
    if (std::string_view(alternate.fields.source_copies) != "match" ||
        std::string_view(alternate.fields.legacy_source_identity) != "mismatch" ||
        std::string_view(alternate.fields.owner_source_relation) != "mismatch" ||
        std::string_view(alternate.fields.selector_zero_candidate) != "match" ||
        std::string_view(alternate.fields.sampler_return) != "mismatch" ||
        std::string_view(alternate.fields.sampler_helper_candidate) != "match" ||
        std::string_view(alternate.owner_relation) != "mismatch" ||
        std::string_view(alternate.outer_update_link) != "mismatch")
        throw std::runtime_error("sampler observation mistook a coherent alternate for a registered caller");
    stack[owner + 0x6e8] = source + 8;
    const auto bound = observe(allocation, active);
    if (std::string_view(bound.fields.owner_source_relation) != "match" ||
        std::string_view(bound.owner_relation) != "mismatch")
        throw std::runtime_error("sampler observation lost the distinction between ownership and legacy identity");
    stack[frame + 0xe0] = unrelated_return;
    if (std::string_view(observe(allocation, active).fields.sampler_helper_candidate) != "mismatch")
        throw std::runtime_error("different call target matched the registered sampler helper");
    stack[frame + 0xe0] = alternate_return;
    stack[frame + 0xd8] ^= 1;
    if (std::string_view(observe(allocation, active).fields.sampler_helper_candidate) != "not_checked")
        throw std::runtime_error("sampler helper candidate followed an unrelated frame");
    stack[frame + 0xd8] ^= 1;
    for (const auto at : {0x58, 0x68, 0x98, 0xc0}) stack[frame + at] = source;
    stack[owner + 0x6e8] = source;
    stack[frame + 0x70] = 6ull << 32;
    stack[frame + 0xe0] = registered_return;

    for (auto at : {completed.start, allocation.end - 32}) {
        const auto original = word(at);
        put(at, original ^ 1);
        const auto result = observe(allocation, active);
        put(at, original);
        if (std::string_view(result.completion) != "mismatch" || std::string_view(result.key) != "not_checked")
            throw std::runtime_error("sampler observation accepted altered completed synchronization");
    }
    auto stale = allocation;
    ++stale.generation;
    auto stale_list = active;
    --stale_list.count;
    put(dcb + 16, allocation.end + 8);
    const auto wrong_cursor = observe(allocation, active);
    put(dcb + 16, allocation.end);
    if (std::string_view(wrong_cursor.completion) != "mismatch" ||
        std::string_view(observe(stale, active).completion) != "mismatch" ||
        std::string_view(observe(allocation, stale_list).completion) != "mismatch")
        throw std::runtime_error("sampler observation used a stale owner or cursor");
    ++exit.trap_pc;
    if (std::string_view(observe(allocation, active).key) != "mismatch")
        throw std::runtime_error("sampler observation matched another trap");
    --exit.trap_pc;
    ++exit.state.rbp;
    if (std::string_view(observe(allocation, active).frame) != "mismatch")
        throw std::runtime_error("sampler observation matched an unrelated frame");
    --exit.state.rbp;
    stack[owner + 0x6e8] ^= 1;
    if (std::string_view(observe(allocation, active).owner_relation) != "mismatch")
        throw std::runtime_error("sampler observation matched a foreign source owner");
    stack[owner + 0x6e8] ^= 1;
    stack.erase(frame + 0xe0);
    stack.erase(frame + 0x68);
    const auto unreadable = observe(allocation, active);
    if (std::string_view(unreadable.outer_update_link) != "unreadable" ||
        std::string_view(unreadable.owner_relation) != "unreadable" ||
        std::string_view(unreadable.fields.source_copies) != "unreadable" ||
        std::string_view(unreadable.fields.sampler_return) != "unreadable" ||
        std::string_view(unreadable.fields.update_return) != "match" ||
        std::string_view(unreadable.fields.target_identity) != "match")
        throw std::runtime_error("sampler observation lost the readable owner evidence");
    std::stop_source cancelled;
    cancelled.request_stop();
    const auto stopped = observe(allocation, active, cancelled.get_token());
    if (std::string_view(stopped.completion) != "cancelled" || std::string_view(stopped.key) != "not_checked")
        throw std::runtime_error("cancelled sampler observation examined the caller");
}
