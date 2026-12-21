#pragma once

#include "../gpu/realtime_shader_key.hpp"
#include <stdexcept>

namespace ps5::runtime::live_profile {

// Export input only. Preserve the original submission for replay and verification.
// Replace each cached DRAW_INDEX_AUTO with an equal-sized idempotent SET_SH_REG
// on the already-bound PS resource register. This preserves every packet address
// (including embedded sync labels), original register writes and resources.
inline gpu::SubmissionCapture project_shaders(const gpu::SubmissionCapture& source,
                                              std::span<const size_t> missing_ordinals) {
    if (missing_ordinals.empty() || missing_ordinals.size() > 128)
        throw std::invalid_argument("invalid_shader_projection_selection");
    gpu::validate_submission(source);
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& r : source.resources) snapshots.push_back({r.address, r.bytes});
    auto reduce = [&](const auto& capture) {
        return gpu::CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                                  capture.commands.address, gpu::FramePolicy::generic);
    };
    auto projected = source;
    auto& out = projected.commands.words;
    const auto& words = source.commands.words;

    std::vector<std::string> expected;
    {
        gpu::RealtimeShaderKeys keys(source, snapshots);
        size_t ordinal = 0, cursor = 0;
        const auto frame = reduce(source);
        for (const auto& event : frame.events) {
            const auto* draw = std::get_if<gpu::CommandEvent>(&event);
            if (!draw || draw->kind != gpu::CommandKind::draw) continue;
            const size_t offset = draw->offset;
            if (offset < cursor || offset > words.size() || words.size() - offset < 3 ||
                words[offset] != 0xc0012d00 || words[offset + 1] != draw->count || words[offset + 2] != 2)
                throw std::runtime_error("invalid_shader_projection_packet");
            if (expected.size() < missing_ordinals.size() && missing_ordinals[expected.size()] == ordinal) {
                expected.push_back(keys.key(*draw));
            } else {
                out[offset] = 0xc0017600;
                out[offset + 1] = 0xb;
                out[offset + 2] = draw->require(0x2c0b);
            }
            cursor = offset + 3;
            ++ordinal;
        }
        if (expected.size() != missing_ordinals.size())
            throw std::invalid_argument("invalid_shader_projection_selection");
    }
    gpu::validate_submission(projected);
    gpu::RealtimeShaderKeys keys(projected, snapshots);
    const auto frame = reduce(projected);
    size_t i = 0;
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<gpu::CommandEvent>(&event);
        if (!draw || draw->kind != gpu::CommandKind::draw) continue;
        if (i >= expected.size() || keys.key(*draw) != expected[i++])
            throw std::runtime_error("shader_projection_key_mismatch");
    }
    if (i != expected.size()) throw std::runtime_error("shader_projection_count_mismatch");
    return projected;
}

} // namespace ps5::runtime::live_profile
