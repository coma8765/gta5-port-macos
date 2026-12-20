#pragma once

#include "gpu/metal/fill_renderer.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "gpu/surface_history.hpp"

#include <functional>
#include <map>

namespace ps5::runtime::live_profile { class RealtimeProgression; }

namespace ps5::gpu::metal {

// Borrow only the generic decode made at admission. The submitter owns
// both immutable objects until synchronous retirement of this same ticket.
class AdmittedFrame {
    friend class ps5::runtime::live_profile::RealtimeProgression;
    const SubmissionCapture& capture;
    const FrameCommands& frame;
    AdmittedFrame(const SubmissionCapture& input, const FrameCommands& decoded)
        : capture(input), frame(decoded) {}
public:
    AdmittedFrame(const AdmittedFrame&) = delete;
    const FrameCommands& for_capture(const SubmissionCapture& input) const {
        if (&input != &capture) throw Error{"foreign_admitted_frame", 0};
        return frame;
    }
};

struct ReplayRegistration {
    Word handle, slot;
    Address address;
    Word width, height, row_bytes;
};

inline constexpr size_t ordered_image_slots = 6;
using SampledSurfaces = std::array<std::optional<TiledSurface>, ordered_image_slots>;

struct OrderedReplayDraw {
    CommandEvent packet;
    TiledSurface target;
    SampledSurfaces sampled;
    SurfaceVersions<ordered_image_slots> versions;
};

struct OrderedReplayFills {
    size_t first, count, prior_draws;
    std::map<Address, size_t> last_step;
};

struct OrderedFrameReplay {
    FillBatch fills;
    Word reset_state;
    FlipRequest flip;
    TiledSurface flip_target;
    SurfaceState flip_writer;
    std::map<Address, TiledSurface> textures;
    std::map<Address, SurfaceState> final_writers;
    std::vector<SyncEvent> memory_writes;
    std::vector<OrderedReplayDraw> draws;
    std::vector<OrderedReplayFills> groups;
    ReplayWrites writes;
    bool complete{};

    using SampleResolver = std::function<SampledSurfaces(const CommandEvent&, size_t, const FillBatch&, const ReplayWrites&)>;
    OrderedFrameReplay(const SubmissionCapture&, ReplayRegistration, const SampleResolver&, size_t diagnostic_prefix = 0,
                       std::span<const TiledSurface> initial = {}, const AdmittedFrame* = nullptr);

private:
    // FillBatch validates and reduces this same submission before planning.
    OrderedFrameReplay(const SubmissionCapture&, ReplayRegistration, const SampleResolver&, size_t diagnostic_prefix,
                       std::span<const TiledSurface>, FrameCommands, const FrameCommands*);
};

}
