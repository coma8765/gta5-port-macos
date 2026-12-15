#pragma once
#include "macos/metal_stream.h"

namespace ps5::macos {
namespace hud_detail {
struct Samples {
    uint64_t completed_count{};
    std::optional<double> gpu_ms, latency_ms;
    double next_update{};
    void completed(double seconds);
    void presented(uint64_t input_us, double presented_seconds);
    bool due(double now);
};
}

// Main-thread diagnostics for the generated workload. The stream must
// outlive this overlay. Only pass confirmed presentations paired with
// the corresponding input sample in Core Animation host time.
class Hud {
    struct Panel;
    MetalStream& stream;
    hud_detail::Samples samples;
    std::unique_ptr<Panel> panel;

public:
    explicit Hud(MetalStream&);
    ~Hud();
    void visible(bool enabled);
    void completed(double gpu_seconds);
    void presented(uint64_t input_us, double presented_seconds);
    void refresh();
};
}
