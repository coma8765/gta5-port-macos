#pragma once
#include "ps5/cpu.hpp"
#include "services/video_out.hpp"

#include <array>
#include <deque>
#include <functional>
#include <optional>

namespace ps5::services {
// Synthetic display contract for the 32x32 linear RGBA8 renderer.
enum class DisplayFormat : uint32_t { rgba8 = 1 };
struct DisplayBuffer {
    uint64_t address;
    uint32_t width, height, pitch; // Pitch in bytes.
    DisplayFormat format;
};

struct DisplayFlip {
    uint32_t handle, slot, fence;
    std::array<uint8_t, 32 * 32 * 4> rgba;
};
enum class FlipResult { headless, presented, failed };

// One registry per session. The session owns both the port table and memory
// for the lifetime of this queue. Numeric handles are local to that table.
class Display {
public:
    static constexpr std::size_t max_slots = 8;

    Display(VideoOut& output, cpu::GuestMemory& memory) : output(output), memory(memory) {}
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    void register_buffer(uint32_t handle, uint32_t slot, DisplayBuffer descriptor);
    void unregister_buffer(uint32_t handle, uint32_t slot);
    const DisplayBuffer& buffer(uint32_t handle, uint32_t slot) const;

    void submit(uint32_t handle, uint32_t slot, uint32_t fence);
    const DisplayFlip& front() const; // Valid until this flip is retired.
    int present_front(const std::function<int(const DisplayFlip&)>& present);
    void finish(uint32_t fence, FlipResult result);
    std::size_t pending() const { return queue.size(); }
    uint32_t last_completed() const { return completed; }
    uint32_t last_presented() const { return presented; }

private:
    VideoOut& output;
    cpu::GuestMemory& memory;
    struct Registration {
        uint32_t owner;
        DisplayBuffer descriptor;
    };
    std::array<std::optional<Registration>, max_slots> slots;
    std::deque<DisplayFlip> queue;
    bool presenting{};
    uint32_t submitted{}, completed{}, presented{};

    void validate(uint32_t handle, uint32_t slot) const;
    void require_idle(uint32_t slot) const;
};
}
