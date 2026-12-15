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
public:
    static constexpr size_t capacity = history + 2;
private:
    // Keep the reset snapshot, up to history subsequent changes and one
    // unpublished slot. Overwriting any readable slot always changes the
    // publication word first. All operations are seq_cst.
    std::array<Slot, capacity> slots_{};
    // High 56 bits count events, low 8 count retained edges since reset.
    std::atomic<uint64_t> published_{};
    bool motion_{}; // writer only

public:
    // Sequence lets the publisher correlate local event metadata with a
    // sampled slot. Coalesced motion reuses its existing sequence.
    uint64_t publish(Input state, bool reset, bool motion = false) {
        auto previous = published_.load();
        const Axes axes{state.left_x, state.left_y, state.right_x, state.right_y, state.l2, state.r2};
        // Consecutive stick/trigger updates share one slot. Only its
        // atomic axes change, so no button edge or keyboard tap is lost.
        auto& last = slots_[(previous >> 8) % slots_.size()];
        if (!reset && motion && motion_ && last.buttons.load() == state.buttons) {
            last.axes.store(axes);
            return previous >> 8;
        }
        motion_ = motion && !reset;
        auto sequence = (previous >> 8) + 1;
        auto& slot = slots_[sequence % slots_.size()];
        slot.buttons.store(state.buttons);
        slot.axes.store(axes);
        auto retained = reset ? 0u : std::min(history + 1, unsigned(previous & 255) + 1);
        published_.store(sequence << 8 | retained);
        return sequence;
    }

    struct Cursor {
        uint64_t sequence{};
        uint32_t buttons{};
        Axes axes{128, 128, 128, 128};
    };

    Input sample(Cursor& cursor, uint64_t timestamp) const {
        auto read = [&](uint64_t sequence) {
            const auto& slot = slots_[sequence % slots_.size()];
            return Cursor{sequence, slot.buttons.load(), slot.axes.load()};
        };
        for (int attempt = 0; attempt < 3; ++attempt) {
            auto current = published_.load();
            auto latest = current >> 8;
            auto retained = current & 255;
            auto next = latest;
            if (cursor.sequence < latest && retained && retained <= history && retained <= latest) {
                const auto reset = latest - retained;
                if (cursor.sequence < reset) {
                    // Drop pre-reset events. Preserve the reset itself only
                    // when it changes the guest's last observed state. A
                    // disconnect can leave keyboard input held.
                    auto boundary = read(reset);
                    next = boundary.buttons == cursor.buttons && boundary.axes == cursor.axes
                        ? reset + 1 : reset;
                } else {
                    next = cursor.sequence + 1;
                }
            } else if (retained == history + 1 && cursor.sequence < latest &&
                       latest - cursor.sequence <= history) {
                next = cursor.sequence + 1;
            }
            auto sample = read(next);
            if (published_.load() != current) continue;
            cursor = sample;
            const auto& axes = sample.axes;
            return {sample.buttons, axes[0], axes[1], axes[2], axes[3], axes[4], axes[5], timestamp};
        }
        // Do not stall the execution thread under sustained contention.
        cursor = Cursor{cursor.sequence};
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

inline services::Pad::Source pad_source(std::shared_ptr<PadChannel> channel) {
    if (!channel) return {};
    return [channel, consumed = PadChannel::Cursor{}]() mutable {
        using namespace std::chrono;
        auto timestamp = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
        return channel->sample(consumed, timestamp);
    };
}

inline services::Pad::Source pad_source(int fd) {
    return pad_source(map_pad(fd, false));
}
}
