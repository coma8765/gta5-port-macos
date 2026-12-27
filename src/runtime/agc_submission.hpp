#pragma once

#include "runtime/graphics.hpp"
#include <cstring>

namespace ps5::runtime {
// Both driver ABIs submit a 16-byte packet. Its padding is unspecified and
// must never become part of the command stream or a captured dependency.
inline void exclude_agc_descriptor(uint64_t descriptor, uint64_t address, size_t bytes) {
    if (descriptor && bytes && (address >= descriptor ? address - descriptor < 16
                                                       : descriptor - address < bytes))
        throw gpu::Error{"agc_descriptor_alias", 0, address, bytes, "metadata"};
}

inline gpu::SubmissionCapture snapshot_agc_submission(cpu::Engine& engine, uint64_t pc,
        gpu::Word sequence, const SubmissionRanges& ranges, uint64_t descriptor,
        const auto& mappings, bool initialized) try {
    if (!initialized) throw gpu::Error{"invalid_agc_setup", 0, descriptor, 16, "metadata"};
    const auto [at, bytes] = ranges.commands;
    if (!mappings.gpu_readable(engine, at, bytes))
        throw gpu::Error{"unowned_dcb_range", 0, at, bytes, "metadata"};
    exclude_agc_descriptor(descriptor, at, bytes);
    return snapshot_submission(engine.memory(), gpu::Origin::live, pc, sequence, ranges);
} catch (gpu::Error& error) {
    error.queue_id = ranges.queue_id;
    error.submit_pc = pc;
    if (sequence) error.draw_index = sequence - 1;
    throw;
}

// Resource providers prove ownership and shader bindings while paused. Check
// the complete PS5S layout and the original command span before publication.
inline void validate_agc_submission(cpu::Engine& engine, const gpu::SubmissionCapture& capture,
                                    uint64_t descriptor) try {
    gpu::validate_submission(capture);
    const auto& commands = capture.commands;
    const auto size = commands.words.size() * sizeof(gpu::Word);
    exclude_agc_descriptor(descriptor, commands.address, size);
    for (const auto* stage : {&capture.vertex, &capture.fragment})
        exclude_agc_descriptor(descriptor, stage->address, stage->words.size() * sizeof(gpu::Word));
    for (const auto& resource : capture.resources)
        exclude_agc_descriptor(descriptor, resource.address, resource.bytes.size());
    std::vector<uint8_t> live(size);
    if (!engine.gpu_readable(commands.address, size) ||
        engine.memory().read(commands.address, live) != cpu::CopyResult::ok ||
        std::memcmp(live.data(), commands.words.data(), size))
        throw gpu::Error{"stale_agc_commands", 0, commands.address, size, "metadata"};
} catch (gpu::Error& error) {
    error.queue_id = capture.queue_id;
    error.submit_pc = capture.submit_pc;
    if (capture.sequence) error.draw_index = capture.sequence - 1;
    throw;
}
}
