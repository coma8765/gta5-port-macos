#pragma once
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/tiled.hpp"

namespace ps5::gpu {
// Pass the profile resolved from this same draw. Alpha reads s0, s8
// and s16 with one sampler at s24. Other supported fragment profiles
// read s0 with a sampler at s8. Inactive slots are never inspected.
inline std::size_t draw_surface_count(fragment_resource::Profile profile) {
    using enum fragment_resource::Profile;
    switch (profile) {
    case alpha_composite: return 3;
    case interpolated: case masked: case modulated: case procedural: case color:
    case horizontal_filter: case vertical_filter: return 1;
    default: throw Error{"unsupported_fragment_profile", 0};
    }
}

using DrawSurfaces = std::array<std::optional<TiledSurface>, 3>;

// The diagnostic overload visits every active slot even on malformed
// input. Any reported error invalidates the result for dependency tracking.
template<class ReportError>
DrawSurfaces draw_surfaces(const CommandEvent& draw, fragment_resource::Profile profile,
                           ReportError report_error) {
    const auto count = draw_surface_count(profile);
    DrawSurfaces result{};
    for (Word slot = 0; slot < count; ++slot) {
        try {
            constexpr Word first = 0x2c0c;
            std::array<Word,8> image;
            std::array<Word,4> sampler;
            for (Word i = 0; i < image.size(); ++i)
                image[i] = draw.require(first + 8*slot + i);
            for (Word i = 0; i < sampler.size(); ++i)
                sampler[i] = draw.require(first + 8*count + i);
            if (!unbound_image(image, sampler)) result[slot] = tiled_image(image, sampler);
        } catch (const Error& e) {
            report_error(slot, e);
        }
    }
    return result;
}

inline DrawSurfaces draw_surfaces(const CommandEvent& draw, fragment_resource::Profile profile) {
    return draw_surfaces(draw, profile, [](Word, const Error& e) { throw e; });
}
}
