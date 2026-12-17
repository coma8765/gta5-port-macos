#pragma once

#include "runtime/agc_post_sampler_uc_profile.hpp"
#include "runtime/agc_post_sampler_uc_origin.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Generated-only evidence for the static post-sampler UC producer contract.
// These bytes and addresses are synthetic; no game image or proprietary code
// is used. The caller/import-binding checks remain the session's obligation.
inline void test_post_sampler_uc_proof() {
    using namespace ps5;
    using namespace ps5::runtime;

    constexpr uint64_t base = 0x100000, text_size = 0x1200;
    constexpr uint64_t sampler_offset = 0x300, ordinary_offset = 0x500;
    constexpr uint64_t edge_target = base + 0x700;
    constexpr uint64_t getter = base + 0x180, dcb_getter = base + 0x1c0;
    constexpr uint64_t wrapper = base + 0x1e0;
    constexpr uint64_t published_root_slot = base + 0x900;
    constexpr uint64_t dcb = base + 0x980;
    constexpr uint64_t copy_return = base + 0xc00;
    constexpr uint64_t intermediary_return = base + 0xa00;
    constexpr uint64_t ordinary_wrapper_return = base + 0xb00;

    std::vector<uint8_t> text(text_size);
    const auto put = [&](uint64_t address, std::span<const uint8_t> bytes) {
        if (address < base || address - base > text.size() || bytes.size() > text.size() - (address - base))
            throw std::runtime_error("generated post-sampler write out of bounds");
        std::ranges::copy(bytes, text.begin() + (address - base));
    };
    const auto put_call = [&](uint64_t next, uint64_t target) {
        if (target > INT64_MAX || next > INT64_MAX) throw std::runtime_error("bad generated call target");
        const auto delta = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        if (delta < INT32_MIN || delta > INT32_MAX) throw std::runtime_error("generated call out of range");
        const auto bytes = std::array<uint8_t, 5>{0xe8,
            std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta))[0],
            std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta))[1],
            std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta))[2],
            std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta))[3]};
        put(next - bytes.size(), bytes);
    };
    const auto put_rip = [&](uint64_t pc, uint8_t opcode, uint64_t target) {
        const auto next = pc + 7;
        const auto delta = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        if (delta < INT32_MIN || delta > INT32_MAX) throw std::runtime_error("generated RIP target out of range");
        const auto encoded = std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(delta));
        put(pc, std::array<uint8_t, 7>{0x48, opcode, 0x05, encoded[0], encoded[1], encoded[2], encoded[3]});
    };

    constexpr auto preparation = std::to_array<uint8_t>({
        0x48,0x8b,0x7d,0xe0, 0x48,0x8b,0x45,0xf8, 0x48,0x8b,0x55,0xf8,
        0xb9,1,0,0,0, 0x2b,0x8a,0x28,0x07,0,0, 0x48,0x63,0xc9,
        0x48,0x8b,0x94,0xc8,0x08,0x07,0,0, 0x31,0xf6, 0xb9,1,0,0,0});
    constexpr auto edges = std::to_array<uint8_t>({
        0x48,0x8b,0x45,0xe0, 0xff,0x90,0xb8,0,0,0,
        0x48,0x8b,0x45,0xe0, 0x48,0x8b,0x40,0x58, 0x48,0x8b,0x4d,0xf8,
        0x48,0x8b,0x55,0xf8, 0x48,0x63,0x92,0x2c,0x07,0,0,
        0x48,0x8b,0xbc,0xd1,0x50,0x07,0,0, 0xff,0xd0});
    const auto surface_return = base + sampler_offset - preparation.size() - 5;
    put(surface_return, preparation);
    put(base + sampler_offset, edges);
    // The edge bytes begin at the sampler resume; the indexed-site call ends
    // immediately before them.
    put_call(base + sampler_offset, edge_target);
    put_call(base + ordinary_offset + 5, edge_target);

    const auto sampler = verify_indexed_sampler_site(text, base, surface_return,
        base + ordinary_offset + 5, 0x800);
    if (!sampler || !sampler->next_edges) throw std::runtime_error("generated sampler site did not decode");

    constexpr auto receiver_setup = std::to_array<uint8_t>({
        0x55,0x48,0x89,0xe5, 0x48,0x83,0xec,0x40, 0x44,0x88,0xc0,
        0x48,0x89,0x7d,0xf8, 0x48,0x89,0x75,0xf0, 0x88,0x55,0xef,
        0x80,0xe1,1, 0x88,0x4d,0xee, 0x24,1, 0x88,0x45,0xed});
    const auto update_entry = sampler->resume - 558;
    put(update_entry, receiver_setup);
    const auto getter_return = update_entry + receiver_setup.size() + 5;
    put(getter_return, std::to_array<uint8_t>({0x48,0x89,0x45,0xe0}));
    put_call(getter_return, getter);
    put_rip(getter, 0x8b, published_root_slot);
    put(getter + 7, std::to_array<uint8_t>({0x48,0x05,0x38,1,0,0,0xc3}));

    constexpr auto intermediary_entry = std::to_array<uint8_t>({0x55,0x48,0x89,0xe5,0x48,0x83,0xec,0x10});
    const auto intermediary = intermediary_return - 31;
    put(intermediary, intermediary_entry);
    const auto dcb_getter_return = intermediary + intermediary_entry.size() + 5;
    put(dcb_getter_return, std::to_array<uint8_t>({
        0x48,0x89,0x45,0xf8,0x48,0x8b,0x7d,0xf8,0xbe,4,0,0,0}));
    put_call(dcb_getter_return, dcb_getter);
    put_rip(dcb_getter, 0x8d, dcb - 0x48);
    put(dcb_getter + 7, std::to_array<uint8_t>({0x48,0x83,0xc0,0x48,0xc3}));
    put_call(intermediary_return, wrapper);
    put_call(ordinary_wrapper_return, wrapper);

    constexpr auto publication_setup = std::to_array<uint8_t>({
        0x44,0x29,0x73,0x48, 0x44,0x89,0xf6, 0x48,0x8b,0x7b,0x30});
    put(copy_return, publication_setup);
    const auto add_return = copy_return + publication_setup.size() + 5;
    put_call(add_return, wrapper);

    const auto profile = verify_post_sampler_uc_profile(text, base, *sampler, published_root_slot, dcb,
        intermediary_return, ordinary_wrapper_return, copy_return, add_return);
    if (!profile || profile->call_pc != sampler->resume + 4 || profile->intermediary != intermediary)
        throw std::runtime_error("valid generated post-sampler profile rejected");

    auto expect_profile_rejected = [&](auto mutate, std::string_view reason) {
        auto changed = text;
        mutate(changed);
        const auto result = verify_post_sampler_uc_profile(changed, base, *sampler, published_root_slot, dcb,
            intermediary_return, ordinary_wrapper_return, copy_return, add_return);
        if (result) throw std::runtime_error(std::string("profile accepted ") + std::string(reason));
    };
    expect_profile_rejected([&](auto& changed) { changed[intermediary_return - 5 - base + 1] ^= 1; }, "changed intermediary call destination");
    expect_profile_rejected([&](auto& changed) { changed[getter + 1 - base] ^= 1; }, "changed receiver-root setup");
    expect_profile_rejected([&](auto& changed) { changed[copy_return + 4 - base] ^= 1; }, "changed publication setup");
    expect_profile_rejected([&](auto& changed) { changed[copy_return + 1 - base] = 0x2b; },
                            "register-destination publication form");
    if (verify_post_sampler_uc_profile(std::span<const uint8_t>(text).first(add_return - base), base, *sampler,
            published_root_slot, dcb, intermediary_return, ordinary_wrapper_return, copy_return, add_return) ||
        verify_post_sampler_uc_profile(text, UINT64_MAX - 3, *sampler, published_root_slot, dcb,
            intermediary_return, ordinary_wrapper_return, copy_return, add_return) ||
        verify_post_sampler_uc_profile(text, base, *sampler, 0, dcb, intermediary_return,
            ordinary_wrapper_return, copy_return, add_return))
        throw std::runtime_error("profile accepted invalid source bounds or overflow");

    const uint64_t update = 0x600000, root = published_root_slot + 0x40, receiver = root + profile->receiver_offset;
    const CommandAllocation allocation{dcb, base, 7, base + text_size, base + 0x1000};
    const cpu::Registers capture_args{.rip = profile->call_pc, .rsp = update - 0x40, .rax = receiver, .rbp = update};
    std::map<uint64_t, uint64_t> words{{update + 8, 0x610000}, {published_root_slot, root},
        {update - 0x20, receiver}, {receiver + profile->member_offset, profile->intermediary}};
    const auto word = [&](uint64_t address) { return words.at(address); };
    const auto pin = PostSamplerUcPin::capture(*profile, capture_args, allocation, update, words.at(update + 8),
        root, 0x620000, word);
    if (!pin || pin->receiver != receiver || pin->target != profile->intermediary ||
        pin->origin.allocation != allocation || pin->origin.invocation != update)
        throw std::runtime_error("valid generated post-sampler pin rejected");

    auto expect_capture_rejected = [&](auto args, CommandAllocation current, uint64_t captured_root,
                                       uint64_t layout, std::string_view reason) {
        if (PostSamplerUcPin::capture(*profile, args, current, update, words.at(update + 8), captured_root, layout, word))
            throw std::runtime_error(std::string("capture accepted ") + std::string(reason));
    };
    auto wrong_receiver = capture_args; wrong_receiver.rax ^= 8;
    expect_capture_rejected(wrong_receiver, allocation, root, 0x620000, "wrong receiver");
    auto wrong_pc = capture_args; wrong_pc.rip++;
    expect_capture_rejected(wrong_pc, allocation, root, 0x620000, "wrong call PC");
    auto wrong_generation = allocation; wrong_generation.generation = 0;
    expect_capture_rejected(capture_args, wrong_generation, root, 0x620000, "missing allocation generation");
    auto wrong_descriptor = allocation; ++wrong_descriptor.descriptor;
    expect_capture_rejected(capture_args, wrong_descriptor, root, 0x620000, "wrong allocation descriptor");
    expect_capture_rejected(capture_args, allocation, root, 0, "missing layout");
    auto wrong_member = words; wrong_member[receiver + profile->member_offset] = wrapper;
    const auto wrong_member_word = [&](uint64_t address) { return wrong_member.at(address); };
    if (PostSamplerUcPin::capture(*profile, capture_args, allocation, update, words.at(update + 8), root, 0x620000,
            wrong_member_word))
        throw std::runtime_error("capture accepted wrong member");

    const uint64_t producer = update - 0x70, intermediary_frame = update - 0x50;
    const uint64_t match_sp = producer - 0x1a8;
    cpu::Registers match_args{.rsp = match_sp, .rbp = match_sp + 0x38};
    words[match_args.rbp] = producer; words[match_args.rbp + 8] = ordinary_wrapper_return;
    words[producer] = intermediary_frame; words[producer + 8] = profile->intermediary_return;
    words[intermediary_frame] = pin->origin.invocation; words[intermediary_frame + 8] = profile->call_return;
    words[pin->origin.invocation + 8] = words.at(update + 8);
    words[pin->origin.invocation - 0x20] = receiver;
    if (!pin->matches(*profile, match_args, ordinary_wrapper_return, words.at(update + 8), word))
        throw std::runtime_error("valid generated post-sampler frame chain rejected");
    auto expect_match_rejected = [&](auto args, uint64_t wrapper_return, std::string_view reason) {
        if (pin->matches(*profile, args, wrapper_return, words.at(update + 8), word))
            throw std::runtime_error(std::string("pin accepted ") + std::string(reason));
    };
    auto wrong_frame = match_args; wrong_frame.rbp++;
    expect_match_rejected(wrong_frame, ordinary_wrapper_return, "wrong producer frame");
    expect_match_rejected(match_args, profile->wrapper, "callee entry used as wrapper return");
    expect_match_rejected(match_args, ordinary_wrapper_return + 1, "wrong wrapper return");
    words[intermediary_frame + 8] ^= 8;
    expect_match_rejected(match_args, ordinary_wrapper_return, "wrong intermediary link");
    words[intermediary_frame + 8] ^= 8;
    words[pin->origin.invocation - 0x20] ^= 8;
    expect_match_rejected(match_args, ordinary_wrapper_return, "wrong anchored receiver");
}
