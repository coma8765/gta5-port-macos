#include "runtime/graphics.hpp"

#include <bit>

namespace ps5::runtime {
gpu::SubmissionCapture snapshot_submission(cpu::GuestMemory& memory, gpu::Origin origin,
                                           gpu::Address pc, gpu::Word sequence,
                                           const SubmissionRanges& ranges) try {
    static_assert(std::endian::native == std::endian::little);
    gpu::validate_ranges(ranges.commands, ranges.vertex, ranges.fragment, ranges.resources,
                         gpu::runtime_layout(origin));
    gpu::SubmissionCapture capture{origin, ranges.queue_id, sequence, pc};
    auto copy = [&](gpu::BufferRange range, auto& data, const char* reason, size_t index = 0) {
        if (!range.bytes) return;
        data.resize(range.bytes / sizeof(data.front()));
        if (memory.read(range.address, {reinterpret_cast<uint8_t*>(data.data()), range.bytes})
            != cpu::CopyResult::ok)
            throw gpu::Error{reason, index, range.address, range.bytes, "resource"};
    };
    auto words = [&](gpu::BufferRange range, gpu::WordBuffer& buffer, const char* reason) {
        buffer.address = range.address;
        copy(range, buffer.words, reason);
    };
    words(ranges.commands, capture.commands, "command_range");
    words(ranges.vertex, capture.vertex, "shader_range");
    words(ranges.fragment, capture.fragment, "shader_range");
    for (auto range : ranges.resources) {
        gpu::Resource resource{range.address};
        copy(range, resource.bytes, "resource_range", capture.resources.size());
        capture.resources.push_back(std::move(resource));
    }
    gpu::validate_submission(capture, gpu::runtime_layout(origin));
    return capture;
} catch (gpu::Error& error) {
    // A failed range check leaves no snapshot to identify the submission.
    error.queue_id = ranges.queue_id;
    if (sequence) error.draw_index = sequence - 1;
    error.submit_pc = pc;
    throw;
}
}
