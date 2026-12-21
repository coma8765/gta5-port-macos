#pragma once
#include "gpu/submission.hpp"

#include <algorithm>
#include <map>

namespace ps5::gpu {
// Classify one complete graphics IB. The caller proves the branch is taken,
// that no context is already pushed and that no pixel program is inherited.
// Its queue must retain SH, UC and NUM_INSTANCES after the CX pop.
//
// AnyPS5 7251c7a8 Pm4.cpp ApplyContextState and QueueState.hpp save and
// reset only context registers. Use a local bank here so the caller's CX
// cannot change, even on rejection. All decisions require explicit writes.
inline std::vector<Resource> offline_depth(const SubmissionCapture& capture,
                                           std::span<const Word> child_words,
                                           bool no_pixel_shader) {
    if (!no_pixel_shader) throw Error{"unproven_depth_shader_state", 0, 0, 0, "packet"};
    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    const auto packets = inspect({child_words, snapshots});
    size_t index = 0;
    auto take = [&](Word header) -> const Packet& {
        if (index == packets.size())
            throw Error{"incomplete_depth_pass", child_words.size(), 0, 0, "packet"};
        const auto& p = packets[index++];
        if (child_words[p.offset] != header)
            throw Error{"unsupported_depth_packet", p.offset, 0, 0, "packet", child_words[p.offset]};
        return p;
    };
    auto padding = [&] {
        while (index < packets.size()) {
            const auto& p = packets[index];
            if ((child_words[p.offset] & 0xc000ffffu) != 0xc0001000) break;
            if (std::ranges::any_of(p.payload, [](Word w) { return w != 0; }))
                throw Error{"invalid_depth_padding", p.offset, 0, 0, "packet"};
            ++index;
        }
    };
    auto context = [&](Word header, Word operation) {
        const auto& p = take(header);
        if (p.payload[0] != operation ||
            std::ranges::any_of(p.payload.subspan(1), [](Word w) { return w != 0; }))
            throw Error{"invalid_depth_context", p.offset, 0, 0, "packet"};
    };
    auto table = [&](Word header) {
        const auto& p = take(header);
        std::map<Word, Word> values;
        for (size_t i = 0; i < p.pairs.size(); i += 2) {
            const auto reg = p.pairs[i];
            if (reg >= 0x400 || (p.opcode == 0x63 && reg != 0xc8 && reg != 0xc9 &&
                reg != 0x80 && reg != 0x8a && reg != 0x8b) ||
                (p.opcode == 0x64 && reg != 0x242 && reg != 0x24a && reg != 0x25b &&
                 reg != 0x25f && reg != 0x262))
                throw Error{"unsupported_depth_register", p.offset, reg, 4, "packet"};
            values[reg] = p.pairs[i+1];
        }
        return values;
    };

    context(0xc0031068, 3); // push and clear
    padding();
    const auto& event = take(0xc0004600);
    if (event.payload[0] != 0x2c) throw Error{"unsupported_depth_event", event.offset};
    const auto cx = table(0xc0039f00);
    const auto sh = table(0xc0036300);
    const auto uc = table(0xc0036400);
    const auto& instances = take(0xc0002f00);
    const auto& draw = take(0xc0012d00);
    if (instances.payload[0] != 1 || draw.payload[0] != 3 || draw.payload[1] != 2 ||
        !uc.contains(0x242) || uc.at(0x242) != 17 || !sh.contains(0xc8) || !sh.contains(0xc9) ||
        !(sh.at(0xc8) | sh.at(0xc9)) || sh.at(0xc9) > 255)
        throw Error{"unsupported_depth_draw", draw.offset, 0, 0, "packet"};
    context(0xc0011068, 2); // restore
    padding();
    if (index != packets.size())
        throw Error{"trailing_depth_packet", packets[index].offset, 0, 0, "packet"};

    auto read = [&](Word reg) {
        if (!cx.contains(reg)) throw Error{"missing_depth_register", draw.offset, reg, 4, "packet"};
        return cx.at(reg);
    };
    // State.cpp DecodeColorMetadataPass, DecodeDepthExpandPass and
    // DepthMaintenanceRejection: exclude CB metadata operations, DB copy,
    // resummarize, clears, out-of-place expansion and multisampling.
    if (read(0x000) != 0x60 || (read(0x200) & 0xc000000f) || (read(0x202) & 0x70) ||
        read(0x002) || (read(0x010) & 0x000f11ff) != 0x183 || (read(0x011) & 0x1ff) != 0x181)
        throw Error{"unsupported_depth_control", draw.offset, 0, 0, "packet"};
    auto plane = [&](Word lo) {
        const auto hi = read(lo + 8);
        const Address address = (Address(read(lo)) << 8) | (Address(hi) << 40);
        if (hi > 255 || !address || address % 65536)
            throw Error{"invalid_depth_plane", draw.offset, address, 0, "resource"};
        return address;
    };
    const auto depth = plane(0x012), stencil = plane(0x013);
    if (depth == stencil || depth != plane(0x014) || stencil != plane(0x015))
        throw Error{"unsupported_depth_destination", draw.offset, 0, 0, "packet"};

    // DepthSurface.cpp DepthRenderControlDrains excludes single-sample
    // surfaces. DrawPrecheck.cpp then returns DrawVerdict::Nothing with
    // disabled CB, no PS binding, and DB depth/stencil tests both off.
    // This establishes no writes, never an inferred HTILE or depth clear.
    return {};
}
}
