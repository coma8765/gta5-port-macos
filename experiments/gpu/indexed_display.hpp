#pragma once
#include "indexed_chain.hpp"
#include "offline_display.hpp"

namespace ps5::gpu {
// A registered address alone is insufficient. Verify the complete tiled
// extent and prohibit any access to the other display allocation.
inline Address indexed_display_address(const SubmissionCapture& capture,
        const IndexedSegments& plan, const OfflineDisplay& display) {
    display.validate();
    if (!plan.flip || !plan.wait || display.handle != plan.flip->handle ||
        plan.flip->buffer >= display.addresses.size() || display.mode || display.pitch || display.format)
        throw Error{"invalid_indexed_display",0};
    const auto selected = display.addresses[plan.flip->buffer];
    const auto bytes = display.allocation_size();
    auto exclude = [&](Address a, size_t size) {
        for (auto base : display.addresses)
            if (a < base ? base-a < size : a-base < bytes)
                throw Error{"indexed_display_alias",0,a,size};
    };
    for (const auto& segment : plan.segments) {
        exclude(segment.address,segment.words*4);
        for (const auto& step : segment.queue.steps) {
            const auto* draw = std::get_if<IndexedDrawStep>(&step);
            if (!draw || segment.offset+draw->indices.draw_offset < plan.wait->offset) continue;
            const auto layout = indexed_tiled_bgra_target_from_cx([&](Word reg) {
                return register_value(draw->registers,0xa000+reg);
            });
            if (layout.color.address != selected || layout.color.width != display.width ||
                layout.color.height != display.height || layout.color.size != bytes)
                throw Error{"indexed_display_extent",draw->indices.draw_offset};
        }
    }
    bool found = false;
    for (const auto& r : capture.resources) {
        if (!found && r.address == selected && r.bytes.size() == bytes) found = true;
        else exclude(r.address,r.bytes.size());
    }
    if (!found) throw Error{"missing_indexed_display",0,selected,bytes};
    return selected;
}
}
