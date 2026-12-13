#include "gpu/bridge.hpp"

namespace ps5::gpu {
const Frame& submit_snapshot(FrameQueue& queue, const SubmissionCapture& capture) {
    validate_submission(capture, runtime_layout(capture.origin));
    std::vector<Snapshot> resources;
    resources.reserve(capture.resources.size());
    for (const auto& resource : capture.resources)
        resources.push_back({resource.address, resource.bytes});
    try {
        return queue.submit({capture.commands.words, resources},
                            capture.vertex.words, capture.fragment.words);
    } catch (Error& error) {
        error.queue_id = capture.queue_id;
        error.draw_index = capture.sequence - 1;
        error.submit_pc = capture.submit_pc;
        error.locate(capture.commands.address, capture.vertex.address, capture.fragment.address);
        throw;
    }
}
}
