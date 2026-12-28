#pragma once

#include "runtime/agc_dynamic_capture.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps5::runtime::smem {
class DrawPlanner;

// A plan describes reads, never permission to read. Keep it within the
// paused submission that supplied the registered programs and commands.
struct Range {
    uint64_t address;
    std::size_t bytes;
    uint64_t root{}; // Incoming pointer for direct scalar loads, zero for buffers.
    bool operator==(const Range&) const = default;
};
using Plan = std::vector<Range>;

[[nodiscard]] Plan plan(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame);

[[nodiscard]] gpu::SubmissionCapture materialize(
    cpu::Engine& engine, const services::DirectMemory& direct, const gpu::SubmissionCapture& capture,
    const DynamicAgcState& state, const DynamicVertexAuthority& authority,
    std::size_t prefix, const gpu::FrameCommands& frame, const Plan& ranges);

struct Collection {
    gpu::SubmissionCapture capture;
    std::size_t range_count;
};

// Only for live, paused captures. Prefix is the number of protected resources
// at the end of dynamic provenance, before geometry or scalar enrichment.
[[nodiscard]] Collection collect(cpu::Engine& engine, const services::DirectMemory& direct,
                                 const gpu::SubmissionCapture& capture, const DynamicAgcState& state,
                                 const DynamicVertexAuthority& authority, std::size_t prefix,
                                 DrawPlanner* planner = nullptr);
}
