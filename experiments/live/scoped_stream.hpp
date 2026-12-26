#pragma once
#include "../gpu/capture_stream.hpp"
#include "scoped_resources.hpp"
#include "services/video_buffers.hpp"

namespace ps5::runtime::live_profile {
class ScopedCapture {
    gpu::stream::Writer writer;
    std::map<uint32_t, ScopedResourceState> registers;
public:
    explicit ScopedCapture(const char* path) : writer(path) {}
    void submit(cpu::Engine& engine, const services::ScopedMap& mappings,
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
        auto ranges = capture_resources(engine, mappings, copy, shaders, &registers[copy.queue_id], active);
        writer.submit(copy, ranges.overflow, ranges.missing, active, fresh_graphics);
    }
    void suspend(uint32_t serial) { writer.suspend(1, serial); }
    void defer() { writer.defer(); }
    void resume() { writer.resume(); }
    void clock(uint64_t tick) { writer.clock(tick); }
    void retire() { writer.retire(); }
    void finish() { writer.finish(); }
};
}
