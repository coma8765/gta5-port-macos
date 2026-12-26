#pragma once

#include "gpu/depth_pass.hpp"
#include "gpu/indexed_queue.hpp"
#include "gpu/indexed_surface.hpp"

namespace ps5::gpu {
// AnyPS5 7251c7a8 State.cpp DecodeColorMetadataPass selects mode 2
// before shader execution. Only a lone, single-sample BGRA CMASK fast
// clear elimination on the final indexed target is supported here.
inline std::vector<Packet> indexed_display_metadata_pass(
    Submission call, const IndexedDrawStep& draw, std::optional<IndexedTiledBgraTarget>& output) {
    auto [packets,cx,offset] = maintenance_pass(call,0x2e);
    // The child starts with a push-and-clear context.
    if (cx[0x202] != 0xcc0020 || cx[0x8e] != 15 || cx[0x80] || cx[0x2f8] ||
        (cx[0x200] & 15) || (cx[0] & 15) || cx[0x10] || cx[0x11])
        throw Error{"unsupported_display_metadata",offset};
    const auto child = indexed_tiled_bgra_target_from_cx([&](Word reg) -> std::optional<Word> {
        if (cx.contains(reg)) return cx.at(reg);
        return {};
    });
    const auto final = indexed_tiled_bgra_target_from_cx([&](Word reg) {
        return register_value(draw.registers,0xa000+reg);
    });
    if (!child.cmask || child.color.address != final.color.address || child.color.width != final.color.width ||
        child.color.height != final.color.height || child.cmask != final.cmask)
        throw Error{"invalid_display_metadata_target",offset};
    output = child;
    return packets;
}

// Draw.cpp RunColorMetadataPass materializes any pending CMASK clear.
// No additional writes are required only if the journal already publishes
// this display in full, with every CMASK code expanded.
inline void validate_indexed_display_metadata(const IndexedTiledBgraTarget& target, Address display,
                                              std::span<const Resource> writes) {
    bool color = false, mask = false;
    const Error invalid{"unproven_display_metadata",0,display,target.color.size};
    if (display != target.color.address || !target.cmask || !target.cmask_bytes) throw invalid;
    for (const auto& r : writes) {
        if (r.address == display) {
            if (color || r.bytes.size() != target.color.size) throw invalid;
            color = true;
        } else if (r.address == target.cmask) {
            if (mask || r.bytes.size() != target.cmask_bytes ||
                !std::ranges::all_of(r.bytes, [](auto v) { return v == 0xff; })) throw invalid;
            mask = true;
        }
    }
    if (!color || !mask) throw invalid;
}
} // namespace ps5::gpu
