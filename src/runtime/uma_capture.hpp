#pragma once

#include "gpu/submission.hpp"
#include "services/direct_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string_view>
#include <tuple>

namespace ps5::runtime::uma {
inline bool tracing() {
    static const bool enabled = [] {
        const auto* value = std::getenv("PS5_UMA_TRACE");
        return value && std::string_view(value) == "1";
    }();
    return enabled;
}

// Account for each successful payload read, including fresh validation of an
// existing snapshot. Keep diagnostic copies local to the paused CPU thread.
// A repeated read within this submission is not a previous-frame match.
inline void read(const services::DirectMemory& direct, const gpu::SubmissionCapture& capture,
                 const char* kind, uint64_t address, std::span<const uint8_t> bytes) noexcept {
    if (!tracing()) return;
    try {
        using Key = std::tuple<std::string_view, uint64_t, uint64_t, size_t>;
        using Payloads = std::map<Key, std::vector<uint8_t>>;
        thread_local Payloads previous, current;
        thread_local gpu::Word queue{}, sequence{};
        if (queue != capture.queue_id || sequence != capture.sequence) {
            previous.clear();
            if (queue == capture.queue_id && capture.sequence > 1 && sequence == capture.sequence - 1)
                previous.swap(current);
            current.clear();
            queue = capture.queue_id;
            sequence = capture.sequence;
        }
        const auto [base, generation] = direct.mapping_identity(address, bytes.size());
        const Key key{kind, generation, address, bytes.size()};
        const auto prior = previous.find(key);
        const bool unchanged = generation && prior != previous.end() && std::ranges::equal(prior->second, bytes);
        if (generation) current.try_emplace(key, bytes.begin(), bytes.end());
        std::fprintf(stderr, "UMA_CAPTURE\t%u\t%s\t%llu\t%llu\t%llu\t%zu\t%d\n",
                     unsigned(sequence), kind, static_cast<unsigned long long>(generation),
                     static_cast<unsigned long long>(base), static_cast<unsigned long long>(address - base),
                     bytes.size(), int(unchanged));
    } catch (...) {
        std::fputs("UMA_CAPTURE_ERROR\n", stderr);
    }
}
}
