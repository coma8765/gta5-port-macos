#pragma once
#include "arm_native.hpp"
#include <chrono>

namespace ps5::cpu::arm_native::module {

// The signed host provides every target and the exact digest and size of
// its data-only package. No part of a path comes from the selected title.
struct Binding {
    ProgramDescriptor descriptor;
    std::span<const Entry> code, bridges;
    const char* name;
    uint32_t size;
    std::array<uint8_t, 32> digest;
};

using Clock = std::chrono::steady_clock;
struct Resolution {
    std::shared_ptr<const Program> program;
    const char* reason{"image"};
    Clock::time_point start{}, lookup{}, validation{}, relocation{};
    void report(bool published) const;
};

Resolution resolve(FexMemory&, std::span<const Binding>);

}
