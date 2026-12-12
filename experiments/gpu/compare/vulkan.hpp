#pragma once
#include "readback.hpp"
#include <string>

class VulkanRenderer {
    struct Resources;
    std::unique_ptr<Resources> resources;

public:
    VulkanRenderer();
    ~VulkanRenderer();
    int render(const ps5::gpu::Triangle&, const ps5::gpu::ShaderPair&, Readback& clear, Readback& frame);
    double compile_ms() const;
    std::string device_name() const;
};
