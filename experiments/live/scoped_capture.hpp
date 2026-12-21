#pragma once
#include "../gpu/capture_stream.hpp"
#include "scoped_resources.hpp"

namespace ps5::runtime::live_profile {
class ScopedCapture {
    gpu::stream::Writer writer;
    std::map<uint32_t, ScopedResourceState> registers;
public:
    explicit ScopedCapture(const char* path) : writer(path) {}
    void submit(cpu::Engine& engine, const services::ScopedMap& mappings,
                const services::ScopedShader& shaders, const gpu::SubmissionCapture& original) {
        // Enrich a private copy. Neither replay coverage nor capture limits
        // change the command buffer passed to the runtime for retirement.
        auto copy = original;
        auto ranges = capture_resources(engine, mappings, copy, shaders, &registers[copy.queue_id]);
        writer.submit(copy, ranges.overflow, ranges.missing);
    }
    void suspend(uint32_t serial) { writer.suspend(1, serial); }
    void clock(uint64_t tick) { writer.clock(tick); }
    void retire() { writer.retire(); }
    void finish() { writer.finish(); }
};
}
