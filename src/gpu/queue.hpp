#pragma once
#include "gpu/shader/pair.hpp"

namespace ps5::gpu {
struct Frame {
    Triangle draw;
    ShaderPair shaders;
    uint64_t texture_version;
};

// Synthetic single-owner queue. Keep one decoded snapshot for texture reuse.
// Fences strictly increase within the queue, including after discard.
class FrameQueue {
    enum class Stage { idle, submitted, completed, flipped };
    Stage stage = Stage::idle;
    Frame frame{};
    Word completed{}, flipped{}, shown{};

    void require_pending(Word fence, const char* mismatch) const;

public:
    // The returned reference is stable until the next accepted submission.
    const Frame& submit(Submission input, std::span<const Word> vertex,
                        std::span<const Word> fragment);
    void complete(Word fence);
    void flip(Word fence);
    void presented(Word fence);
    void discard(Word fence); // Failure or headless retirement, no display credit.

    Word last_completed() const { return completed; }
    Word last_flipped() const { return flipped; }
    Word last_presented() const { return shown; }
};
}
