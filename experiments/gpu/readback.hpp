#pragma once
#include "gpu/shader/pair.hpp"
#include <memory>
#include <string>

using Pixel = std::array<int, 4>;
inline constexpr unsigned readback_side = 32;
using Readback = std::array<uint8_t, readback_side * readback_side * 4>;

// One synchronous Metal session. Every draw finishes before any resource is reused.
class MetalRenderer {
    friend struct MixedEncoder;
    struct Resources;
    std::unique_ptr<Resources> resources;

public:
    enum class Path { translated, reference };
    explicit MetalRenderer(Path = Path::translated);
    unsigned translations() const;

    ~MetalRenderer();
    int render(const ps5::gpu::Triangle&, const ps5::gpu::ShaderPair&,
               Readback& clear, Readback& frame);
    unsigned uploads() const;
    unsigned pipelines() const;
    // Cumulative host times. Draw includes upload, clear, GPU waits and readback.
    double compile_ms() const;
    double draw_ms() const;
    std::string device_name() const;
    int check_draw(const ps5::gpu::Triangle& state, const ps5::gpu::ShaderPair& pair,
                   Pixel top_left, Pixel top_right, Pixel bottom_left, Readback& frame);
};

int check_draw(const ps5::gpu::Triangle& state, const ps5::gpu::ShaderPair& pair,
               Pixel top_left, Pixel top_right, Pixel bottom_left, Readback& frame);
