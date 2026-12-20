#pragma once

#include "gpu/metal/fill_renderer.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "gpu/surface_history.hpp"

#include <functional>
#include <map>

namespace ps5::gpu::metal {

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
                       std::span<const TiledSurface> initial = {});

private:
    // FillBatch validates and reduces this same submission before planning.
    OrderedFrameReplay(const SubmissionCapture&, ReplayRegistration, const SampleResolver&, size_t diagnostic_prefix,
                       std::span<const TiledSurface>, FrameCommands);
};

}
