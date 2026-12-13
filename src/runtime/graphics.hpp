#pragma once
#include "gpu/bridge.hpp"
#include "ps5/cpu.hpp"

namespace ps5::runtime {
// A verified ABI adapter supplies explicit extents. Never follow pointers
// discovered by guessing the layout of unknown packet payloads.
struct SubmissionRanges {
    gpu::Word queue_id;
    gpu::BufferRange commands, vertex, fragment;
    std::vector<gpu::BufferRange> resources;
};

gpu::SubmissionCapture snapshot_submission(cpu::GuestMemory&, gpu::Origin,
                                           gpu::Address pc, gpu::Word sequence,
                                           const SubmissionRanges&);
}
