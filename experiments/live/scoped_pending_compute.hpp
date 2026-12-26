#pragma once

#include "checkpoint/archive.hpp"
#include "scoped_volume_plan.hpp"

namespace ps5::runtime::live_profile {
// A queue serial is consumed by exactly one submission or graphics suspend.
// The sum of this fixed number of 32-bit counters fits in uint64_t.
inline bool scoped_queue_totals(const std::array<uint32_t,compute_end>& serials,
                                uint64_t retired, uint64_t suspends, bool waiting) {
    uint64_t issued = 0;
    for (auto serial : serials) issued += serial;
    return suspends <= serials[0] && retired <= issued - suspends &&
           issued - suspends - retired == uint64_t(waiting);
}

// The prefix timestamps already exist in the engine image. Save only
// immutable submission data. Indirect targets belong to the future signal.
struct ScopedPendingCompute {
    uint64_t descriptor{};
    gpu::SubmissionCapture capture{};

    void checkpoint(checkpoint::Archive& ar, uint64_t expected_pc,
                    const std::array<uint32_t,compute_end>& serials) {
        auto require = [](bool valid) {
            if (!valid) throw std::runtime_error("checkpoint_invalid_pending_compute");
        };
        auto validate = [&](uint64_t desc, const gpu::SubmissionCapture& packet) {
            require(desc && !(desc % 8) && desc <= (uint64_t{1} << 48) - 16 &&
                    matches_scoped_volume(packet) && packet.submit_pc == expected_pc &&
                    packet.sequence == serials[packet.queue_id - 1] &&
                    packet.vertex == gpu::WordBuffer{} && packet.fragment == gpu::WordBuffer{} &&
                    packet.resources.size() == 2);
            const auto base = packet.commands.address;
            require(desc + 16 <= base || base + packet.commands.words.size() * 4 <= desc);
        };
        if (ar.loading()) {
            uint64_t desc{};
            uint32_t size{};
            ar(desc, size);
            require(size && size <= gpu::max_submission_bytes);
            auto packet = gpu::decode_submission({ar.take(size), size});
            validate(desc, packet);
            descriptor = desc;
            capture = std::move(packet);
        } else {
            validate(descriptor, capture);
            auto bytes = gpu::encode_submission(capture);
            uint32_t size = uint32_t(bytes.size());
            ar(descriptor, size);
            ar.bytes(bytes.data(), size);
        }
    }
};
}
