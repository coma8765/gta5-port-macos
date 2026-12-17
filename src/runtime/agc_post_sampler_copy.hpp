#pragma once
#include "runtime/agc_post_pixel_sync.hpp"
#include "runtime/agc_post_sampler_caller.hpp"
#include "runtime/agc_uc_pair.hpp"
#include "runtime/sampler_handoff_checks.hpp"
#include <string_view>

namespace ps5::runtime {
// Consume the completion at the first boundary without authorizing a copy.
template<class DirectTarget = std::optional<uint64_t>(*)(uint64_t)>
inline std::optional<PostSamplerCopyChecks> compare_post_sampler_copy(
        std::optional<PostPixelSurfaceSync::Completion>& pending,
        cpu::Engine& engine, const MainCall& main, const cpu::Exit& exit, CommandAllocation allocation,
        const RegisterList& cx, const PublishedList& published_cx, const RegisterList& uc,
        const PublishedList& published_uc, std::stop_token cancel, auto word, auto verify_binding,
        DirectTarget direct_target = +[](uint64_t) { return std::optional<uint64_t>{}; }) {
    const auto done = std::exchange(pending, std::nullopt);
    if (!done || (exit.reason != cpu::Reason::service && exit.reason != cpu::Reason::cancelled))
        return std::nullopt;
    PostSamplerCopyChecks out;
    if (exit.reason == cpu::Reason::cancelled || cancel.stop_requested()) {
        out.completion = "cancelled";
        return out;
    }
    // Failed shared guards can conflate invalid state and inaccessible bytes.
    // Use "unavailable" when the cause is unknown, "unreadable" for an explicit
    // failed read, and "mismatch" when the comparison establishes a difference.
    const auto compare = [](auto&& check, const char* unequal = "mismatch") -> const char* {
        try {
            const std::optional<bool> result = check();
            return result ? (*result ? "match" : unequal) : "unreadable";
        } catch (...) {
            return "unavailable";
        }
    };
    const auto matched = [](std::string_view status) { return status == "match"; };
    if (done->allocation != allocation) out.completion = "mismatch";
    else if (!done->retained) out.completion = "unavailable";
    else out.completion = compare([&] { return done->matches(engine, allocation, cx, published_cx); },
                                  "unavailable");
    if (!matched(out.completion)) return out;
    const auto& args = exit.state;
    out.binding = compare(verify_binding);
    if (!matched(out.binding)) return out;
    uint64_t helper_return{};
    out.helper = compare([&] {
        if ((args.rsp & 15) != 8 || args.rsp > UINT64_MAX - 7) return false;
        helper_return = word(args.rsp);
        auto same_helper = [&](const PlatformCall& call) {
            return call.service == Service::uc_copy && call.trap_pc == exit.trap_pc && call.return_pc == helper_return;
        };
        auto same_depth = [&](const PlatformCall& call) { return same_helper(call) && call.rsp == args.rsp; };
        const auto count = std::ranges::count_if(main.update_calls, same_depth) +
                           std::ranges::count_if(main.frame_calls, same_depth) +
                           std::ranges::count_if(main.stream_topology, same_depth) +
                           std::ranges::count_if(main.outer_config, same_depth);
        out.caller_depth = count == 0 ? "none" : count == 1 ? "single" : "multiple";
        return std::ranges::any_of(main.update_calls, same_helper) ||
               std::ranges::any_of(main.frame_calls, same_helper) ||
               std::ranges::any_of(main.stream_topology, same_helper) ||
               std::ranges::any_of(main.outer_config, same_helper);
    });
    if (!matched(out.helper)) return out;
    out.size = args.rdx == sizeof(UcPair) ? "one_pair" :
               args.rdx && !(args.rdx % sizeof(UcPair)) ? "multiple_pairs" : "other";
    out.list_state = uc.pending ? "pending" : uc.drawn ? "drawn" :
                     uc.count >= uc.capacity ? "full_or_invalid" : "available";
    const auto& saved = published_uc.list;
    constexpr uint64_t command_bytes = 4 * 1024 * 1024;
    const bool same_list =
        uc.packet && uc.table && !uc.pending && !uc.drawn && uc.count < uc.capacity &&
        uc.capacity <= RegisterList{}.capacity && uc.capacity <= (UINT64_MAX - uc.table) / sizeof(UcPair) &&
        uc.packet >= allocation.base && uc.packet <= allocation.end &&
        allocation.end - uc.packet >= sizeof(indirect::Packet) &&
        uc.table >= allocation.tail && uc.table + uc.capacity * sizeof(UcPair) <= allocation.base + command_bytes &&
        saved.packet == uc.packet && saved.table == uc.table && saved.count == uc.count &&
        saved.capacity == uc.capacity && !saved.pending && !saved.drawn;
    out.list = same_list ? compare([&] { return published_uc.retained(engine); }, "unavailable") : "mismatch";
    if (!matched(out.list)) return out;
    out.destination = compare([&] {
        return args.rdi == uc.table + uc.count * sizeof(UcPair) &&
               args.rdx <= (uc.capacity - uc.count) * sizeof(UcPair) &&
               (!args.rdx || engine.gpu_readable(args.rdi, args.rdx));
    });
    if (!matched(out.destination) || !args.rdx) return out;
    if (args.rsp <= UINT64_MAX - 0x170)
        out.source_frame = args.rsi == args.rsp + 0x170 ? "state_or_topology_candidate" :
                           args.rsi == args.rsp + 0x50 ? "vertex_candidate" : "other";
    out.source = compare([&]() -> std::optional<bool> {
        if (!args.rsi || args.rsi > UINT64_MAX - args.rdx ||
            (args.rsi > args.rdi ? args.rsi - args.rdi : args.rdi - args.rsi) < args.rdx)
            return false;
        std::array<uint8_t, RegisterList{}.capacity * sizeof(UcPair)> bytes{};
        if (engine.memory().read(args.rsi, std::span(bytes).first(args.rdx)) != cpu::CopyResult::ok)
            return std::nullopt;
        return true;
    });
    if (matched(out.source) && args.rdx == sizeof(UcPair) &&
        main.uc_template && main.uc_template <= UINT64_MAX - sizeof(UcPair) &&
        allocation.descriptor <= UINT64_MAX - 0x41f)
        out.dcb_template = compare([&]() -> std::optional<bool> {
            auto read = [&](uint64_t address, auto& value) {
                return engine.memory().read(address, {reinterpret_cast<uint8_t*>(&value), sizeof(value)})
                           == cpu::CopyResult::ok;
            };
            UcPair pattern{}, source{};
            uint32_t dcb_state{};
            if (!read(main.uc_template, pattern) || !read(allocation.descriptor + 0x41c, dcb_state) ||
                !read(args.rsi, source))
                return std::nullopt;
            return source == expected_uc_pair(pattern, dcb_state);
        });
    if (matched(out.source) && args.rdx == sizeof(UcPair))
        compare_post_sampler_caller(out, main, exit, helper_return, allocation.descriptor, word, direct_target);
    return out;
}
}
