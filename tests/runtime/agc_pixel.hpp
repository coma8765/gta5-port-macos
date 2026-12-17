#pragma once
#include "runtime/agc_pixel.hpp"
#include "runtime/agc_payload.hpp"
#include "runtime/agc_post_pixel_sync.hpp"
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_builder.hpp"
#include "runtime/agc_uc_contract.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_prim.hpp"
#include "services/memory.hpp"
#include "prim_update.hpp"
#include "runtime/agc_stream_topology.hpp"
#include "agc_cycle_sync.hpp"
#include "agc_post_surface_sampler.hpp"
#include "runtime/agc_compute.hpp"
#include "sync.hpp"
#include "rebind.hpp"
#include "runtime/agc_update_guards.hpp"

#include <string_view>

inline void test_agc_pixel(std::optional<unsigned> slot_seven_pair = {}) {
    using namespace ps5;
    constexpr uint64_t gs = 0x100020000ull, ps = 0x100030000ull, stack = 0x40000;
    constexpr uint64_t rsp = stack + 8, dst = rsp + 8;
    const cpu::Registers args{.rsp = rsp, .rdi = dst, .rsi = gs, .rdx = ps, .rbp = rsp + 0x138};
    auto engine = cpu::unicorn();
    for (auto base : {gs, ps, stack}) engine->map(base, 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(gs + 64, 376u);
    put(gs + 90, uint8_t{2});
    put(gs + 56, gs + 364);
    put(gs + 86, uint16_t{3});
    // Duplicate semantic 7 tests first-match behavior. Mapping uses five bits.
    put(gs + 364, std::array{0x00000007u, 0x00000907u, 0x00002502u});
    put(ps + 64, 368u);
    put(ps + 90, uint8_t{1});
    put(ps + 48, ps + 352);
    put(ps + 80, 4u);
    put(ps + 352, std::array{0x20000007u, 0x10400002u, 0x01000007u, 0x30400008u});
    std::array<uint32_t, 66> expected{};
    expected.front() = 0xfeed;
    expected.back() = 0xbeef;
    put(dst - 4, expected);
    auto verify = [&](uint64_t output) {
        std::array<uint8_t, sizeof(expected)> bytes{};
        engine->read(output - 4, bytes);
        if (std::bit_cast<decltype(expected)>(bytes) != expected)
            throw std::runtime_error("wrong pixel interpolant output");
    };
    auto reject = [&](const cpu::Registers& input, std::string_view reason,
                      runtime::PixelFrame frame = runtime::PixelFrame::bind) {
        try {
            runtime::agc_pixel(*engine, input, frame);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            verify(dst);
            return;
        }
        throw std::runtime_error("invalid pixel mapping accepted");
    };
    auto wrong = args;
    wrong.rbp += 16;
    reject(wrong, "invalid_interpolant_frame");
    auto update = args;
    // The sync builder requires a CPU-only stack. Keep it off the page
    // made GPU-readable by the interpolant protection control below.
    engine->map(stack - 16384, 16384, 6);
    update.rsp -= 8192;
    update.rbp = update.rsp + 0x38;
    update.rdi = update.rsp + 0x60;
    put(update.rdi - 4, expected);
    reject(update, "invalid_interpolant_frame");
    reject(args, "invalid_interpolant_frame", runtime::PixelFrame::update);
    wrong = update;
    wrong.rdi = update.rsp + 8;
    reject(wrong, "invalid_interpolant_frame", runtime::PixelFrame::update);
    wrong = update;
    wrong.rbp = update.rsp + 0x138;
    reject(wrong, "invalid_interpolant_frame", runtime::PixelFrame::update);
    verify(update.rdi);
    put(ps + 80, 33u);
    reject(args, "invalid_interpolant_semantics");
    put(ps + 80, 4u);
    put(gs + 86, uint16_t{4});
    reject(args, "invalid_interpolant_semantics");
    put(gs + 86, uint16_t{3});
    put(ps + 364, 0x00200008u);
    reject(args, "unsupported_interpolant_f16");
    put(ps + 364, 0x30400008u);
    engine->protect_data(stack, 16384, 4);
    reject(args, "invalid_interpolant_output");
    engine->protect_data(stack, 16384, 6);
    for (uint32_t i = 0; i < 32; ++i) {
        expected[2 * i + 1] = 0x191 + i;
        expected[2 * i + 2] = i;
    }
    put(ps + 80, 0u);
    if (runtime::agc_pixel(*engine, args)) throw std::runtime_error("zero input mapping failed");
    verify(dst);
    put(ps + 80, 4u);
    expected[2] = 0x200; // matched hardware slot zero and PS default
    expected[4] = 0x505; // flat
    expected[6] = 0x420; // custom
    expected[8] = 0x320; // missing semantic
    if (runtime::agc_pixel(*engine, args)) throw std::runtime_error("pixel mapping failed");
    verify(dst);
    // Continue the update on the same stack. Its primitive output follows
    // the 256-byte interpolant array and supplies the final CX pair.
    using namespace runtime;
    MainCall main{};
    constexpr uint64_t base = 0x1000000, size = 4 * 1024 * 1024;
    constexpr uint64_t bias = 0x800000, packet = base + 128, table = base + size - 3 * 4096;
    engine->map(base, size, 6);
    engine->protect_data(base, size, 6);
    // Both wrappers share UC return PCs. The first has the wrong stack depth.
    auto sites = [&](auto& group, uint64_t frame) {
        live_profile::append_prim_update(group, bias, frame, live_profile::PrimitiveCaller::state);
        live_profile::append_uc_update(main.update_calls, bias, frame, group.front().callers->parent_resume);
    };
    sites(main.prim_update, update.rsp + 0x80);
    sites(main.stream_prim, update.rsp);
    RegisterList cx{packet, table, 114}, sh{packet + 32, table + 4096, 12},
                 uc{packet + 64, table + 8192, 2, 0, slot_seven_pair == 0u ? 8u : (slot_seven_pair ? 7u : 6u)};
    PublishedDraws published;
    auto seed = [&](PublishedList& saved, const RegisterList& list, uint32_t type) {
        put(list.packet, indirect::Packet{type, uint32_t(list.table), 0, 0x80000000u, uint32_t(list.count)});
        if (!saved.extend(*engine, list)) throw std::runtime_error("missing register prefix");
    };
    seed(published.context, cx, indirect::cx);
    seed(published.shader, sh, indirect::sh);
    seed(published.config, uc, indirect::uc);
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        engine->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    const auto parent = update.rsp + 0x1a8;
    put(update.rbp, parent);
    put(update.rbp + 8, bias + 0x2676ae);
    put(update.rsp + 0x170, 4ull << 32 | 0x242);
    const auto slot = uc.table + 16;
    // Use the generated wrapped context from the post-draw controls.
    // Keep a free UC entry after the restore so capacity cannot explain rejection.
    const auto& primitive = *main.stream_prim.at(1).callers;
    const auto dcb = main.stream_prim.front().output;
    const auto restore_sp = update.rsp + 0x140;
    const auto owner = stack;
    main.nested_surface.storage = owner;
    main.context_return = primitive.parent_resume;
    auto& restore = main.stream_restore.context;
    restore = {restore_sp, main.context_return + 256, gs + 4096, 0x20,
               {owner + 512, 0x6e0, main.context_return + 264, main.context_return + 272}};
    main.uc_template = ps + 4096;
    put(main.uc_template, UcPair{0x242, 0});
    put(restore.state + 16, 4u);
    put(owner + 0xd50, restore.state);
    put(restore_sp + 0x68, primitive.parent);
    put(restore_sp + 0x90, dcb);
    put(restore_sp + 0xa0, restore.state);
    put(restore_sp + 0xb8, restore_sp + 0xe8);
    put(restore_sp + 0xc0, main.context_return);
    put(restore_sp + 0xd4, restore.selector);
    put(restore_sp + 0xd8, owner);
    put(restore_sp + 0xe8, restore_sp + 0x138);
    put(restore_sp + 0xf0, restore.resume);
    put(owner + restore.wrapper.slot, restore.wrapper.target);
    put(restore_sp + 0x128, restore.wrapper.target);
    for (auto offset : {0x130, 0x188, 0x190}) put(restore_sp + offset, owner);
    put(restore_sp + 0x138, restore_sp + 0x1a8);
    put(restore_sp + 0x140, restore.wrapper.resume);
    put(restore_sp + 0x1a8, restore_sp + 0x228);
    put(restore_sp + 0x1b0, restore.wrapper.outer);
    auto restored = [&] { return restore.matches(restore_sp, main.context_return, owner, dcb, word); };
    const UcOwner producer{UcOperation::state, &restore, &main.nested_surface, dcb};
    PendingUcPair pending;
    auto callback = [&](bool add) {
        const auto ret = bias + (add ? 0x32622 : 0x32612);
        const auto site = select_update_callback(main, ret, update.rsp, word);
        if (site == main.update_calls.end() ||
            !stream_config_call(*site, update.rsp + 0x140, uc, published.config.list))
            throw std::runtime_error("wrong wrapped UC callback");
        require_context_caller(true, *site, uc, add, update, main, published, word);
        if (!restored()) throw std::runtime_error("changed restore context");
        if (!valid_uc_pair(*engine, main.uc_template, restore.state + 16, site->source, slot, add))
            throw std::runtime_error("invalid restore UC data");
        if (!add) {
            services::guest_memcpy(engine->memory(), slot, site->source, 8);
            uc.pending = 1;
            pending.copied(site->rsp, site->source, word(site->source), producer, uc);
            if (!published.config.copied(*engine, uc)) throw std::runtime_error("UC copy failed");
        } else {
            if (pending.add(*engine, {.rsp = site->rsp, .rdi = uc.packet, .rsi = site->output},
                            site->source, word(site->source), producer, uc)) throw std::runtime_error("UC add failed");
            uc.pending = 0;
            ++uc.count;
            if (!published.config.extend(*engine, uc)) throw std::runtime_error("UC publication failed");
        }
    };
    for (bool add : {false, true}) {
        const auto before = word(slot);
        put(parent + 8, bias + 0x1d4b4);
        try {
            callback(add);
            throw std::runtime_error("wrong wrapped parent accepted");
        } catch (const std::runtime_error& e) {
            const auto reason = add ? "invalid_context_caller_frame_mismatch_uc_add_one"
                                    : "invalid_context_caller_frame_mismatch_uc_copy_one_stream_restore_counts_differ_parent_unknown_no_immediate_restore";
            if (std::string_view(e.what()) != reason) throw;
        }
        if (word(slot) != before || uc.count != 2 || uc.pending != add ||
            published.config.list.count != 2 || published.config.list.pending != add ||
            cx.count != 114 || sh.count != 12 || !published.lists_retained(*engine))
            throw std::runtime_error("rejected callback changed register lists");
        put(parent + 8, bias + 0x1d4b3);
        put(restore_sp + 0x190, ps);
        try {
            callback(add);
            throw std::runtime_error("stale wrapper advanced UC operation");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "changed restore context") throw;
        }
        put(restore_sp + 0x190, owner);
        if (add) {
            auto foreign = restore;
            auto other = producer;
            other.context = &foreign;
            try {
                pending.add(*engine, {.rsp = update.rsp, .rdi = uc.packet, .rsi = 1},
                            update.rsp + 0x170, word(slot), other, uc);
                throw std::runtime_error("foreign context published restore");
            } catch (const std::runtime_error& e) {
                if (std::string_view(e.what()) != "invalid_uc_pair_add") throw;
            }
        }
        if (word(slot) != before || !published.lists_retained(*engine) || uc.count != 2 || uc.pending != add)
            throw std::runtime_error("rejected wrapper changed publication");
        callback(add);
    }
    const auto* group = select_primitive_group(main, update.rsp);
    if (group != &main.stream_prim || group->front().service != Service::interpolant ||
        word(slot) != (4ull << 32 | 0x242) || !published.stream_primitive_lists(cx, sh, uc, false))
        throw std::runtime_error("missing wrapped primitive group");
    put(update.rbp + 8, bias + 0x267700);
    if (!group->front().callers->matches(update, word)) throw std::runtime_error("wrong interpolant frame");
    if (runtime::agc_pixel(*engine, update, runtime::PixelFrame::update))
        throw std::runtime_error("pixel update mapping failed");
    verify(update.rdi);

    put(gs, 0x34333231u);
    put(gs + 4, 0x18u);
    put(gs + 40, gs + 312);
    put(gs + 88, uint16_t{48});
    put(gs + 312, std::array<uint32_t,12>{0x25b, 0x100, 0x2d5, 0x2412010, 0,0,0,0, 0x2ce,7,0x25c,9});
    const auto sp = group->at(1).rsp;
    if (agc_prim(*engine, {.rsp = sp, .rdi = sp + 0x120, .rsi = sp + 8, .rcx = gs, .r8 = 4}))
        throw std::runtime_error("wrapped primitive generation failed");
    put(update.rbp + 8, bias + 0x267711);
    require_context_caller(true, group->at(2), cx, false, update, main, published, word);
    const auto dst_pair = table + 8*cx.count;
    services::guest_memcpy(engine->memory(), dst_pair, group->at(2).source, 8);
    cx.pending = 1;
    if (!published.context.copied(*engine, cx) || published.ready(*engine, packet))
        throw std::runtime_error("unpublished CX pair accepted");
    if (!published.stream_primitive_lists(cx, sh, uc, true))
        throw std::runtime_error("wrong CX pending state");
    require_context_caller(true, group->at(3), cx, true, update, main, published, word);
    if (agc_cx_add(*engine, {.rdi = packet, .rsi = group->at(3).output}))
        throw std::runtime_error("CX count update failed");
    cx.pending = 0;
    ++cx.count;
    std::array<uint8_t,8> pair{};
    engine->read(dst_pair, pair);
    if (!restored() || cx.count != 115 || sh.count != 12 || uc.count != 3 ||
        std::bit_cast<uint64_t>(pair) != (2ull << 32 | 0x29b) ||
        !published.context.extend(*engine, cx) || !published.ready(*engine, packet))
        throw std::runtime_error("wrong wrapped primitive publication");
    // Reproduce the next boundary using generated registrations. The
    // completed lists do not authorize a different parent at this depth.
    const auto nested_sp = update.rsp + 32;
    sites(main.nested_prim, nested_sp);
    live_profile::append_prim_update(main.topology_update, bias, nested_sp + 64,
                                     live_profile::PrimitiveCaller::topology);
    const auto& topology = *main.topology_update.front().callers;
    const auto copy = select_update_callback(main, main.update_calls.front().return_pc, nested_sp, word);
    if (copy == main.update_calls.end() || !copy->callers || copy->service != Service::uc_copy)
        throw std::runtime_error("missing nested configuration copy");
    const auto caller = *copy->callers;
    put(caller.rbp, caller.parent);
    put(caller.rbp + 8, caller.resume);
    put(caller.parent + 8, topology.parent_resume);
    // The registered nested copy fails its parent check first. Even the
    // ordinary topology outer-owner slot aliases a retained wrapper link.
    const auto outer = nested_sp + 0x258;
    if (!restore.wrapper_matches(owner, word) || outer != restore_sp + 0x138 ||
        word(outer) != restore_sp + 0x1a8 || word(outer) == owner || uc.count >= uc.capacity ||
        select_primitive_group(main, nested_sp) != &main.nested_prim)
        throw std::runtime_error("missing wrapped topology counterexample");
    const auto link = word(outer);
    put(outer, owner);
    if (restore.wrapper_matches(owner, word)) throw std::runtime_error("owner replaced wrapper link");
    put(outer, link);
    StreamHistory history;
    auto rejected = [&](std::string_view suffix, std::stop_token cancel = {}) {
        const auto previous = history.consume(cancel);
        unsigned reads{};
        try {
            require_context_caller(true, *copy, uc, false, {.rsp = nested_sp, .rbp = caller.rbp},
                                   main, published, [&](uint64_t at) { ++reads; return word(at); }, previous);
            throw std::runtime_error("topology parent accepted as nested state");
        } catch (const std::runtime_error& error) {
            if (previous == StreamEvent::restore_complete) {
                MainCall profile{};
                profile.nested_surface.storage = stack;
                profile.stream_restore.context.wrapper = {gs, sizeof(uint64_t)};
                RestoreChecks checks{.stream_restore = true};
                bool attempted{};
                compare_uc_operation(checks, *engine, profile, *copy,
                    {.rsp = nested_sp, .rsi = copy->source}, 0, [&](uint64_t) -> uint64_t {
                        attempted = true;
                        throw std::runtime_error("unavailable target");
                    });
                if (!attempted || checks.target || checks.topology || checks.source != true)
                    throw std::runtime_error("unavailable target affected other UC checks");
            }
            constexpr std::string_view reason =
                "invalid_context_caller_frame_mismatch_uc_copy_one_nested_primitive_counts_match_parent_topology";
            if (std::string_view(error.what()) != std::string(reason) + std::string(suffix)) throw;
        }
        if (reads != 3 || !published.ready(*engine, packet) || uc.pending || uc.count != 3 ||
            published.context.list.table != cx.table || published.shader.list.table != sh.table ||
            published.config.list.table != uc.table)
            throw std::runtime_error("rejected copy changed reads or publication");
    };
    constexpr auto absent = "_no_immediate_restore";
    rejected(absent); // counts alone
    for (size_t verified = 1; verified < group->size(); ++verified) {
        history.returned(main, *group, verified);
        rejected(absent);
    }
    history.returned(main, main.nested_prim, main.nested_prim.size());
    rejected(absent);
    auto completed = [&] { history.returned(main, *group, group->size()); };
    completed();
    rejected("_immediate_restore");
    rejected(absent); // already consumed
    completed();
    history.consume({}); // intervening service
    rejected(absent);
    completed();
    std::stop_source cancelled;
    cancelled.request_stop();
    rejected(absent, cancelled.get_token());
    rejected(absent);
    completed();
    history = {}; // queue reset
    rejected(absent);
    std::swap(main.stream_prim[0], main.stream_prim[1]);
    if (history.returned(main, *group, group->size())) throw std::runtime_error("reordered restore armed");
    rejected(absent);
    std::swap(main.stream_prim[0], main.stream_prim[1]);

    // Continue from the published stream primitive with a phase-local pair.
    // The ordinary nested registration must still have its own parent.
    live_profile::stream_topology_sites(main, bias);
    const auto& phase_sites = main.stream_topology;
    if (phase_sites.size() != 2 || phase_sites[0].rsp != nested_sp || copy->callers->parent_resume == topology.parent_resume)
        throw std::runtime_error("stream sites changed nested registration");
    put(caller.parent + 8, caller.parent_resume);
    const auto normal = select_update_callback(main, copy->return_pc, nested_sp, word);
    if (normal != copy) throw std::runtime_error("nested copy registration displaced");
    require_context_caller(true, *normal, uc, false, {.rsp = nested_sp, .rbp = caller.rbp},
                           main, published, word);
    const auto& inner = *main.stream_topology_prim.at(1).callers;
    put(inner.rbp, inner.parent);
    put(inner.rbp + 8, inner.resume);
    put(inner.parent, restore.sp + 0xe8);
    put(inner.parent + 8, inner.parent_resume);
    put(nested_sp + 0x1c0, restore.state);
    put(nested_sp + 0x1c8, dcb);
    put(nested_sp + 0x1d4, 0u);
    put(nested_sp + 0x1f4, restore.selector);
    put(nested_sp + 0x1f8, owner);
    put(owner + 0xd48, 0u);
    put(phase_sites[0].source, UcPair{0x242, 4});
    engine->map(dcb & ~uint64_t{16383}, 16384, 6);
    put(dcb + 0x41c, 4u);
    constexpr PixelCursor cursor{base + 512, base + size - 0x8b00};
    main.stream_restore.state_return = restore.resume;
    put(dcb, std::array<uint64_t, 4>{base, base + size, cursor.end, cursor.table});
    const auto* target = &main.nested_surface;
    StreamUcSequence flow;
    if (!history.returned(main, *group, group->size())) throw std::runtime_error("restore did not complete");
    StreamTopology phase{target, dcb, base, cursor, cx, sh, uc};
    const UcOwner operation{UcOperation::topology, &restore, target, dcb};
    const auto* continuation = &main.stream_topology_prim;
    uint64_t generated{};
    auto run_topology = [&](PixelCursor cursor) {
        auto check_committed_pixel = [&](auto&& matches) {
            if (!phase.pixel) return;
            for (auto address : {phase.pixel->source + 8, dcb + 0xa8, main.stream_rebind.front().source,
                                 owner + 0x950 + 7 * 32, nested_sp + 0x1f4,
                                 phase.compute_input->compute_state + 8}) {
                const auto prior = word(address);
                put(address, prior ^ 1);
                if (matches()) throw std::runtime_error("stale committed pixel operation accepted");
                put(address, prior);
            }
            auto& saved = published.pixels.back();
            saved.helper_return ^= 1;
            if (matches()) throw std::runtime_error("different committed pixel identity accepted");
            saved.helper_return ^= 1;
            if (!matches()) throw std::runtime_error("restored committed pixel operation rejected");
        };
        const auto before_uc = uc.count;
        const auto destination = uc.table + before_uc * sizeof(UcPair);
        put(caller.rbp, caller.parent);
        put(caller.rbp + 8, caller.resume);
        for (bool adding : {false, true}) {
            flow.begin({});
            const auto& op = phase_sites[adding];
            const auto ordinary = select_update_callback(main, op.return_pc, nested_sp, word);
            if (ordinary == main.update_calls.end() || phase.select(main, *ordinary) != &op)
                throw std::runtime_error("wrong topology phase");
            cpu::Registers regs{.rsp = nested_sp, .rdi = adding ? uc.packet : destination,
                .rsi = adding ? 1 : op.source, .rdx = adding ? 0u : 8u, .rbp = caller.rbp};
            if (phase.pixel && !adding) {
                auto full = uc;
                full.capacity = full.count;
                auto full_phase = phase;
                full_phase.uc.capacity = full.capacity;
                auto full_published = published;
                full_published.config.list.capacity = full.capacity;
                const auto prior_word = word(destination);
                bool rejected_capacity = false;
                try {
                    require_context_caller(true, op, full, false, regs, main, full_published, word);
                } catch (const std::runtime_error& error) {
                    rejected_capacity = std::string_view(error.what()) == "invalid_context_caller_capacity";
                }
                if (!rejected_capacity ||
                    full_phase.matches(*engine, main, op, target, dcb, base, cursor,
                                       cx, sh, full, full_published, word) ||
                    word(destination) != prior_word || word(dcb + 16) != cursor.end)
                    throw std::runtime_error("full post-pixel UC list accepted");
            }
            require_context_caller(true, op, uc, adding, regs, main, published, word);
            auto valid = [&] {
                return phase.matches(*engine, main, op, target, dcb, base, cursor, cx, sh, uc, published, word);
            };
            if (!valid()) throw std::runtime_error("intact stream topology rejected");
            check_committed_pixel(valid);
            const auto wrong = select_update_callback(main, phase_sites[!adding].return_pc, nested_sp, word);
            if (wrong == main.update_calls.end() || phase.select(main, *wrong))
                throw std::runtime_error("out-of-order UC callback selected");
            auto detached = phase;
            detached.cursor.end = packet;
            put(dcb + 16, packet);
            if (detached.matches(*engine, main, op, target, dcb, base, detached.cursor, cx, sh, uc, published, word))
                throw std::runtime_error("accepted packet beyond command cursor");
            put(dcb + 16, cursor.end);
            const auto original = word(destination);
            for (auto at : {inner.rbp, inner.rbp + 8, inner.parent, inner.parent + 8,
                            restore.sp + 0xe8, restore.sp + 0xf0, restore.sp + 0x190, owner + restore.wrapper.slot,
                            nested_sp + 0x1c8, dcb + 0x41c, uc.table, op.source}) {
                auto saved = word(at);
                put(at, saved ^ 1);
                if (valid()) throw std::runtime_error("detached stream topology accepted");
                put(at, saved);
            }
            ++uc.capacity;
            if (valid()) throw std::runtime_error("stale UC identity accepted");
            --uc.capacity;
            if (!valid() || word(destination) != original || uc.count != before_uc)
                throw std::runtime_error("rejected stream event changed list");
            if (!adding) {
                flow.copy_stream(*engine, regs, op.source, operation, uc, published.config, {});
                phase.phase = StreamTopology::Phase::add;
            } else if (flow.add(*engine, regs, op.source, word(op.source), operation, uc, &published.config, {}))
                throw std::runtime_error("stream topology publication failed");
        }
        if (uc.count != before_uc + 1 || uc.pending || !published.ready(*engine, packet))
            throw std::runtime_error("wrong stream topology publication");

        // Only the successfully published UC pair exposes the next four sites.
        if (phase.primitive_group(main)) throw std::runtime_error("premature stream primitive");
        phase.phase = StreamTopology::Phase::primitive;
        std::optional<StreamTopology> armed{phase};
        const auto* selected_group = StreamTopology::entry(main, nested_sp, armed);
        if (StreamTopology::entry(main, main.prim_update.front().rsp, std::exchange(armed, std::nullopt)) != &main.prim_update ||
            StreamTopology::entry(main, nested_sp, armed) != &main.nested_prim)
            throw std::runtime_error("interruption retained stream primitive");
        if (selected_group != continuation || select_primitive_group(main, nested_sp) != &main.nested_prim)
            throw std::runtime_error("stream primitive displaced ordinary nested state");
        std::swap(main.stream_topology_prim[2], main.stream_topology_prim[3]);
        if (phase.primitive_group(main)) throw std::runtime_error("reordered stream primitive selected");
        std::swap(main.stream_topology_prim[2], main.stream_topology_prim[3]);
        put(phase_sites[0].source, uint64_t{}); // no longer authoritative
        const auto cx_dst = cx.table + cx.count * sizeof(UcPair);
        for (const auto& op : *continuation) {
            auto regs = update;
            regs.rsp = op.rsp;
            regs.rbp = op.callers->rbp;
            put(regs.rbp, op.callers->parent);
            put(regs.rbp + 8, op.callers->resume);
            auto owned = [&] {
                return op.callers->matches(regs, word) &&
                       phase.matches(*engine, main, op, target, dcb, base, cursor, cx, sh, uc, published, word);
            };
            if (!owned()) throw std::runtime_error("stream primitive owner lost");
            check_committed_pixel(owned);
            for (auto address : {regs.rbp + 8, restore.sp + 0x190, inner.parent, destination,
                                 cx.table, sh.table, dcb + 16, nested_sp + 0x1c8}) {
                const auto prior = word(address);
                put(address, prior ^ 1);
                if (owned()) throw std::runtime_error("stale primitive owner accepted");
                put(address, prior);
            }
            if (op.service == Service::interpolant) {
                regs.rdi = nested_sp + 0x60;
                if (agc_pixel(*engine, regs, PixelFrame::update)) throw std::runtime_error("stream pixel failed");
            } else if (op.service == Service::prim) {
                if (agc_prim(*engine, {.rsp = op.rsp, .rdi = op.rsp + 0x120, .rsi = op.rsp + 8,
                                       .rcx = gs, .r8 = 4})) throw std::runtime_error("stream primitive failed");
                generated = word(op.rsp + 0x128);
            } else {
                const bool adding = op.service == Service::cx_add;
                require_context_caller(true, op, cx, adding, regs, main, published, word);
                if (!generated || word(op.source) != generated) throw std::runtime_error("wrong primitive output");
                if (!adding) {
                    services::guest_memcpy(engine->memory(), cx_dst, op.source, sizeof(UcPair));
                    cx.pending = 1;
                    if (!published.context.copied(*engine, cx)) throw std::runtime_error("CX copy lost");
                } else {
                    if (word(cx_dst) != generated || agc_cx_add(*engine, {.rdi = packet, .rsi = 1}))
                        throw std::runtime_error("wrong CX add");
                    ++cx.count;
                    cx.pending = 0;
                    if (!published.context.extend(*engine, cx)) throw std::runtime_error("CX publication lost");
                }
            }
        }
        if (!phase.pixel) phase.primitive_returned();
    };
    run_topology(cursor);
    if (cx.count != 116 || sh.count != 12 || uc.count != 4 || !published.ready(*engine, packet))
        throw std::runtime_error("wrong stream primitive list counts");

    // The state helper returns on its original wrapped frame. Choose the
    // byte wrapper first so the count cannot determine the observed service.
    // Only the current CX return is restored. The former DCB slot is
    // still the topology helper return, not a live service argument.
    put(restore_sp + 0xc0, main.context_return);
    if (word(restore_sp + 0x90) != inner.resume || restored())
        throw std::runtime_error("missing temporary frame reuse");
    const auto data = gs + 8192;
    put(restore.state + 8, data);
    put(data + 4, 0x12345678u);
    put(data + 8, 0x123456abu);
    main.context_pairs = {{data + 16, bias + 64, bias + 72, false},
                          {data + 24, bias + 80, bias + 88, true}};
    for (const auto& profile : main.context_pairs) {
        for (bool adding : {false, true}) {
            auto site = continuation->at(adding ? 3 : 2);
            site.rsp = restore_sp;
            site.source = restore_sp + 0x50;
            site.length = profile.wrapper;
            site.callers = PlatformCall::Callers{restore_sp + 0x38, restore_sp + 0x68, profile.wrapper, profile.caller};
            main.update_calls.push_back(site);
        }
    }
    PendingContextPair pending_cx;
    DtInit image{};
    image.text_begin = bias;
    image.text_end = restore.wrapper.outer + 1;
    const auto code_page = restore.resume & ~uint64_t{16383};
    engine->map(code_page, 16384, 5);
    const auto alternate = restore.resume - 16;
    const auto unrelated = restore.resume - 32;
    auto direct = [&](uint64_t pc, uint64_t helper) {
        put(pc - 5, uint8_t{0xe8});
        put(pc - 4, uint32_t(helper - pc));
    };
    direct(restore.resume, main.context_return);
    direct(alternate, main.context_return);
    direct(unrelated, main.context_return + 1);
    constexpr uint64_t seven_slot = owner + 0xa30;
    const auto seven_state = restore.state + 128;
    auto context_pair = [&](unsigned index, PixelCursor live_cursor, bool seven = false) {
        const auto selected_state = seven ? seven_state : restore.state;
        const auto selected_data = seven ? data + 128 : data;
        const auto& profile = main.context_pairs[index];
        // Exercise a distinct in-image parent and the original return.
        const auto current = index ? restore.resume : alternate;
        put(restore_sp + 0xf0, current);
        const auto source = restore_sp + 0x50;
        const auto dst = cx.table + cx.count * 8;
        const auto value = selected_data + (profile.byte ? 8 : 4);
        put(profile.id, 0x100u + index);
        put(source, UcPair{0x100u + index, profile.byte ? 0xabu : 0x12345678u});
        const cpu::Registers regs{.rsp = restore_sp, .rdi = packet, .rsi = 1, .rbp = restore_sp + 0x38};
        put(regs.rbp, restore_sp + 0x68);
        put(regs.rbp + 8, profile.wrapper);
        put(restore_sp + 0x70, profile.caller);
        for (bool adding : {false, true}) {
            const auto ret = continuation->at(adding ? 3 : 2).return_pc;
            const auto site = select_update_callback(main, ret, restore_sp, word);
            if (site == main.update_calls.end() || site->length != profile.wrapper)
                throw std::runtime_error("wrong selected context wrapper");
            auto op = *site;
            auto owned = [&]() -> bool {
                if (!published.cycles_retained(*engine, base) ||
                    !phase.matches(*engine, main, op, target, dcb, base, live_cursor, cx, sh, uc, published, word))
                    return false;
                try {
                    require_context_caller(true, op, cx, adding, regs, main, published, word);
                    if (word(restore_sp + 0x68) != restore_sp + 0xb8 ||
                        word(restore_sp + 0xc0) != main.context_return) return false;
                    const auto selected = word(restore_sp + 0xa0);
                    const auto parent_pc = require_stream_context(main, image, restore_sp, dcb, selected, word,
                        [&](uint64_t at, auto& bytes) { engine->read(at, bytes); }, phase.prior_compute_data());
                    const auto live = word(selected + 8);
                    auto candidate = phase;
                    candidate.require_input({main.nested_surface.storage, parent_pc.resume, live, parent_pc.compute_state}, adding);
                    return valid_context_pair(*engine, profile.id, live + (profile.byte ? 8 : 4),
                                              profile.byte, source, dst, adding);
                } catch (const std::runtime_error&) {
                    return false;
                }
            };
            if (!owned()) throw std::runtime_error("post-topology CX pair rejected");
            if (seven) {
                const auto packet = std::exchange(phase.completed_dispatch, 0);
                if (owned()) throw std::runtime_error("slot seven accepted before dispatch");
                phase.completed_dispatch = packet - 4;
                if (owned()) throw std::runtime_error("stale dispatch authorized slot seven");
                phase.completed_dispatch = packet;
                put(seven_slot, restore.state);
                if (owned()) throw std::runtime_error("wrong slot seven record");
                if (adding || phase.compute_input) {
                    put(restore_sp + 0xa0, restore.state);
                    put(restore_sp + 0xd4, restore.selector);
                    if (owned()) throw std::runtime_error("selection changed during publication");
                    put(restore_sp + 0xd4, 7u);
                    put(restore.state + 64 + 8, selected_data);
                    put(seven_slot, restore.state + 64);
                    put(restore_sp + 0xa0, restore.state + 64);
                    if (owned()) throw std::runtime_error("substituted record with identical data");
                    put(restore_sp + 0xa0, selected_state);
                }
                put(seven_slot, selected_state);
            }
            if (phase.published_input) {
                const auto saved = word(dst);
                put(data + 64 + (profile.byte ? 8 : 4), word(value));
                put(restore.state + 8, data + 64);
                if (owned()) throw std::runtime_error("foreign CX data with identical bytes");
                put(restore.state + 8, data);
                const auto prior = published.completed_cycles.front().packet;
                const auto command = word(prior);
                put(prior, command ^ 1);
                if (owned() || word(dst) != saved) throw std::runtime_error("stale dispatch authorized CX");
                put(prior, command);
            }
            main.update_calls.push_back(op);
            if (owned()) throw std::runtime_error("duplicate context callback accepted");
            main.update_calls.pop_back();
            auto& other = main.context_pairs[1 - index].wrapper;
            const auto original = std::exchange(other, profile.wrapper);
            if (owned()) throw std::runtime_error("ambiguous context profile accepted");
            other = original;
            const auto unchanged = word(dst);
            for (auto at : {regs.rbp, regs.rbp + 8, restore_sp + 0x68, restore_sp + 0x70,
                            restore_sp + 0xa0, restore_sp + 0xb8, restore_sp + 0xc0, restore_sp + 0xd4,
                            restore_sp + 0xd8, restore_sp + 0xe8, restore_sp + 0x190,
                            owner + restore.wrapper.slot, owner + 0xd50, restore.state + 8, profile.id, source, value,
                            cx.table, sh.table, uc.table, dcb + 16}) {
                const auto prior = word(at);
                put(at, prior ^ 1);
                if (owned()) throw std::runtime_error("changed post-topology CX owner accepted");
                put(at, prior);
            }
            if (word(dst) != unchanged || !owned()) throw std::runtime_error("CX rejection changed state");
            for (auto foreign : {uint64_t{}, image.text_begin - 1, image.text_end, UINT64_MAX, unrelated, alternate + 1}) {
                put(restore_sp + 0xf0, foreign);
                if (owned()) throw std::runtime_error("foreign CX parent accepted");
            }
            if (adding) {
                put(restore_sp + 0xf0, index ? alternate : restore.resume);
                if (owned()) throw std::runtime_error("changed in-image CX parent accepted");
                ++phase.pending_input->owner;
                put(restore_sp + 0xf0, current);
                if (owned()) throw std::runtime_error("changed CX publication owner accepted");
                --phase.pending_input->owner;
            }
            put(restore_sp + 0xf0, current);
            if (!owned() || word(dst) != unchanged) throw std::runtime_error("parent rejection changed CX state");
            phase.require_input({owner, current, selected_data, seven ? selected_state : 0}, adding);
            if (!adding) {
                services::guest_memcpy(engine->memory(), dst, source, 8);
                cx.pending = 1;
                if (!published.context.copied(*engine, cx)) throw std::runtime_error("CX suffix not retained");
                pending_cx.copied(restore_sp, op.length, source, word(source));
                if (!phase.context_returned(op)) throw std::runtime_error("CX copy lost its add");
            } else {
                put(value + 64, word(value));
                put(selected_state + 8, selected_data + 64);
                if (owned()) throw std::runtime_error("redirected context data accepted");
                put(selected_state + 8, selected_data);
                try {
                    pending_cx.add(*engine, regs, other, source, word(source));
                    throw std::runtime_error("foreign CX publication accepted");
                } catch (const std::runtime_error& error) {
                    if (std::string_view(error.what()) != "invalid_context_add") throw;
                }
                indirect::verify_list(*engine, packet, indirect::cx, table, cx.count);
                put(dst, word(source) ^ 1);
                if (owned()) throw std::runtime_error("changed CX destination accepted");
                put(dst, word(source));
                if (!owned() || pending_cx.add(*engine, regs, op.length, source, word(source)))
                    throw std::runtime_error("CX publication failed");
                ++cx.count;
                cx.pending = 0;
                if (!published.context.extend(*engine, cx)) throw std::runtime_error("missing CX publication");
                const bool second = phase.published_wrapper != 0;
                if (!phase.context_returned(op) || phase.continuing() != second ||
                    phase.pending_input || pending_cx.pending() || phase.context_returned(op))
                    throw std::runtime_error("wrong CX continuation");
                op.service = Service::cx_copy;
                op.return_pc = continuation->at(2).return_pc;
                if (owned()) throw std::runtime_error("repeated CX wrapper accepted");
            }
        }
    };
    for (auto index : {1u, 0u}) context_pair(index, cursor);
    if (cx.count != 118 || sh.count != 12 || uc.count != 4 || !published.ready(*engine, packet))
        throw std::runtime_error("wrong context publication counts");

    // Re-enter the registered state group at the retained count, with
    // the current helper return and the DCB restored in its state frame.
    auto state_group = [&](PixelCursor cursor, uint64_t record, uint64_t slot_address) {
        const auto initial_uc = uc.count, initial_cx = cx.count;
        const auto helper = word(restore_sp + 0xf0);
        put(restore_sp + 0x90, dcb);
        put(update.rsp + 0x170, UcPair{0x242, 4});
        const auto next_uc = uc.table + uc.count * sizeof(UcPair);
        auto retained = [&](const PlatformCall& op) {
            return phase.matches(*engine, main, op, target, dcb, base, cursor, cx, sh, uc, published, word);
        };
        auto check_pixel = [&](const PlatformCall& op) {
            if (!phase.pixel) return;
            for (auto at : {cursor.end - 104, cursor.end - 96, cursor.end - 8,
                            main.stream_rebind.front().source, dcb + 0xa8}) {
                const auto saved = word(at);
                put(at, saved ^ 1);
                if (retained(op)) throw std::runtime_error("changed post-compute payload");
                put(at, saved);
            }
            ++sh.count;
            if (retained(op)) throw std::runtime_error("changed active shader list");
            --sh.count;
            phase.completed_dispatch -= 4;
            if (retained(op)) throw std::runtime_error("detached compute dispatch");
            phase.completed_dispatch += 4;
            if (!retained(op) || word(dcb + 16) != cursor.end)
                throw std::runtime_error("lost pixel packet after rejection");
        };
        for (bool add : {false, true}) {
            flow.begin({});
            const auto site = select_update_callback(main, bias + (add ? 0x32622 : 0x32612), update.rsp, word);
            if (site == main.update_calls.end()) throw std::runtime_error("missing repeat UC site");
            put(update.rbp, site->callers->parent);
            put(update.rbp + 8, site->callers->resume);
            put(parent + 8, site->callers->parent_resume);
            require_context_caller(true, *site, uc, add, update, main, published, word);
            if (stream_config_call(*site, restore_sp, uc, published.config.list) ||
                !retained(*site) || retained(group->front()) ||
                !valid_uc_pair(*engine, main.uc_template, record + 16, site->source, next_uc, add))
                throw std::runtime_error("invalid repeat UC operation");
            check_pixel(*site);
            const auto before = word(next_uc);
            for (auto at : {restore_sp + 0xf0, restore_sp + 0x90, restore_sp + 0x190, restore.state + 8,
                            owner + 0xd50, slot_address, record + 8, restore_sp + 0xd4, restore_sp + 0xa0, cx.table, sh.table, uc.table, dcb + 16}) {
                const auto saved = word(at);
                put(at, saved ^ 1);
                if (retained(*site)) throw std::runtime_error("stale repeat UC owner");
                put(at, saved);
            }
            auto interrupted = std::optional{phase};
            auto unrelated = std::exchange(interrupted, std::nullopt);
            if (interrupted || unrelated->matches(*engine, main, phase_sites[add], target, dcb, base,
                    cursor, cx, sh, uc, published, word)) throw std::runtime_error("unrelated UC continuation");
            ++published.context.list.count;
            if (retained(*site)) throw std::runtime_error("stale repeat CX count");
            --published.context.list.count;
            if (!retained(*site) || word(next_uc) != before) throw std::runtime_error("repeat rejection wrote data");
            if (!add)
                flow.copy_stream(*engine, {.rsp = update.rsp, .rdi = next_uc, .rsi = site->source, .rdx = 8},
                                 site->source, producer, uc, published.config, {});
            else if (flow.add(*engine, {.rsp = update.rsp, .rdi = uc.packet, .rsi = 1}, site->source,
                              word(site->source), producer, uc, &published.config, {}))
                throw std::runtime_error("repeat UC publication failed");
            phase.config_returned(published);
            if (retained(*site)) throw std::runtime_error("duplicate repeat UC accepted");
        }
        const auto next_cx = cx.table + cx.count * sizeof(UcPair);
        for (const auto& op : *group) {
            auto regs = update;
            regs.rsp = op.rsp;
            regs.rbp = op.callers->rbp;
            put(regs.rbp, op.callers->parent);
            put(regs.rbp + 8, op.callers->resume);
            if (!op.callers->matches(regs, word) || !retained(op))
                throw std::runtime_error("repeat primitive owner lost");
            check_pixel(op);
            put(restore_sp + 0xf0, helper == alternate ? restore.resume : alternate);
            if (retained(op)) throw std::runtime_error("previous state return reclaimed primitive");
            put(restore_sp + 0xf0, helper);
            if (op.service == Service::interpolant) {
                if (agc_pixel(*engine, regs, PixelFrame::update)) throw std::runtime_error("repeat interpolant");
            } else if (op.service == Service::prim) {
                if (agc_prim(*engine, {.rsp = op.rsp, .rdi = op.rsp + 0x120, .rsi = op.rsp + 8,
                                       .rcx = gs, .r8 = 4})) throw std::runtime_error("repeat primitive");
                generated = word(op.rsp + 0x128);
            } else {
                const bool add = op.service == Service::cx_add;
                require_context_caller(true, op, cx, add, regs, main, published, word);
                if (!generated || word(op.source) != generated) throw std::runtime_error("repeat primitive bytes");
                if (!add) {
                    services::guest_memcpy(engine->memory(), next_cx, op.source, sizeof(UcPair));
                    cx.pending = 1;
                    if (!published.context.copied(*engine, cx)) throw std::runtime_error("repeat CX copy");
                } else {
                    if (word(next_cx) != generated || agc_cx_add(*engine, {.rdi = packet, .rsi = 1}))
                        throw std::runtime_error("repeat CX publication");
                    ++cx.count;
                    cx.pending = 0;
                    if (!published.context.extend(*engine, cx)) throw std::runtime_error("repeat CX retention");
                }
            }
        }
        if (uc.count != initial_uc + 1 || cx.count != initial_cx + 1 || !published.ready(*engine, packet) ||
            !history.returned(main, *group, group->size())) throw std::runtime_error("incomplete repeat restore");
    };
    state_group(cursor, restore.state, owner + 0xd50);
    auto retained = [&](const PlatformCall& op) {
        return phase.matches(*engine, main, op, target, dcb, base, cursor, cx, sh, uc, published, word);
    };
    phase = phase.next_cycle(cx, sh, uc);
    put(inner.rbp, inner.parent);
    put(inner.rbp + 8, inner.resume);
    put(inner.parent, restore.sp + 0xe8);
    put(inner.parent + 8, inner.parent_resume);
    put(nested_sp + 0x1c0, restore.state);
    put(nested_sp + 0x1c8, dcb);
    put(nested_sp + 0x1d4, 0u);
    put(phase_sites[0].source, UcPair{0x242, 4});
    if (!retained(phase_sites[0])) throw std::runtime_error("lost helper across restore cycle");
    put(restore_sp + 0xf0, restore.resume);
    if (retained(phase_sites[0])) throw std::runtime_error("stale parent reclaimed topology");
    put(restore_sp + 0xf0, alternate);

    live_profile::SyncSites builders(bias, dcb, [](auto, auto address, auto) { return address; });
    builders.append(main.update_calls, restore_sp, restore_sp + 0xf8, 0x1cffe, 0x261efd);
    builders.append(main.update_calls, restore_sp, restore_sp + 0x138, 0x1d527, 0x1c8c4);
    builders.append_sampler(main.update_calls, restore_sp + 0x600);
    builders.append_cycle(main);
    CycleSync sync;
    const auto& first_sync = main.stream_cycle_sync.front().front();
    if (sync.starts(main, phase, first_sync.return_pc, first_sync.rsp))
        throw std::runtime_error("premature cycle sync");
    run_topology(cursor);
    std::optional<StreamTopology> entry{phase};
    uint64_t first_upload{};
    for (size_t cycle = 0; cycle < 2; ++cycle) {
        const auto cycle_cursor = PixelCursor{word(dcb + 16), cursor.table};
        const auto& events = main.stream_cycle_sync[cycle];
        const auto& first_event = events.front();
        const auto frame = *first_event.callers;
        put(frame.rbp, frame.parent);
        put(frame.rbp + 8, frame.resume);
        put(frame.parent + 8, frame.parent_resume);
        cpu::Registers event_args{.rsp = restore_sp - 0x70, .rdi = dcb, .rsi = 16, .rbp = frame.rbp};
        auto begin = [&] {
            return sync.begin(main, image, entry, first_event.return_pc, event_args, word,
                              [&](uint64_t a, auto& bytes) { engine->read(a, bytes); });
        };
        event_args.rsi = 46;
        if (begin()) throw std::runtime_error("sync skipped event 16");
        event_args.rsi = 16;
        put(frame.parent + 8, uint64_t{});
        if (begin()) throw std::runtime_error("foreign sync caller");
        put(frame.parent + 8, frame.parent_resume);
        if (!begin() || begin()) throw std::runtime_error("wrong cycle sync entry");
        if (entry->uc.count != uc.count || entry->cx.count != cx.count || entry->sh.count != sh.count)
            throw std::runtime_error("sync recounted published lists");
        entry.reset();
        CycleFlushFixture flush;
        SurfaceSyncCursor written;
        PixelSyncOrder order;
        SyncBuilder builder;
        auto live = [&] {
            return published.cycles_retained(*engine, base) &&
                   sync.retained(*engine, main, target, dcb, base, cycle_cursor, written, cx, sh, uc, published, word);
        };
        if (cycle) {
            const auto before = word(dcb + 16);
            const auto original = word(first_upload);
            put(first_upload, original ^ 1);
            if (live() || published.ready(*engine, packet)) throw std::runtime_error("changed earlier upload retained");
            put(first_upload, original);
            if (!live() || word(dcb + 16) != before) throw std::runtime_error("stale sync changed cursor");
        }
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& expected_site = events[i];
            if (i + 1 < events.size() && sync.select(events[i + 1].return_pc, events[i + 1].rsp, word))
                throw std::runtime_error("out-of-order cycle service");
            put(frame.parent + 8, frame.parent_resume + 1);
            if (sync.select(expected_site.return_pc, expected_site.rsp, word))
                throw std::runtime_error("changed cycle caller");
            put(frame.parent + 8, frame.parent_resume);
            const auto request = sync.select(expected_site.return_pc, expected_site.rsp, word);
            if (!request || !order.accepts(*request, false) || !builder.accepts(*request))
                throw std::runtime_error("wrong cycle service");
            if (request->service == Service::event_write) {
                const auto before = word(dcb + 16);
                for (auto at : {cx.table, sh.table, uc.table, dcb + 16, restore_sp + 0x190, owner + restore.wrapper.slot}) {
                    const auto prior = word(at);
                    put(at, prior ^ 1);
                    if (live()) throw std::runtime_error("stale cycle event owner");
                    put(at, prior);
                }
                if (!live() || word(dcb + 16) != before) throw std::runtime_error("cycle rejection changed cursor");
                event_args.rsi = request->source;
                if (!request->callers->matches(event_args, word) || agc_event_write(*engine, event_args) != before ||
                    word(before) != ((request->source == 16 ? 0x410ull : request->source) << 32 | 0xc0004600u))
                    throw std::runtime_error("wrong cycle event packet");
                written.event_written();
            } else {
                if (!live()) throw std::runtime_error("sync lost list or command cursor");
                flush.invoke(*engine, *request, base, dcb, written, put, word);
            }
            builder.returned(*request);
            order.returned(*request);
            sync.returned(word(dcb + 16));
        }
        if (sync.active() || word(dcb + 16) != cycle_cursor.end + 24 + sizeof(scratch_words) + 64 || !published.ready(*engine, packet))
            throw std::runtime_error("cycle events lost register publication");

        // Replay the same registered compute trio at the completed flush's
        // depth. No ordinary callback is added at the new stack location.
        const auto upload_sp = first_event.rsp - 1808;
        const auto original_sp = upload_sp + 64;
        const auto registered = main.update_calls.size();
        for (auto service : {Service::sh_upload, Service::compute_list, Service::compute_dispatch}) {
            PlatformCall op{service, bias + 4, bias + main.update_calls.size(),
                            original_sp + (service == Service::sh_upload ? 0 : 32), dcb, bias + 32, bias + 48};
            op.parent_return = bias + 64;
            if (service == Service::sh_upload)
                op.callers = PlatformCall::Callers{original_sp + 24, original_sp + 0xe8, bias + 80, 0};
            main.update_calls.push_back(op);
        }
        const auto source_list = ps + 4096 + 64;
        put(source_list, std::array<uint32_t, 20>{0x20c, 11, 0x20d, 12, 0x212, 13, 0x212, 14,
            0x216, 15, 0x217, 16, 0x21b, 17, 0x220, 18, 0x221, 19, 0x222, 20});
        const auto surface = base + 8192;
        put(upload_sp + 136, std::array<uint32_t, 8>{uint32_t(surface), 16u << 16, 17, 0x4bfac, 1, 2, 3, 4});
        const auto begin_compute = word(dcb + 16);
        if (!cycle) first_upload = begin_compute;
        PixelCursor current_cursor{begin_compute, cursor.table};
        auto pending_compute = sync.take_compute();
        const PlatformCall fill{Service::fill, bias, bias + 16, upload_sp + 32, upload_sp + 136, 0, 32};
        if (!pending_compute || sync.take_compute()) throw std::runtime_error("compute ownership consumed twice");
        for (auto out : {dcb, cx.table, upload_sp, first_event.rsp - 16, UINT64_MAX}) {
            auto unrelated = fill;
            unrelated.output = out;
            if (pending_compute->allow_fill(unrelated)) throw std::runtime_error("foreign compute fill");
        }
        if (!pending_compute->allow_fill(fill) || pending_compute->allow_fill(fill))
            throw std::runtime_error("unbounded compute fill");
        auto& saved_dispatch = published.cycle_compute.emplace();
        if (published.ready(*engine, packet)) throw std::runtime_error("unverified upload captured");
        for (size_t i = 0; i < 3; ++i) {
            const auto ordinary = main.update_calls[registered + i];
            const auto current_sp = upload_sp + (i ? 32 : 0);
            auto select = [&] {
                return pending_compute->compute_site(main, ordinary.service, ordinary.return_pc, current_sp);
            };
            auto valid = [&] {
                return pending_compute->retained(*engine, main, target, dcb, base, current_cursor, written,
                                                 cx, sh, uc, published, word) &&
                       saved_dispatch.can_append(*engine, dcb, base, current_cursor.end, cursor.table);
            };
            const auto op = select();
            if (!op || op->rsp != current_sp || op->return_pc != ordinary.return_pc ||
                (!i && (!op->callers || op->callers->rbp != upload_sp + 24 ||
                        op->callers->parent != upload_sp + 0xe8)) ||
                pending_compute->compute_site(main, ordinary.service, ordinary.return_pc, current_sp + 8) ||
                pending_compute->compute_site(main, ordinary.service, ordinary.return_pc + 1, current_sp))
                throw std::runtime_error("wrong cycle compute site");
            main.update_calls.push_back(ordinary);
            if (select()) throw std::runtime_error("ambiguous compute callback");
            main.update_calls.pop_back();
            for (auto at : {dcb + 16, dcb + 24, cx.table, sh.table, uc.table, restore_sp + 0x190,
                            i ? begin_compute : dcb, i == 2 ? begin_compute + 40 : dcb}) {
                const auto prior = word(at);
                put(at, prior ^ 1);
                if (valid()) throw std::runtime_error("changed cycle compute owner");
                put(at, prior);
            }
            if (!valid() || (i && published.ready(*engine, packet)))
                throw std::runtime_error("wrong partial compute publication");
            const auto at = !i ? agc_sh_upload(*engine, {.rsp = current_sp, .rdi = dcb, .rsi = 0x240,
                                                          .rdx = current_sp + 136, .rcx = 8}) :
                            i == 1 ? agc_compute_list(*engine, {.rdi = dcb, .rsi = source_list, .rdx = 10}) :
                            agc_compute_dispatch(*engine, {.rdi = dcb, .rsi = 17, .rdx = 1, .rcx = 1, .r8 = 0x21});
            if (!i && (saved_dispatch.pin(*engine, dcb, base, at, cursor.table, 18) ||
                       published.ready(*engine, packet))) throw std::runtime_error("failed first pin captured");
            if (at != current_cursor.end || !saved_dispatch.pin(*engine, dcb, base, at, cursor.table, 17))
                throw std::runtime_error("lost cycle compute packet");
            current_cursor.end = word(dcb + 16);
            if (i < 2) {
                if (pending_compute->after_dispatch(*engine, saved_dispatch, current_cursor) ||
                    published.finish_cycle(*engine, base)) throw std::runtime_error("partial dispatch rearmed sync");
                pending_compute->advanced(current_cursor.end);
                sync = *pending_compute;
                pending_compute = sync.take_compute();
            }
        }
        auto stale = current_cursor;
        stale.end -= 4;
        if (pending_compute->after_dispatch(*engine, saved_dispatch, stale))
            throw std::runtime_error("stale dispatch cursor rearmed sync");
        entry = pending_compute->after_dispatch(*engine, saved_dispatch, current_cursor);
        if (!entry || pending_compute->after_dispatch(*engine, saved_dispatch, current_cursor) ||
            current_cursor.end != begin_compute + 148 || published.ready(*engine, packet) ||
            saved_dispatch.can_append(*engine, dcb, base, current_cursor.end, cursor.table) ||
            !published.finish_cycle(*engine, base) || !published.ready(*engine, packet) ||
            published.completed_cycles.size() != cycle + 1)
            throw std::runtime_error("wrong completed compute publication");
        for (auto at : {begin_compute + 32, begin_compute + 120, begin_compute + 132}) {
            const auto prior = word(at);
            put(at, prior ^ 1);
            if (published.ready(*engine, packet)) throw std::runtime_error("changed cycle dispatch captured");
            put(at, prior);
        }
        main.update_calls.resize(registered);
    }
    // A later dispatch must not displace the first at capture time.
    for (auto at : {first_upload + 32, first_upload + 120, first_upload + 132}) {
        const auto prior = word(at);
        put(at, prior ^ 1);
        if (published.ready(*engine, packet)) throw std::runtime_error("earlier compute packet forgotten");
        put(at, prior);
    }

    // A dispatch offers one successor. An unrelated operation consumes
    // its opportunity, while a fresh CX pair uses the current DCB cursor.
    auto interrupted = entry;
    const auto current = PixelCursor{word(dcb + 16), cursor.table};
    if (!entry || std::exchange(interrupted, std::nullopt)->matches(
            *engine, main, group->front(), target, dcb, base, current, cx, sh, uc, published, word) || interrupted)
        throw std::runtime_error("unrelated operation retained CX ownership");
    phase = *std::exchange(entry, std::nullopt);
    put(restore_sp + 0xc0, main.context_return);
    put(restore_sp + 0xd4, restore.selector);
    const auto prior_cx = cx.count;
    if (slot_seven_pair) {
        put(restore_sp + 0xd4, 7u);
        put(restore_sp + 0xa0, seven_state);
        put(seven_slot, seven_state);
        put(seven_state + 8, data + 128);
        put(data + 132, 0x12345678u);
        put(data + 136, 0x123456abu);
        context_pair(*slot_seven_pair, current, true);
        if (cx.count != prior_cx + 1 || PostDrawContext::supports_selector(7) || !published.ready(*engine, packet))
            throw std::runtime_error("slot seven publication changed ordinary state");
        auto pending = std::optional{phase};
        auto consumed = std::exchange(pending, std::nullopt);
        if (pending || consumed->matches(*engine, main, group->front(), target, dcb, base, current,
                                         cx, sh, uc, published, word))
            throw std::runtime_error("interrupted slot seven advanced");
        context_pair(1 - *slot_seven_pair, current, true);
        if (cx.count != prior_cx + 2 || !phase.continuing() || !published.ready(*engine, packet))
            throw std::runtime_error("slot seven second publication missing");
        if (*slot_seven_pair == 0) {
            const auto bind_sp = restore_sp - 0x110;
            live_profile::append_rebind_group(main.stream_rebind, bias, bind_sp);
            PixelRebind bind;
            RegisterSnapshot<256> generated_map;
            put(restore_sp + 0x90, dcb);
            put(bind_sp + 0x1a8, ps);
            put(dcb + 0xa8, ps);
            put(main.stream_rebind.front().source, ps);
            put(ps + 0x18, ps + 512);
            put(ps + 0x20, ps + 640);
            put(ps + 0x58 + 3, uint8_t{9});
            put(ps + 0x58 + 4, uint8_t{6});
            put(ps + 512, std::array<uint64_t, 9>{1,2,3,4,5,6,7,8,9});
            put(ps + 640, std::array<uint64_t, 6>{10,11,12,13,14,15});
            const auto old_cx = cx.count, old_sh = sh.count;
            for (size_t i = 0; i < main.stream_rebind.size(); ++i) {
                const auto& op = main.stream_rebind[i];
                const auto& frame = *op.callers;
                cpu::Registers regs{.rsp = op.rsp, .rdi = op.rsp + 8, .rsi = gs, .rdx = ps, .rbp = frame.rbp};
                put(frame.rbp, frame.parent);
                put(frame.rbp + 8, frame.resume);
                put(frame.parent + 8, frame.parent_resume);
                auto valid = [&] {
                    auto candidate = phase;
                    return op.callers->matches(regs, word) && candidate.select_rebind(main, bind, i) &&
                           candidate.matches(*engine, main, op, target, dcb, base, current, cx, sh, uc, published, word);
                };
                if (!valid()) throw std::runtime_error("slot seven rebind rejected");
                for (auto at : {frame.rbp + 8, seven_slot, seven_state + 8, restore.state + 8,
                                restore_sp + 0xf0, restore_sp + 0x190, cx.table, sh.table, uc.table, dcb + 16}) {
                    const auto saved = word(at);
                    put(at, saved ^ 1);
                    if (valid()) throw std::runtime_error("stale rebind owner");
                    put(at, saved);
                }
                ++published.shader.list.count;
                if (valid()) throw std::runtime_error("stale rebind list");
                --published.shader.list.count;
                if (phase.select_rebind(main, bind, (i + 1) % 7) || !phase.select_rebind(main, bind, i))
                    throw std::runtime_error("wrong rebind order");
                if (op.service == Service::interpolant) {
                    if (regs.rdx != word(op.output + 0xa8) || regs.rdx != word(op.length) ||
                        agc_pixel(*engine, regs) || !generated_map.pin(*engine, regs.rdi))
                        throw std::runtime_error("rebind interpolation failed");
                } else {
                    const bool context = op.service == Service::cx_copy || op.service == Service::cx_add;
                    auto& list = context ? cx : sh;
                    auto& saved = context ? published.context : published.shader;
                    const auto dest = list.table + list.count * 8;
                    if (op.service == Service::cx_copy || op.service == Service::sh_copy) {
                        const auto src = op.output ? op.source : word(ps + (context ? 0x18 : 0x20));
                        list.pending = op.output ? op.output : (word(ps + 0x58) >> (context ? 24 : 32)) & 255;
                        if (op.output && !generated_map.matches(*engine, src))
                            throw std::runtime_error("wrong generated mapping");
                        services::guest_memcpy(engine->memory(), dest, src, list.pending * 8);
                        if (!saved.copied(*engine, list)) throw std::runtime_error("rebind copy");
                    } else {
                        if (i == 6 && !generated_map.matches(*engine, generated_map.source, dest))
                            throw std::runtime_error("wrong mapping publication");
                        if ((context ? agc_cx_add : agc_sh_add)(*engine, {.rdi = list.packet, .rsi = list.pending}))
                            throw std::runtime_error("rebind add");
                        list.count += std::exchange(list.pending, 0);
                        if (!saved.extend(*engine, list)) throw std::runtime_error("rebind publication");
                    }
                }
                if (!phase.rebind_returned(op.service, cx, sh)) throw std::runtime_error("rebind list progress");
                bind.advance(i);
                if (valid()) throw std::runtime_error("duplicate rebind callback");
            }
            if (bind.pending() || cx.count != old_cx + 41 || sh.count != old_sh + 6 ||
                !published.ready(*engine, packet)) throw std::runtime_error("rebind counts");

            const auto writer = restore_sp - 64;
            main.update_calls.push_back({Service::pixel_direct, 1, bias + 0x22db2, writer, dcb});
            main.update_calls.push_back({Service::payload, 3, bias + 0x247a0, writer + 32, writer + 48, dcb});
            const auto direct = select_update_callback(main, bias + 0x22db2, writer, word);
            const auto payload = select_update_callback(main, bias + 0x247a0, writer + 32, word);
            if (direct == main.update_calls.end() || direct->service != Service::pixel_direct ||
                payload == main.update_calls.end() || payload->service != Service::payload)
                throw std::runtime_error("missing registered pixel callback");
            const auto& reserve = *direct;
            const auto& lookup = *payload;
            main.topology_bias = bias;
            put(writer + 16, uint64_t{24});
            put(writer + 0x68, writer + 0xa8);
            put(writer + 0x70, bias + 0x25ae3);
            put(writer + 0xb0, bias + 0x1d434);
            auto live = current;
            const char* reason{};
            auto valid = [&](const PlatformCall& call) {
                reason = "";
                return phase.matches(*engine, main, call, target, dcb, base, live, cx, sh, uc, published, word, &reason);
            };
            if (valid(reserve)) throw std::runtime_error("writer before completed rebind");
            phase.phase = StreamTopology::Phase::pixel_writer;
            for (const auto& op : {reserve, lookup}) {
                const bool query = op.service == Service::payload;
                if (!valid(op) || valid(query ? reserve : lookup) || valid(group->front()))
                    throw std::runtime_error("wrong slot seven writer order");
                const auto end = word(dcb + 16);
                auto reject_other = [&](uint64_t inner, uint64_t outer, bool registered) {
                    put(writer + 0x70, bias + inner);
                    put(writer + 0xb0, bias + outer);
                    if (valid_pixel_frame(*engine, writer, bias) != registered || valid(op) ||
                        std::string_view(reason) != "invalid_stream_pixel_frame" || word(dcb + 16) != end)
                        throw std::runtime_error("foreign pixel writer");
                };
                reject_other(0x256e3, 0x1d46d, true);
                reject_other(0x255e3, 0x1d4a3, true);
                reject_other(0x255e3, 0x1d434, false);
                reject_other(0x25ae3, 0x1d46d, false);
                put(writer + 0x70, bias + 0x25ae3);
                put(writer + 0xb0, bias + 0x1d434);
                for (auto at : {writer + 16, writer + 0x70, seven_slot, seven_state + 8, restore_sp + 0x190,
                                main.stream_rebind.front().source, dcb + 0xa8,
                                cx.table, sh.table, uc.table, dcb + 16, dcb + 24}) {
                    const auto prior = word(at);
                    put(at, prior ^ 1);
                    const std::string_view expected =
                        at == writer + 16 ? "invalid_stream_pixel_words" :
                        at == writer + 0x70 ? "invalid_stream_pixel_frame" :
                        at == seven_slot || at == seven_state + 8 || at == restore_sp + 0x190 ? "invalid_stream_pixel_owner" :
                        at == main.stream_rebind.front().source || at == dcb + 0xa8 ? "invalid_stream_pixel_active_shader" :
                        at == dcb + 16 || at == dcb + 24 ? "invalid_stream_context_buffer" : "invalid_stream_context_lists";
                    if (valid(op) || expected != reason) throw std::runtime_error("wrong pixel rejection");
                    put(at, prior);
                }
                if (!valid(op) || word(dcb + 16) != end) throw std::runtime_error("pixel rejection changed cursor");
                if (!query) {
                    if (live.reserve(*engine, {.rdi = dcb, .rsi = 12, .rcx = 24}, base, 24) != current.end ||
                        live.end != current.end + 104) throw std::runtime_error("slot seven reservation");
                    phase.phase = StreamTopology::Phase::pixel_payload;
                    auto pending = std::optional{phase};
                    auto interrupted = std::exchange(pending, std::nullopt);
                    if (pending || interrupted->matches(*engine, main, reserve, target, dcb, base, live,
                                                        cx, sh, uc, published, word))
                        throw std::runtime_error("interrupted payload reused");
                } else if (agc_payload<24>(*engine, {.rdi = op.output, .rsi = current.end, .rdx = 1}, 12) ||
                           word(op.output) != current.end + 8 || word(dcb + 16) != end)
                    throw std::runtime_error("slot seven lookup");
            }
            auto wrong = live;
            wrong.end -= 4;
            if (phase.payload_returned(wrong, current.end) || phase.payload_returned(live, current.end + 4) ||
                !phase.payload_returned(live, current.end) || phase.payload_returned(live, current.end) ||
                phase.select_rebind(main, bind, 0))
                throw std::runtime_error("invalid slot seven payload transition");
            // The guest writes after lookup. Neither header word may change.
            put(current.end + 8, uint64_t{42});
            put(live.end - 8, uint64_t{17});
            const auto header = word(current.end);
            for (auto bit : {1ull, 1ull << 32}) {
                put(current.end, header ^ bit);
                if (phase.pin_pixel(*engine)) throw std::runtime_error("changed slot seven header");
            }
            put(current.end, header);
            if (!phase.pin_pixel(*engine) || phase.pin_pixel(*engine))
                throw std::runtime_error("slot seven payload pin");
            put(seven_state + 16, 4u);
            state_group(live, seven_state, seven_slot);
            if (published.pixels.size() != 1 || published.pixels.front().snapshot.source != current.end ||
                !published.cycles_retained(*engine, base) || word(dcb + 16) != live.end)
                throw std::runtime_error("lost compute history after pixel packet");
            // Same generated topology inputs, two different prior selections.
            put(nested_sp + 0x1c0, seven_state);
            put(nested_sp + 0x1c8, dcb);
            put(nested_sp + 0x1d4, 0u);
            put(nested_sp + 0x1f4, 7u);
            put(nested_sp + 0x1f8, owner);
            put(seven_slot - 8, 0u);
            put(dcb + 0x41c, 4u);
            const auto& op = phase_sites.front();
            const auto& topology_caller = *op.callers;
            put(topology_caller.rbp, topology_caller.parent);
            put(topology_caller.rbp + 8, topology_caller.resume);
            put(topology_caller.parent + 8, topology_caller.parent_resume);
            const cpu::Registers request{.rsp = nested_sp, .rsi = op.source, .rbp = topology_caller.rbp};
            RestoreChecks checks{.stream_restore = true};
            auto observe = [&](std::optional<bool> original, std::optional<bool> pixel,
                               std::optional<bool> helper = true, std::optional<bool> bytes = true,
                               std::optional<bool> end = true, bool shorten = false, bool unreadable = false) {
                auto read = [&](uint64_t address) {
                    if (unreadable && address == restore_sp + 0xf0)
                        throw std::runtime_error("unreadable generated helper");
                    return word(address);
                };
                compare_uc_operation(checks, *engine, main, op, request, dcb, read, &published,
                                     live.end - (shorten ? 4 : 0));
                if (checks.pixel_helper_return != helper || checks.pixel_packet_bytes != bytes ||
                    checks.pixel_packet_end != end)
                    throw std::runtime_error("wrong committed pixel lifetime comparison");
                if (checks.topology != original || checks.pixel_topology != pixel ||
                    checks.source != true || checks.target != true || word(dcb + 16) != live.end)
                    throw std::runtime_error("wrong committed pixel comparison");
            };
            observe(false, true);
            const auto& snapshot = published.pixels.back().snapshot;
            const auto packet_words = std::bit_cast<std::array<gpu::Word, PublishedDraws::pixel_words + 2>>(
                snapshot.bytes);
            if (!topology_caller.matches(request, word) || !restore.wrapper_matches(owner, word) ||
                !published.pixels_submitted(*engine, dcb, snapshot.source, packet_words))
                throw std::runtime_error("invalid controls for committed pixel comparison");
            // Selection evidence can outlive the caller that owns this request.
            put(topology_caller.parent + 8, topology_caller.parent_resume ^ 1);
            if (topology_caller.matches(request, word) || !restore.wrapper_matches(owner, word))
                throw std::runtime_error("detached topology caller was not isolated");
            observe(false, true);
            put(topology_caller.parent + 8, topology_caller.parent_resume);
            const auto helper_return = word(restore_sp + 0xf0);
            put(restore_sp + 0xf0, helper_return ^ 1);
            observe(false, true, false);
            put(restore_sp + 0xf0, helper_return);
            observe(false, true, true, true, false, true);
            observe(false, true, {}, true, true, false, true);
            const auto saved_payload_word = word(snapshot.source + 8);
            put(snapshot.source + 8, saved_payload_word ^ 1);
            if (published.pixels_submitted(*engine, dcb, snapshot.source, packet_words))
                throw std::runtime_error("changed pixel packet passed capture validation");
            observe(false, true, true, false);
            put(snapshot.source + 8, saved_payload_word);
            for (auto at : {seven_slot, nested_sp + 0x1c8, nested_sp + 0x1f4, nested_sp + 0x1f8,
                            seven_slot - 8, dcb + 0x41c}) {
                const auto prior = word(at);
                put(at, prior ^ 1);
                observe(false, false);
                put(at, prior);
            }
            auto unreadable_packet = published.pixels.back();
            unreadable_packet.snapshot.source = 0x1000;
            unreadable_packet.record ^= 8;
            published.pixels.push_back(unreadable_packet);
            observe(false, false, true, {}, false);
            published.pixels.back().buffer ^= 8;
            observe(false, {}, {}, {}, {});
            published.pixels.back().buffer ^= 8;
            published.pixels.back().owner ^= 8;
            observe(false, {}, {}, {}, {});
            published.pixels.pop_back();
            observe(false, true);
            put(nested_sp + 0x1c0, restore.state);
            put(nested_sp + 0x1f4, restore.selector);
            observe(true, false);
            const auto committed = published.pixels.back();
            published.pixels.clear();
            observe(true, {}, {}, {}, {});
            published.pixels.push_back(committed);

            // The completed slot-seven restore supplies the phase. The
            // actual topology callback must still supply its normal chain.
            phase = phase.next_cycle(cx, sh, uc);
            put(nested_sp + 0x1c0, seven_state);
            put(nested_sp + 0x1f4, 7u);
            put(inner.rbp, inner.parent);
            put(inner.rbp + 8, inner.resume);
            put(inner.parent, restore_sp + 0xe8);
            put(inner.parent + 8, inner.parent_resume);
            put(restore_sp + 0xf0, committed.helper_return);
            put(phase_sites.front().source, UcPair{0x242, 4});
            const auto before_cx = cx.count, before_uc = uc.count;
            run_topology(live);
            if (cx.count != before_cx + 1 || uc.count != before_uc + 1 || sh.count != phase.sh.count ||
                !published.ready(*engine, base) || published.pixels.size() != 1)
                throw std::runtime_error("committed pixel topology publication lost");

            auto without_pixel = phase;
            without_pixel.pixel.reset();
            if (without_pixel.begin_color_append(main, *continuation, 3, 1) ||
                phase.begin_color_append(main, *group, 3, 1) ||
                phase.begin_color_append(main, *continuation, 2, 1) ||
                phase.begin_color_append(main, *continuation, 3, 0) ||
                !phase.begin_color_append(main, *continuation, 3, 1) ||
                phase.begin_color_append(main, *continuation, 3, 1))
                throw std::runtime_error("incorrect predecessor for post-pixel CX append");

            const auto color_sp = restore_sp - 16;
            main.nested_surface.sp = color_sp + 32;
            PlatformCall copy{Service::cx_copy, 1, bias + 0x32372, color_sp, 16, color_sp + 72, bias + 0x267403};
            copy.callers = PlatformCall::Callers{color_sp + 56, color_sp + 216, copy.length, bias + 0x1c928};
            auto add = copy;
            add.service = Service::cx_add;
            add.return_pc += 16;
            main.update_calls.push_back(copy);
            main.update_calls.push_back(add);
            const auto& caller = *copy.callers;
            put(caller.rbp, caller.parent);
            put(caller.rbp + 8, caller.resume);
            put(caller.parent + 8, caller.parent_resume);
            std::array<UcPair, SurfaceAppend::pairs> color{};
            for (unsigned i = 0; i < color.size(); ++i) color[i] = {0x318 + i, i + 1};
            main.surface_template = gs + 0x2800;
            put(main.surface_template, color);
            put(copy.source, color);
            const auto destination = cx.table + cx.count * 8;
            const cpu::Registers copy_args{.rsp = color_sp, .rdi = destination, .rsi = copy.source,
                                           .rdx = sizeof(color), .rbp = caller.rbp};
            const cpu::Registers add_args{.rsp = color_sp, .rdi = cx.packet, .rsi = 16, .rbp = caller.rbp};
            auto matches = [&](const PlatformCall& site, const cpu::Registers& args, const StreamTopology& owner) {
                const auto registered = select_update_callback(main, site.return_pc, args.rsp, word);
                return registered != main.update_calls.end() && registered->callers->matches(args, word) &&
                       owner.matches(*engine, main, *registered, target, dcb, base, live, cx, sh, uc, published, word);
            };
            if (!matches(copy, copy_args, phase) || matches(add, add_args, phase) ||
                matches(copy, copy_args, without_pixel))
                throw std::runtime_error("incorrect post-pixel CX copy order");
            const auto saved_return = word(caller.parent + 8);
            put(caller.parent + 8, saved_return ^ 1);
            if (matches(copy, copy_args, phase)) throw std::runtime_error("foreign color caller accepted");
            put(caller.parent + 8, saved_return);
            SurfaceAppend append;
            const CommandAllocation allocation{dcb, base, 1, live.end, live.table};
            const auto count = cx.count;
            if (append.apply(*engine, allocation, copy, copy_args, main.surface_template, cx, published.context) != destination ||
                cx.count != count || cx.pending != 16)
                throw std::runtime_error("post-pixel CX copy published early");
            phase.phase = StreamTopology::Phase::color_add;
            if (!matches(add, add_args, phase) || matches(copy, copy_args, phase) ||
                append.apply(*engine, allocation, add, add_args, main.surface_template, cx, published.context) ||
                cx.count != count + 16 || cx.pending || !published.ready(*engine, base))
                throw std::runtime_error("post-pixel CX add failed");

            const auto event_sp = color_sp + 0x60;
            live_profile::SyncSites sync_sites(bias, dcb, [](auto, auto trap, auto) { return trap; });
            sync_sites.append(main.stream_surface_sync, event_sp, color_sp + 0xf8, 0x300, 0x400, true);
            main.stream_restore.state_return = bias + 32;
            main.stream_restore.context.wrapper.resume = bias + 0x500;
            std::array<uint8_t, 400> text{};
            try {
                sync_sites.register_post_pixel_sync(main, text);
                throw std::runtime_error("post-pixel profile accepted a different instruction");
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "invalid_post_pixel_surface_call") throw;
            }
            text[340] = 0xff;
            text[341] = 0xd0;
            sync_sites.register_post_pixel_sync(main, text);
            const auto& event_site = *main.post_pixel_surface_sync;
            const auto& event_call = event_site.calls[0];
            const auto& second_call = event_site.calls[1];
            const auto& frame = *event_call.callers;
            if (main.stream_surface_sync.front().callers->parent_resume != bias + 0x400 ||
                frame.rbp != caller.parent || frame.parent_resume != bias + 342 ||
                event_call.surface_sync || event_call.sync_profile)
                throw std::runtime_error("post-pixel event changed the ordinary stream profile");
            put(frame.rbp, frame.parent);
            put(frame.rbp + 8, frame.resume);
            put(frame.parent, event_site.update_frame);
            put(frame.parent + 8, frame.parent_resume);
            put(event_site.update_frame + 8, event_site.update_return);
            const cpu::Registers event_args{.rsp = event_sp, .rdi = dcb, .rsi = 16, .rbp = frame.rbp};
            auto owner = [&] {
                PostPixelSurfaceSync armed;
                armed.published(allocation, published.context.list, caller.parent);
                return armed;
            };
            const auto event_packet = word(allocation.end);
            auto require_rejected = [&](PostPixelSurfaceSync& pending, CommandAllocation current,
                                        const PlatformCall& call, const cpu::Registers& request,
                                        std::stop_token cancel, std::string_view reason) {
                const auto up = word(dcb + 16);
                const auto existing = word(allocation.end);
                const auto following = word(allocation.end + 8);
                const auto published_word = word(destination);
                const char* observed{};
                try {
                    pending.authorize(*engine, event_site, call, request, true, current, cx, published.context,
                                      cancel, observed, word);
                } catch (const std::runtime_error& error) {
                    if (std::string_view(error.what()) == "invalid_event_caller" && observed && observed == reason &&
                        up == word(dcb + 16) && existing == word(allocation.end) &&
                        following == word(allocation.end + 8) && published_word == word(destination) &&
                        !pending.select(main, event_call.trap_pc, event_call.return_pc, event_sp)) return;
                    throw;
                }
                throw std::runtime_error("invalid post-pixel event modified the queue or was admitted");
            };
            PostPixelSurfaceSync before_add;
            require_rejected(before_add, allocation, event_call, event_args, {}, "post_pixel_sync_unavailable");
            auto pending = owner();
            if (pending.select(main, event_call.trap_pc, event_call.return_pc, event_sp) != &event_call ||
                pending.select(main, event_call.trap_pc + 1, event_call.return_pc, event_sp) ||
                pending.select(main, event_call.trap_pc, main.stream_surface_sync[1].return_pc, event_sp))
                throw std::runtime_error("wrong post-pixel event selected");
            put(frame.parent + 8, main.stream_surface_sync.front().callers->parent_resume);
            require_rejected(pending, allocation, event_call, event_args, {}, "caller_frame_mismatch");
            put(frame.parent + 8, frame.parent_resume);
            pending = owner();
            put(event_site.update_frame + 8, event_site.update_return ^ 1);
            require_rejected(pending, allocation, event_call, event_args, {}, "post_pixel_sync_update_caller");
            put(event_site.update_frame + 8, event_site.update_return);
            pending = owner();
            auto reused = allocation;
            ++reused.generation;
            require_rejected(pending, reused, event_call, event_args, {}, "post_pixel_sync_publication");
            pending = owner();
            auto wrong_event = event_args;
            wrong_event.rsi = 46;
            require_rejected(pending, allocation, event_call, wrong_event, {}, "registered_event_mismatch");
            pending = owner();
            const auto color_word = word(destination);
            put(destination, color_word ^ 1);
            require_rejected(pending, allocation, event_call, event_args, {}, "post_pixel_sync_publication");
            put(destination, color_word);
            pending = owner();
            put(dcb + 16, allocation.end + 8);
            require_rejected(pending, allocation, event_call, event_args, {}, "post_pixel_sync_cursor");
            put(dcb + 16, allocation.end);
            pending = owner();
            std::stop_source stopped;
            stopped.request_stop();
            require_rejected(pending, allocation, event_call, event_args, stopped.get_token(), "post_pixel_sync_unavailable");

            const auto expected = agc_event_write(*engine, event_args);
            const auto expected_packet = word(allocation.end);
            const auto expected_cursor = word(dcb + 16);
            const auto second_packet = word(expected_cursor);
            auto second_args = event_args;
            second_args.rsi = 46;
            const auto expected_second = agc_event_write(*engine, second_args);
            const auto expected_second_packet = word(expected_cursor);
            const auto expected_final_cursor = word(dcb + 16);
            put(expected_cursor, second_packet);
            put(allocation.end, event_packet);
            put(dcb + 16, allocation.end);
            pending = owner();
            const char* rejection{};
            auto authorize = [&](const PlatformCall& call, const cpu::Registers& request) {
                pending.authorize(*engine, event_site, call, request, true, allocation, cx, published.context,
                                  {}, rejection, word);
            };
            authorize(event_call, event_args);
            if (agc_event_write(*engine, event_args) != expected || pending.returned(*engine, event_site, event_call.service) ||
                expected != allocation.end || expected_packet != (0x410ull << 32 | 0xc0004600u) ||
                word(allocation.end) != expected_packet || word(dcb + 16) != expected_cursor ||
                expected_cursor != allocation.end + 8 || rejection)
                throw std::runtime_error("post-pixel event deviated from the event ABI");
            if (pending.select(main, event_call.trap_pc, event_call.return_pc, event_sp) ||
                pending.select(main, second_call.trap_pc, second_call.return_pc, event_sp) != &second_call)
                throw std::runtime_error("post-pixel event pair lost its order");
            auto negative = pending;
            require_rejected(negative, allocation, event_call, event_args, {}, "post_pixel_sync_order");
            negative = pending;
            put(allocation.end, expected_packet ^ 1);
            require_rejected(negative, allocation, second_call, second_args, {}, "post_pixel_sync_prefix");
            put(allocation.end, expected_packet);
            authorize(second_call, second_args);
            if (agc_event_write(*engine, second_args) != expected_second ||
                pending.returned(*engine, event_site, second_call.service) ||
                expected_second != expected_cursor ||
                word(expected_cursor) != expected_second_packet || word(dcb + 16) != expected_final_cursor ||
                expected_final_cursor != expected_cursor + 8 || rejection || !pending.pending())
                throw std::runtime_error("second post-pixel event deviated from the event ABI");
            negative = pending;
            require_rejected(negative, allocation, second_call, second_args, {}, "post_pixel_sync_order");

            CycleFlushFixture flush;
            SurfaceSyncCursor written;
            SyncBuilder builder;
            std::optional<PostPixelSurfaceSync::Completion> sync_end;
            for (size_t i = 2; i < event_site.calls.size(); ++i) {
                const auto& call = event_site.calls[i];
                if (pending.select(main, call.trap_pc, call.return_pc, call.rsp) != &call || !builder.accepts(call))
                    throw std::runtime_error("post-pixel sync lost the next scratch callback");
                if (i + 1 < event_site.calls.size()) {
                    const auto& next = event_site.calls[i + 1];
                    if (pending.select(main, next.trap_pc, next.return_pc, next.rsp))
                        throw std::runtime_error("post-pixel sync accepted a later scratch callback");
                }
                flush.invoke(*engine, call, base, dcb, written, put, word, [&](const auto& request) {
                    if (call.service == Service::acquire) {
                        const auto changed = expected_final_cursor + (call.source ? 0 : sizeof(scratch_words));
                        const auto original = word(changed), up = word(dcb + 16);
                        negative = pending;
                        put(changed, original ^ 1);
                        bool rejected{};
                        try {
                            negative.authorize(*engine, event_site, call, request, true, allocation, cx,
                                               published.context, {}, rejection, word);
                        } catch (const std::runtime_error& error) {
                            if (std::string_view(error.what()) != "post_pixel_sync_retained_commands") throw;
                            rejected = true;
                        }
                        if (!rejected || negative.pending() || word(dcb + 16) != up || word(changed) != (original ^ 1))
                            throw std::runtime_error("acquire accepted altered synchronization bytes");
                        put(changed, original);
                    }
                    authorize(call, request);
                });
                builder.returned(call);
                sync_end = pending.returned(*engine, event_site, call.service);
                if (bool(sync_end) != (i + 1 == event_site.calls.size()))
                    throw std::runtime_error("post-pixel sync completed at the wrong call");
            }
            if (pending.pending() || !sync_end ||
                sync_end->allocation.end != expected_final_cursor + sizeof(scratch_words) + 64 ||
                word(dcb + 16) != sync_end->allocation.end || !published.ready(*engine, base))
                throw std::runtime_error("post-pixel sync did not retain its publication and complete its exact packets");
            require_rejected(pending, allocation, second_call, second_args, {}, "post_pixel_sync_unavailable");
            test_sampler_handoff(*engine, *sync_end, cx, published.context, put, word);
            test_post_surface_sampler(*engine, *sync_end, cx, published.context, put, word);
            return;
        }
        put(seven_state + 16, 4u);
        state_group(current, seven_state, seven_slot);
        return;
    }
    for (auto index : {1u, 0u}) context_pair(index, current);
    if (cx.count != prior_cx + 2 || phase.phase != StreamTopology::Phase::config_copy ||
        phase.uc.count != uc.count || phase.cx.count != cx.count || !published.ready(*engine, packet))
        throw std::runtime_error("wrong post-compute CX continuation");

    // A second registration with the same UC key cannot be resolved by
    // vector order. Exercise both orders for copy and count publication.
    live_profile::append_uc_update(main.update_calls, bias, nested_sp, topology.parent_resume);
    for (unsigned order = 0; order < 2; ++order) {
        for (auto ret : {main.update_calls[0].return_pc, main.update_calls[1].return_pc}) {
            try {
                select_update_callback(main, ret, nested_sp, word);
                throw std::runtime_error("ambiguous UC callback selected");
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "ambiguous_uc_callback") throw;
            }
        }
        std::ranges::reverse(main.update_calls);
    }
    put(dst_pair + 4, 1u);
    if (published.ready(*engine, packet)) throw std::runtime_error("changed primitive pair accepted");
}
