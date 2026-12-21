#pragma once

#include "scoped_append.hpp"
#include "scoped_patch.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {
// Generated NIDs for the unversioned sceAgcBranchPatchSetThenTarget,
// sceAgcBranchPatchSetElseTarget, sceAgcJumpPatchSetTarget and sceAgcDcbSetIndexSize.
inline constexpr std::array<std::string_view, 4> scoped_target_nids{
    "xb8VgcXQhvI", "QmfvaYpsOcI", "2BS4EtAaF28", "GIIW2J37e70"
};

// AnyPS5 7251c7a8 libSceAgc/Patch/src/{Branch,Jump}.cpp and
// DcbDraw/src/IndexBuffer.cpp. Encode the GPU target without following it.
inline uint64_t scoped_targets(cpu::Engine& engine, std::string_view nid, const cpu::Registers& r,
                               ScopedStackBounds stack = {}) {
    const auto& [then_target, else_target, jump, index_size] = scoped_target_nids;
    if (nid == index_size) {
        const auto control = 0x400u | (uint32_t(r.rsi) & 3u) | ((uint32_t(r.rdx) & 3u) << 6);
        return scoped_append(engine, r, std::array<uint32_t, 3>{0xc0017a00, 0x20000243, control}, stack);
    }

    auto patch = [&](const auto& packet, size_t field, uint32_t header) {
        if (packet[0] != header) throw std::runtime_error("invalid_agc_target_packet");
        const auto count = uint32_t(r.rdx);
        if (!r.rsi || (r.rsi & 3) || count > 0xfffff)
            throw std::runtime_error("invalid_agc_patch_target");
        // Keep every control bit above the 20-bit size. The three target
        // words are one checked write, leaving the opposite arm untouched.
        return patch_detail::store(engine, r.rdi + field * 4, std::array<uint32_t, 3>{
            uint32_t(r.rsi), uint32_t(r.rsi >> 32), (packet[field + 2] & ~0xfffffu) | count});
    };
    if (nid == jump)
        return patch(patch_detail::read<4>(engine, r.rdi), 1, 0xc0023f00);
    if (nid == then_target || nid == else_target)
        return patch(patch_detail::read<14>(engine, r.rdi), nid == then_target ? 8 : 11, 0xc00c3f00);
    throw std::runtime_error("unsupported_scoped_targets");
}
}
