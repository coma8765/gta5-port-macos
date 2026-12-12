#pragma once
#include "readback.hpp"

struct Workload {
    ps5::gpu::Triangle draw;
    ps5::gpu::ShaderPair shaders;
    Pixel top_left, top_right, bottom_left;
};

// Zero-based index. Repeat four workloads with strictly increasing fences.
Workload workload(unsigned index);
bool validate(const Workload&, const Readback& clear, const Readback& frame);
bool equivalent(const Readback& metal, const Readback& vulkan);
