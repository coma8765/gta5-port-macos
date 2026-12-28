#pragma once

#include "gpu/tiled.hpp"
#include "services/video_buffers.hpp"

#include <ranges>

namespace ps5::runtime {
struct RegisteredAttachment {
    std::size_t draw_offset;
    gpu::TiledSurface surface;
};

// Bind the actual slot order to a submitted color attachment. This observes a
// draw request and does not establish a GPU write, completion or presentation.
inline RegisteredAttachment match_registered_attachment(
    const gpu::FrameCommands& frame, const services::VideoBuffers::Registration& registration) {
    const auto& flip = frame.flip;
    if (flip.handle != registration.handle || !registration.contains(flip.buffer) ||
        (frame.rendering_wait && (frame.rendering_wait->handle != registration.handle ||
                                  !registration.contains(frame.rendering_wait->index))))
        throw gpu::Error{"submission_registration_slot_mismatch", flip.offset};

    const auto attributes = std::bit_cast<std::array<uint32_t, 20>>(registration.attribute);
    // VideoOut validates the full attribute, including pitch and format.
    // RGBA8 and BGRA8 scanout interpret the same guest bytes differently
    // at presentation. Neither changes the tiled attachment's storage.
    const auto extent = registration.surface_size();
    if (attributes[1] != 0)
        throw gpu::Error{"submission_registration_linear_display", flip.offset};
    const auto expected = gpu::rgba_tiles(registration.address(flip.buffer), attributes[3], attributes[4]);
    for (const auto& event : frame.events | std::views::reverse) {
        const auto* draw = std::get_if<gpu::CommandEvent>(&event);
        if (!draw || draw->kind != gpu::CommandKind::draw ||
            draw->get(0xa318) != gpu::Word(expected.address >> 8) ||
            draw->get(0xa390) != gpu::Word(expected.address >> 40))
            continue;
        const auto actual = gpu::tiled_target(*draw);
        if (actual != expected || actual.size != extent)
            throw gpu::Error{"submission_registration_attachment_mismatch", draw->offset};
        return {draw->offset, actual};
    }
    throw gpu::Error{"submission_registration_attachment_missing", flip.offset, expected.address};
}
}
