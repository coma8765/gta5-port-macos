#pragma once
#include "runtime/agc_pixel.hpp"
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_builder.hpp"
#include "runtime/agc_uc_contract.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_prim.hpp"
#include "services/memory.hpp"
#include "prim_update.hpp"

#include <string_view>

inline void test_agc_pixel() {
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
    update.rsp += 512;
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
    constexpr uint64_t bias = 0x800000, packet = stack + 0x1000, table = stack + 0x2000;
    // Both wrappers share UC return PCs. The first has the wrong stack depth.
    auto sites = [&](auto& group, uint64_t frame) {
        live_profile::append_prim_update(group, bias, frame, live_profile::PrimitiveCaller::state);
        live_profile::append_uc_update(main.update_calls, bias, frame, group.front().callers->parent_resume);
    };
    sites(main.prim_update, update.rsp + 0x80);
    sites(main.stream_prim, update.rsp);
    RegisterList cx{packet, table, 114}, sh{packet + 32, table + 4096, 12},
                 uc{packet + 64, table + 6144, 2, 0, 3};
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
    PendingUcPair pending;
    auto callback = [&](bool add) {
        const auto ret = bias + (add ? 0x32622 : 0x32612);
        const auto site = select_update_callback(main, ret, update.rsp, word);
        if (site == main.update_calls.end() ||
            !stream_config_call(*site, update.rsp + 0x140, uc, published.config.list))
            throw std::runtime_error("wrong wrapped UC callback");
        require_context_caller(true, *site, uc, add, update, main, published, word);
        if (!add) {
            services::guest_memcpy(engine->memory(), slot, site->source, 8);
            uc.pending = 1;
            pending.copied(site->rsp, site->source, word(site->source),
                           {.operation = UcOperation::state, .command_buffer = bias}, uc);
            if (!published.config.copied(*engine, uc)) throw std::runtime_error("UC copy failed");
        } else {
            if (pending.add(*engine, {.rsp = site->rsp, .rdi = uc.packet, .rsi = site->output},
                            site->source, word(site->source),
                            {.operation = UcOperation::state, .command_buffer = bias}, uc)) throw std::runtime_error("UC add failed");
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
    if (cx.count != 115 || sh.count != 12 || uc.count != 3 || std::bit_cast<uint64_t>(pair) != (2ull << 32 | 0x29b) ||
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
    completed();
    rejected(absent);
    std::swap(main.stream_prim[0], main.stream_prim[1]);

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
