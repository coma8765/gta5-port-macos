#pragma once

#include "gpu/submission.hpp"
#include "macos/pad_channel.hpp"

#include <new>

namespace ps5::macos {
// One guest producer, one serialized presentation consumer. Only the pad
// flows in the other direction. All shared state is pointer-free.
class RuntimeChannel {
public:
    using Addresses = std::array<uint64_t, 2>;
    PadChannel pad;

    uint64_t submitted() const { return submitted_.load(); }
    uint64_t retired() const { return retired_.load(); }
    uint64_t presented() const { return presented_.load(); }
    void cancel() { cancelled_.store(true); }
    bool cancelled() const { return cancelled_.load(); }

    // False without cancellation means retry this capture after retirement.
    bool publish(const gpu::SubmissionCapture& capture, Addresses addresses) {
        if (cancelled()) return false;
        auto index = submitted();
        if (capture.sequence != index + 1 || (index && queue_ != capture.queue_id)) {
            cancel();
            return false;
        }
        if (index - retired() >= slots_.size()) return false;
        auto& slot = slots_[index % slots_.size()];
        try {
            auto bytes = gpu::encode_submission(capture);
            if (bytes.size() > slot.bytes.size()) {
                cancel();
                return false;
            }
            std::copy(bytes.begin(), bytes.end(), slot.bytes.begin());
            slot.length = bytes.size();
        } catch (const gpu::Error&) {
            cancel();
            return false;
        }
        if (!index) queue_ = capture.queue_id;
        slot.addresses = addresses;
        if (cancelled()) return false;
        submitted_.store(index + 1); // publish payload and registration together
        return true;
    }

    std::optional<gpu::SubmissionCapture> take(Addresses& addresses) {
        if (cancelled() || taken_ == submitted()) return {};
        const auto& slot = slots_[taken_ % slots_.size()];
        const auto length = slot.length;
        if (length && length <= slot.bytes.size()) {
            try {
                auto capture = gpu::decode_submission(std::span(slot.bytes).first(length));
                if (capture.sequence == taken_ + 1 && capture.queue_id == queue_ && !cancelled()) {
                    addresses = slot.addresses;
                    ++taken_;
                    return capture;
                }
            } catch (const gpu::Error&) {
                // Invalid PS5S or CRC. Never skip a submission within this queue.
            }
        }
        cancel();
        return {};
    }

    // A take does not release capacity. Only the oldest outstanding receipt
    // can do so. Publish its presentation count before the retirement.
    bool retire(uint64_t sequence, bool presented) {
        if (cancelled() || sequence != retired() + 1 || sequence > taken_) return false;
        if (presented) ++presented_;
        retired_.store(sequence);
        return true;
    }

private:
    struct Slot {
        Addresses addresses;
        uint32_t length;
        std::array<uint8_t, gpu::max_submission_bytes> bytes;
    };
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::atomic<bool> cancelled_{};
    std::atomic<uint64_t> submitted_{}, retired_{}, presented_{};
    uint64_t taken_{}; // consumer only
    gpu::Word queue_{}; // immutable after first publish
    std::array<Slot, 2> slots_;
};

// Both peers write. The launcher initializes a fresh unlinked file before
// starting the worker. The worker maps it without resetting existing state.
inline std::shared_ptr<RuntimeChannel> map_runtime(int fd, bool initialize) {
    struct stat info{};
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_nlink ||
        info.st_size != sizeof(RuntimeChannel)) return {};
    auto storage = mmap(nullptr, sizeof(RuntimeChannel), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (storage == MAP_FAILED) return {};
    auto channel = static_cast<RuntimeChannel*>(storage);
    // Default initialization leaves the two large payloads untouched on
    // the main thread. Publication initializes every byte the reader uses.
    if (initialize) ::new (storage) RuntimeChannel;
    return {channel, [](RuntimeChannel* ptr) { munmap(ptr, sizeof(RuntimeChannel)); }};
}
}
