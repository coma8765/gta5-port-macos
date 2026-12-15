#pragma once

#include "services/pad.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <sys/mman.h>
#include <sys/stat.h>

namespace ps5::macos {
// One AppKit writer and one guest reader. A launch gets fresh shared memory.
// A quick tap survives between guest polls. If the guest falls behind, jump
// to the current state rather than replaying a backlog of stale actions.
class PadChannel {
    using Input = services::Pad::Input;
    using Axes = std::array<uint8_t, 8>;
    struct Slot {
        std::atomic<uint32_t> buttons{};
        std::atomic<Axes> axes{Axes{128, 128, 128, 128}};
    };
    static_assert(std::atomic<uint32_t>::is_always_lock_free &&
                  std::atomic<uint64_t>::is_always_lock_free &&
                  std::atomic<Axes>::is_always_lock_free);

    static constexpr unsigned history = 32;
    // Keep one unpublished slot. An overwrite of a sampled slot always
    // changes the publication word first. All operations are seq_cst.
    std::array<Slot, history + 1> slots_{};
    // High 56 bits count events, low 8 count retained edges since reset.
    std::atomic<uint64_t> published_{};

public:
    void publish(Input state, bool reset) {
        auto previous = published_.load();
        auto sequence = (previous >> 8) + 1;
        auto& slot = slots_[sequence % slots_.size()];
        slot.buttons.store(state.buttons);
        slot.axes.store({state.left_x, state.left_y, state.right_x, state.right_y, state.l2, state.r2});
        auto retained = reset ? 0u : std::min(history + 1, unsigned(previous & 255) + 1);
        published_.store(sequence << 8 | retained);
    }

    Input sample(uint64_t& consumed, uint64_t timestamp) const {
        for (int attempt = 0; attempt < 3; ++attempt) {
            auto current = published_.load();
            auto latest = current >> 8;
            auto retained = current & 255;
            // If focus changed since our last poll, skip all pre-reset
            // events but keep a complete tap made after refocusing.
            auto next = latest;
            if (consumed < latest && retained && retained <= history && retained <= latest)
                next = std::max(consumed + 1, latest - retained + 1);
            else if (retained == history + 1 && consumed < latest && latest - consumed <= history)
                next = consumed + 1;
            const auto& slot = slots_[next % slots_.size()];
            auto buttons = slot.buttons.load();
            auto axes = slot.axes.load();
            if (published_.load() != current) continue;
            consumed = next;
            return {buttons, axes[0], axes[1], axes[2], axes[3], axes[4], axes[5], timestamp};
        }
        // Do not stall the execution thread under sustained contention.
        return {.timestamp = timestamp};
    }
};

// The launcher owns a temporary file unlinked before spawning the worker.
// Only the launcher's mapping is writable. No pointers cross the boundary.
inline std::shared_ptr<PadChannel> map_pad(int fd, bool initialize) {
    struct stat info{};
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_nlink ||
        info.st_size != sizeof(PadChannel)) return {};
    void* storage = mmap(nullptr, sizeof(PadChannel), initialize ? PROT_READ | PROT_WRITE : PROT_READ,
                         MAP_SHARED, fd, 0);
    if (storage == MAP_FAILED) return {};
    auto channel = static_cast<PadChannel*>(storage);
    if (initialize) std::construct_at(channel);
    return {channel, [](PadChannel* ptr) { munmap(ptr, sizeof(PadChannel)); }};
}

inline services::Pad::Source pad_source(int fd) {
    auto channel = map_pad(fd, false);
    if (!channel) return {};
    return [channel, consumed = uint64_t{}]() mutable {
        using namespace std::chrono;
        auto timestamp = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
        return channel->sample(consumed, timestamp);
    };
}
}
