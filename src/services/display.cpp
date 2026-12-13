#include "services/display.hpp"

#include <algorithm>
#include <stdexcept>

namespace ps5::services {
void Display::validate(uint32_t handle, uint32_t slot) const {
    if (!output.lookup(handle)) throw std::runtime_error("invalid_display_handle");
    if (slot >= slots.size()) throw std::runtime_error("invalid_display_slot");
}

void Display::require_idle(uint32_t slot) const {
    if (std::ranges::any_of(queue, [slot](const DisplayFlip& flip) { return flip.slot == slot; }))
        throw std::runtime_error("display_slot_busy");
}

void Display::register_buffer(uint32_t handle, uint32_t slot, DisplayBuffer descriptor) {
    validate(handle, slot);
    if (slots[slot]) throw std::runtime_error("display_slot_registered");
    if (descriptor.format != DisplayFormat::rgba8 || descriptor.width != 32 ||
        descriptor.height != 32 || descriptor.pitch != 128)
        throw std::runtime_error("unsupported_display_buffer");

    constexpr auto bytes = sizeof(DisplayFlip::rgba);
    const auto address = descriptor.address;
    if (address > UINT64_MAX - (bytes - 1)) throw std::runtime_error("display_range_overflow");
    for (const auto& other : slots) {
        if (!other) continue;
        const auto [low, high] = std::minmax(address, other->descriptor.address);
        if (high - low < bytes) throw std::runtime_error("overlapping_display_buffer");
    }

    // Registration probes the full mapping. Only submission captures the pixels.
    std::array<uint8_t, bytes> probe;
    if (memory.read(address, probe) != cpu::CopyResult::ok)
        throw std::runtime_error("display_buffer_unreadable");
    slots[slot] = Registration{handle, descriptor};
}

const DisplayBuffer& Display::buffer(uint32_t handle, uint32_t slot) const {
    validate(handle, slot);
    if (!slots[slot]) throw std::runtime_error("display_slot_unregistered");
    if (slots[slot]->owner != handle) throw std::runtime_error("display_owner_mismatch");
    return slots[slot]->descriptor;
}

void Display::unregister_buffer(uint32_t handle, uint32_t slot) {
    buffer(handle, slot);
    require_idle(slot);
    slots[slot].reset();
}

void Display::submit(uint32_t handle, uint32_t slot, uint32_t fence) {
    const auto& descriptor = buffer(handle, slot);
    require_idle(slot);
    if (fence <= submitted) throw std::runtime_error("stale_display_fence");
    DisplayFlip flip{handle, slot, fence, {}};
    if (memory.read(descriptor.address, flip.rgba) != cpu::CopyResult::ok)
        throw std::runtime_error("display_buffer_unreadable");
    queue.push_back(flip);
    submitted = fence;
}

const DisplayFlip& Display::front() const {
    if (queue.empty()) throw std::runtime_error("display_queue_empty");
    const auto& flip = queue.front();
    validate(flip.handle, flip.slot);
    return flip;
}

int Display::present_front(const std::function<int(const DisplayFlip&)>& present) {
    if (presenting) throw std::runtime_error("display_presenting");
    const auto& flip = front();
    const auto fence = flip.fence;
    if (!present) {
        finish(fence, FlipResult::headless);
        return 0;
    }

    // A presenter may pump events and reenter this session before it returns.
    presenting = true;
    int status;
    try {
        status = present(flip);
    } catch (...) {
        presenting = false;
        finish(fence, FlipResult::failed);
        throw;
    }
    presenting = false;
    finish(fence, status ? FlipResult::failed : FlipResult::presented);
    return status;
}

void Display::finish(uint32_t fence, FlipResult result) {
    if (presenting) throw std::runtime_error("display_presenting");
    if (front().fence != fence) throw std::runtime_error("display_fence_mismatch");
    switch (result) {
    case FlipResult::presented:
        presented = fence;
        [[fallthrough]];
    case FlipResult::headless:
        completed = fence;
        break;
    case FlipResult::failed:
        break;
    default:
        throw std::runtime_error("invalid_flip_result");
    }
    queue.pop_front();
}
}
