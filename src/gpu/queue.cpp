#include "gpu/queue.hpp"

namespace ps5::gpu {
const Frame& FrameQueue::submit(Submission input, std::span<const Word> vertex,
                                std::span<const Word> fragment) {
    if (stage != Stage::idle) throw Error{"queue_busy", 0, 0, 0, "queue"};
    const auto draw = decode_triangle(input);
    if (draw.fence <= frame.draw.fence)
        throw Error{"stale_fence", draw.fence_offset + 1, 0, 0, "packet", draw.fence};

    const auto shaders = translate_pair(vertex, fragment);
    if (!frame.texture_version || draw.texture_address != frame.draw.texture_address ||
        draw.texture != frame.draw.texture)
        ++frame.texture_version;
    frame.draw = draw;
    frame.shaders = shaders;
    stage = Stage::submitted;
    return frame;
}

void FrameQueue::require_pending(Word fence, const char* mismatch) const {
    if (stage == Stage::idle) throw Error{"no_pending_frame", 0};
    if (fence != frame.draw.fence) throw Error{mismatch, frame.draw.fence_offset + 1};
}

void FrameQueue::complete(Word fence) {
    require_pending(fence, "completion_fence_mismatch");
    if (stage != Stage::submitted) throw Error{"duplicate_completion", frame.draw.fence_offset};
    completed = fence;
    stage = Stage::completed;
}

void FrameQueue::flip(Word fence) {
    require_pending(fence, "flip_fence_mismatch");
    if (stage != Stage::completed) throw Error{"unexpected_flip", frame.draw.fence_offset};
    flipped = fence;
    stage = Stage::flipped;
}

void FrameQueue::presented(Word fence) {
    require_pending(fence, "presentation_fence_mismatch");
    if (stage != Stage::flipped) throw Error{"unexpected_presentation", frame.draw.fence_offset};
    shown = fence;
    stage = Stage::idle;
}

void FrameQueue::discard(Word fence) {
    require_pending(fence, "discard_fence_mismatch");
    stage = Stage::idle;
}
}
