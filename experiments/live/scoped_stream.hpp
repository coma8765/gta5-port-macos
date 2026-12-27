#pragma once
#include "../gpu/capture_stream.hpp"
#include "scoped_resources.hpp"
#include "runtime/agc_submission.hpp"
#include "services/video_buffers.hpp"

namespace ps5::runtime::live_profile {
class ScopedCapture {
    gpu::stream::Writer writer;
    std::map<uint32_t, ScopedResourceState> registers;
    // Read inputs before execution. Publish only after queue acceptance.
    struct Pending {
        gpu::SubmissionCapture capture;
        ScopedResourceState state;
        CapturedResources ranges;
        std::optional<gpu::OfflineDisplay> display;
        bool fresh;
        std::vector<uint64_t> clocks;
    };
    std::optional<Pending> pending;
public:
    explicit ScopedCapture(const char* path) : writer(path) {}
    void stage(cpu::Engine& engine, uint64_t descriptor, const services::ScopedMap& mappings,
                const services::ScopedShader& shaders, const gpu::SubmissionCapture& original,
                const services::VideoBuffers::Registration* registration,
                bool fresh_graphics = false) {
        // Enrich a private copy. Neither replay coverage nor capture limits
        // change the command buffer passed to the runtime for retirement.
        auto copy = original;
        std::optional<gpu::OfflineDisplay> display;
        if (registration) {
            // VideoBuffers accepts only the qualified two-slot, uncompressed
            // profile. Preserve its actual guest addresses and size.
            auto attr = std::bit_cast<std::array<uint32_t, 20>>(registration->attribute);
            display = gpu::OfflineDisplay{registration->handle, attr[3], attr[4], registration->addresses,
                                          attr[1], attr[5], attr[8]};
        }
        const auto* active = display ? &*display : nullptr;
        ScopedResourceState state;
        if (auto it = registers.find(copy.queue_id); it != registers.end()) state = it->second;
        auto ranges = capture_resources(engine, mappings, copy, shaders, &state, active);
        validate_agc_submission(engine, copy, descriptor);
        for (const auto& resource : ranges.overflow)
            exclude_agc_descriptor(descriptor, resource.address, resource.bytes.size());
        pending = Pending{std::move(copy), std::move(state), std::move(ranges), display, fresh_graphics};
    }
    void publish() {
        auto& p = pending.value();
        writer.submit(p.capture, p.ranges.overflow, p.ranges.missing,
                      p.display ? &*p.display : nullptr, p.fresh);
        for (auto tick : p.clocks) writer.clock(tick);
        registers[p.capture.queue_id] = std::move(p.state);
        pending.reset();
    }
    void suspend(uint32_t serial) { writer.suspend(1, serial); }
    void clock(uint64_t tick) {
        if (pending) pending->clocks.push_back(tick);
        else writer.clock(tick); // resumed REWIND
    }
    void retire() { writer.retire(); }
    void finish() { writer.finish(); }
};
}
