#pragma once
#include "indexed_chain.hpp"
#include "offline_display.hpp"
#include "gpu/guest_surface_write.hpp"

namespace ps5::gpu {
// Scanout reads only active BGRA pixels. Tile padding and alpha do not
// count as evidence of a varied frame. No display bytes are modified.
inline bool read_indexed_display(const Resource& source, Word width, Word height,
                                 std::span<uint8_t> linear = {}) {
    const auto surface = rgba_tiles(source.address,width,height);
    if (source.bytes.size() != surface.size ||
        (!linear.empty() && linear.size() != size_t(width)*height*4))
        throw Error{"indexed_display_extent",0,source.address,source.bytes.size()};
    const auto* first = source.bytes.data();
    bool varied = false;
    for (Word y=0; y<height; ++y)
        for (Word x=0; x<width; ++x) {
            const auto* pixel = first + guest_surface_offset(surface,x,y);
            if (!varied && std::memcmp(first,pixel,3)) {
                varied = true;
                if (linear.empty()) return true;
            }
            if (!linear.empty()) std::memcpy(linear.data()+(size_t(y)*width+x)*4,pixel,4);
        }
    return varied;
}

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
    const IndexedDrawStep* base_draw = nullptr;
    for (const auto& segment : plan.segments) {
        exclude(segment.address,segment.words*4);
        for (const auto& step : segment.queue.steps) {
            const auto* draw = std::get_if<IndexedDrawStep>(&step);
            if (!draw || segment.offset+draw->indices.draw_offset < plan.wait->offset) continue;
            if (!base_draw) base_draw = draw;
            if (intermediate_indexed_target(plan,segment.offset + draw->indices.draw_offset,*base_draw,*draw)) {
                const auto target = indexed_attachment(*draw);
                exclude(target.color.address,target.color.bytes);
                if (target.keys.bytes) exclude(target.keys.address,target.keys.bytes);
                continue;
            }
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
    plan.check_guard_write(selected,bytes,plan.flip->offset);
    return selected;
}
}
