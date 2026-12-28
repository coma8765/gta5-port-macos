#pragma once
#include "gpu/tiled.hpp"
#include <span>

namespace ps5::gpu {
// The producer is immutable after successful completion. An owner can
// materialize an independent snapshot without giving the GPU a guest pointer.
struct ResidentTexture {
    TiledSurface surface;
    Word queue{}, sequence{};
    virtual ~ResidentTexture() = default;
    virtual void materialize(std::span<uint8_t>) const = 0;
};
}
