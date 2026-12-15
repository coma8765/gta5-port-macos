#pragma once
#include "macos/runtime_worker.hpp"

namespace ps5::macos {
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
