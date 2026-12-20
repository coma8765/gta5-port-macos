#pragma once
#include "macos/runtime_worker.hpp"

namespace ps5::macos {
// Use only with a submission-bound registration and the owner's current generation.
// ObservedBatch can return only the final attachment, even if an earlier
// draw is a valid candidate for a renderer with selectable output.
inline DisplayWriter verify_display_target(const gpu::SubmissionCapture& capture,
                                           const DisplayRegistration& registration,
                                           uint64_t current_generation, bool generated) {
    if (capture.origin != (generated ? gpu::Origin::generated : gpu::Origin::live))
        throw gpu::Error{"runtime_origin", 0};
    auto writer = registered_display_writer(capture, registration, current_generation);
    if (!writer.final_attachment) throw gpu::Error{"runtime_flip_target", writer.flip.offset};
    return writer;
}

// The renderer returns its last attachment. A valid command stream may
// still end on an offscreen target unrelated to the requested flip.
inline void verify_display_target(const gpu::SubmissionCapture& capture,
                                  std::array<uint64_t,2> addresses, bool generated) {
    if (capture.origin != (generated ? gpu::Origin::generated : gpu::Origin::live))
        throw gpu::Error{"runtime_origin", 0};
    gpu::FlipRequest flip{};
    auto target = final_draw_target(capture, flip);
    if (flip.buffer >= addresses.size() || addresses[flip.buffer] != target.address)
        throw gpu::Error{"runtime_flip_target", flip.offset};
    if (!generated && (target.width != 3840 || target.height != 2160))
        throw gpu::Error{"runtime_video_extent", flip.offset};
}
}
