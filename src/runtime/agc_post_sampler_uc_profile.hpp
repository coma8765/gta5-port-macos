#pragma once
#include "runtime/agc_sampler_site.hpp"

namespace ps5::runtime {
struct PostSamplerUcProfile {
    uint64_t call_pc, call_return, intermediary, intermediary_return, wrapper;
    uint64_t copy_return, add_return, published_root_slot, dcb;
    static constexpr uint64_t receiver_offset = 0x138, member_offset = PostSamplerEdges::first_member;
};

// Qualify this one sequence against immutable executable text. Runtime still
// has to check the actual receiver and member before the indirect call runs.
inline std::optional<PostSamplerUcProfile> verify_post_sampler_uc_profile(
        std::span<const uint8_t> text, uint64_t base, const IndexedSamplerSite& sampler,
        uint64_t published_root_slot, uint64_t dcb, uint64_t intermediary_return,
        uint64_t ordinary_wrapper_return, uint64_t copy_return, uint64_t add_return) {
    if (text.size() > UINT64_MAX - base || !published_root_slot || !dcb) return {};
    const auto end = base + text.size();
    const auto bytes = [&](uint64_t address, size_t size) -> std::span<const uint8_t> {
        if (address < base || address >= end || size > end - address) return {};
        return text.subspan(address - base, size);
    };
    const auto matches = [&](uint64_t address, const auto& expected) {
        return std::ranges::equal(bytes(address, expected.size()), expected);
    };
    const auto target = [&](uint64_t next) -> std::optional<uint64_t> {
        if (next < base || next - base < 5) return {};
        const auto op = bytes(next - 5, 5);
        if (op.empty()) return {};
        return relative_call_target(base, end, next, {op[0], op[1], op[2], op[3], op[4]});
    };
    const auto rip_address = [&](uint64_t pc, uint8_t opcode) -> std::optional<uint64_t> {
        const auto op = bytes(pc, 7);
        if (op.empty() || op[0] != 0x48 || op[1] != opcode || op[2] != 0x05) return {};
        const int64_t delta = std::bit_cast<int32_t>(std::array{op[3], op[4], op[5], op[6]});
        const auto next = pc + op.size();
        if (delta < 0 ? uint64_t(-delta) > next : uint64_t(delta) > UINT64_MAX - next) return {};
        return next + delta;
    };

    const auto edges = verify_post_sampler_edges(text, base, sampler.resume);
    if (!edges || !sampler.next_edges || edges->first != sampler.next_edges->first ||
        sampler.resume < base || sampler.resume - base < 558) return {};
    const auto update_entry = sampler.resume - 558;
    constexpr auto receiver_setup = std::to_array<uint8_t>({
        0x55, 0x48,0x89,0xe5, 0x48,0x83,0xec,0x40,
        0x44,0x88,0xc0,                    // mov al, r8b
        0x48,0x89,0x7d,0xf8, 0x48,0x89,0x75,0xf0, 0x88,0x55,0xef,
        0x80,0xe1,1, 0x88,0x4d,0xee,      // mask and save cl
        0x24,1, 0x88,0x45,0xed,           // mask and save al
    });
    constexpr auto save_receiver = std::to_array<uint8_t>({0x48,0x89,0x45,0xe0});
    static_assert(receiver_setup.size() == 33);
    const auto getter_return = update_entry + receiver_setup.size() + 5;
    if (!matches(update_entry, receiver_setup) || !matches(getter_return, save_receiver)) return {};
    const auto getter = target(getter_return);
    if (!getter || rip_address(*getter, 0x8b) != published_root_slot) return {};
    constexpr auto receiver_add_rax = std::to_array<uint8_t>({0x48,0x05,0x38,1,0,0,0xc3});
    constexpr auto receiver_add_modrm = std::to_array<uint8_t>({0x48,0x81,0xc0,0x38,1,0,0,0xc3});
    if (!matches(*getter + 7, receiver_add_rax) && !matches(*getter + 7, receiver_add_modrm)) return {};

    // The registered target path qualifies the intermediary. The ordinary
    // direct path gives an independent reference for the wrapper destination.
    if (intermediary_return < base || intermediary_return - base < 31 ||
        intermediary_return >= end) return {};
    const auto intermediary = intermediary_return - 31;
    constexpr auto intermediary_entry = std::to_array<uint8_t>({
        0x55, 0x48,0x89,0xe5, 0x48,0x83,0xec,0x10,
    });
    constexpr auto topology_call = std::to_array<uint8_t>({
        0x48,0x89,0x45,0xf8, 0x48,0x8b,0x7d,0xf8,
        0xbe,4,0,0,0,                     // mov esi, 4
    });
    const auto dcb_getter_return = intermediary + intermediary_entry.size() + 5;
    if (!matches(intermediary, intermediary_entry) || !matches(dcb_getter_return, topology_call)) return {};
    const auto dcb_getter = target(dcb_getter_return);
    if (!dcb_getter) return {};
    const auto dcb_base = rip_address(*dcb_getter, 0x8d);
    constexpr auto dcb_add = std::to_array<uint8_t>({0x48,0x83,0xc0,0x48,0xc3});
    if (!dcb_base || *dcb_base > UINT64_MAX - 0x48 || *dcb_base + 0x48 != dcb ||
        !matches(*dcb_getter + 7, dcb_add)) return {};
    const auto wrapper = target(ordinary_wrapper_return);
    if (!wrapper || target(intermediary_return) != wrapper) return {};

    constexpr auto publication_setup = std::to_array<uint8_t>({
        0x44,0x29,0x73,0x48,              // sub [rbx+0x48], r14d
        0x44,0x89,0xf6,                   // mov esi, r14d
        0x48,0x8b,0x7b,0x30,              // mov rdi, [rbx+0x30]
    });
    // The registered continuation follows a direct CALL without an
    // intervening call. Runtime still verifies the actual import binding.
    if (add_return < copy_return || add_return - copy_return != publication_setup.size() + 5 ||
        !matches(copy_return, publication_setup) || !target(add_return)) return {};

    return PostSamplerUcProfile{edges->first - 6, edges->first, intermediary, intermediary_return,
                                *wrapper, copy_return, add_return, published_root_slot, dcb};
}
}
