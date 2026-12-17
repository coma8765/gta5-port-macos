#pragma once

#include "../../experiments/live/prim_update.hpp"
#include "../../experiments/live/sync.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

// Exercise the real live adapter. The byte stream is synthetic generated text;
// the MainCall metadata is produced only by the live factories.
inline void test_post_sampler_uc_registration() {
    using namespace ps5;
    using namespace ps5::runtime;
    using namespace ps5::runtime::live_profile;

    constexpr uint64_t bias = 0x100000, text_size = 0x33000;
    constexpr uint64_t sampler_resume = bias + 0x300;
    constexpr uint64_t getter = bias + 0x180, dcb_getter = bias + 0x1c0;
    constexpr uint64_t wrapper = bias + 0x1e0, root_slot = bias + 0x900;
    constexpr uint64_t dcb = bias + 0x2d74368;
    constexpr uint64_t copy_return = bias + 0x32612, add_return = bias + 0x32622;
    constexpr uint64_t target_parent = bias + 0x1c85f, ordinary_parent = bias + 0x1d4b3;
    constexpr uint64_t edge_target = bias + 0x700;

    std::vector<uint8_t> text(text_size);
    const auto put = [&](uint64_t address, std::span<const uint8_t> bytes) {
        if (address < bias || address - bias > text.size() || bytes.size() > text.size() - (address - bias))
            throw std::runtime_error("generated registration text write out of bounds");
        std::ranges::copy(bytes, text.begin() + (address - bias));
    };
    const auto put_call = [&](uint64_t next, uint64_t target) {
        const auto delta = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        if (delta < INT32_MIN || delta > INT32_MAX) throw std::runtime_error("generated call out of range");
        const auto encoded = std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta));
        put(next - 5, std::array<uint8_t, 5>{0xe8, encoded[0], encoded[1], encoded[2], encoded[3]});
    };
    const auto put_rip = [&](uint64_t pc, uint8_t opcode, uint64_t target) {
        const auto delta = static_cast<int64_t>(target) - static_cast<int64_t>(pc + 7);
        if (delta < INT32_MIN || delta > INT32_MAX) throw std::runtime_error("generated RIP out of range");
        const auto encoded = std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta));
        put(pc, std::array<uint8_t, 7>{0x48, opcode, 0x05, encoded[0], encoded[1], encoded[2], encoded[3]});
    };

    constexpr auto edges = std::to_array<uint8_t>({
        0x48,0x8b,0x45,0xe0, 0xff,0x90,0xb8,0,0,0,
        0x48,0x8b,0x45,0xe0, 0x48,0x8b,0x40,0x58, 0x48,0x8b,0x4d,0xf8,
        0x48,0x8b,0x55,0xf8, 0x48,0x63,0x92,0x2c,0x07,0,0,
        0x48,0x8b,0xbc,0xd1,0x50,0x07,0,0, 0xff,0xd0});
    put(sampler_resume, edges);
    put_call(sampler_resume, edge_target);
    const IndexedSamplerSite sampler{sampler_resume, 0x800,
                                     PostSamplerEdges{sampler_resume + 10, 0}};

    constexpr auto receiver_setup = std::to_array<uint8_t>({
        0x55,0x48,0x89,0xe5, 0x48,0x83,0xec,0x40, 0x44,0x88,0xc0,
        0x48,0x89,0x7d,0xf8, 0x48,0x89,0x75,0xf0, 0x88,0x55,0xef,
        0x80,0xe1,1, 0x88,0x4d,0xee, 0x24,1, 0x88,0x45,0xed});
    const auto update_entry = sampler_resume - 558;
    put(update_entry, receiver_setup);
    const auto getter_return = update_entry + receiver_setup.size() + 5;
    put(getter_return, std::to_array<uint8_t>({0x48,0x89,0x45,0xe0}));
    put_call(getter_return, getter);
    put_rip(getter, 0x8b, root_slot);
    put(getter + 7, std::to_array<uint8_t>({0x48,0x05,0x38,1,0,0,0xc3}));

    constexpr auto intermediary_entry = std::to_array<uint8_t>({
        0x55,0x48,0x89,0xe5,0x48,0x83,0xec,0x10});
    const auto intermediary = target_parent - 31;
    put(intermediary, intermediary_entry);
    const auto dcb_getter_return = intermediary + intermediary_entry.size() + 5;
    put(dcb_getter_return, std::to_array<uint8_t>({
        0x48,0x89,0x45,0xf8,0x48,0x8b,0x7d,0xf8,0xbe,4,0,0,0}));
    put_call(dcb_getter_return, dcb_getter);
    put_rip(dcb_getter, 0x8d, dcb - 0x48);
    put(dcb_getter + 7, std::to_array<uint8_t>({0x48,0x83,0xc0,0x48,0xc3}));
    put_call(target_parent, wrapper);
    put_call(ordinary_parent, wrapper);

    put(copy_return, std::to_array<uint8_t>({
        0x44,0x29,0x73,0x48, 0x44,0x89,0xf6, 0x48,0x8b,0x7b,0x30}));
    put_call(add_return, wrapper);

    const auto make_main = [&](bool ambiguous, bool mismatched_callers, bool wrong_parent = false) {
        MainCall main{};
        constexpr uint64_t state_sp = bias + 0x70000, target_sp = bias + 0x71000, direct_sp = bias + 0x72000;
        append_prim_update(main.prim_update, bias, state_sp, PrimitiveCaller::state);
        append_prim_update(main.target_topology, bias, target_sp, PrimitiveCaller::target);
        append_prim_update(main.direct_topology, bias, direct_sp, PrimitiveCaller::direct);
        append_uc_update(main.update_calls, bias, main.target_topology.front().rsp,
                         main.target_topology.front().callers->parent_resume);
        append_uc_update(main.update_calls, bias, main.direct_topology.front().rsp,
                         main.direct_topology.front().callers->parent_resume);
        if (ambiguous)
            append_uc_update(main.update_calls, bias, main.target_topology.front().rsp,
                             main.target_topology.front().callers->parent_resume);
        if (mismatched_callers)
            main.update_calls[1].callers->resume += 8;
        if (wrong_parent)
            main.update_calls[0].callers->parent = main.target_topology.front().callers->parent + 8;
        main.post_pixel_surface_sync = PostPixelSurfaceSyncSite{{}, 0, 0, sampler};
        return main;
    };
    const auto register_main = [&](MainCall& main, std::span<const uint8_t> bytes) {
        SyncSites sites(bias, dcb, [](auto, auto trap, auto) { return trap; });
        sites.register_post_sampler_uc(main, bytes, root_slot);
    };

    auto valid = make_main(false, false);
    register_main(valid, text);
    if (!valid.post_sampler_uc || valid.post_sampler_uc->copy.return_pc != copy_return ||
        valid.post_sampler_uc->add.return_pc != add_return ||
        valid.post_sampler_uc->copy.callers->resume != valid.post_sampler_uc->add.callers->resume ||
        valid.post_sampler_uc->profile.intermediary != intermediary)
        throw std::runtime_error("real live adapter failed valid generated registration");

    auto ambiguous = make_main(true, false);
    register_main(ambiguous, text);
    if (ambiguous.post_sampler_uc) throw std::runtime_error("ambiguous target UC metadata was registered");

    auto mismatched = make_main(false, true);
    register_main(mismatched, text);
    if (mismatched.post_sampler_uc) throw std::runtime_error("mismatched saved caller identity was registered");

    auto wrong_parent = make_main(false, false, true);
    register_main(wrong_parent, text);
    if (wrong_parent.post_sampler_uc) throw std::runtime_error("wrong target prototype parent was registered");

    auto malformed_text = text;
    malformed_text[copy_return - bias + 4] ^= 1;
    auto invalid = make_main(false, false);
    register_main(invalid, malformed_text);
    if (invalid.post_sampler_uc) throw std::runtime_error("invalid instruction qualification was registered");
}
