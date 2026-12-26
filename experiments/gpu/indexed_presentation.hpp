#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>

namespace ps5::gpu {
// Session-local request for one validated flip allocation. Hold its Metal
// texture through guest commit, then transfer ownership to the presenter.
struct IndexedPresentation {
    uint64_t address{};
    uint32_t width{}, height{};
    std::shared_ptr<const void> texture;

    bool selects(uint64_t target) const { return address && address == target; }

    void retain(uint64_t target, uint32_t w, uint32_t h, std::shared_ptr<const void> lease) {
        if (!selects(target) || texture || !lease || !w || !h || width != w || height != h)
            throw std::runtime_error("invalid_indexed_display_texture");
        texture = std::move(lease);
    }
};

void retain_indexed_scanout(IndexedPresentation&, std::span<const uint8_t> bgra);
}
