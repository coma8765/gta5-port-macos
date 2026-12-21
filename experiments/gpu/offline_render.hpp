#pragma once
#include "gpu/submission.hpp"
#include <filesystem>
#include <memory>

namespace ps5::gpu {
// One ordered stream. Submission failure poisons the stream; never continue
// rendering after a skipped dependency, even when a later frame looks complete.
class OfflineRenderer {
    struct State;
    std::unique_ptr<State> state;
public:
    explicit OfflineRenderer(const std::filesystem::path& output);
    ~OfflineRenderer();
    size_t submit(const SubmissionCapture&, const std::filesystem::path& source = {},
                  std::span<const uint64_t> ticks = {});
    struct Write {
        Address address;
        size_t bytes;
        uint32_t crc32;
    };
    std::span<const Write> completed_writes() const;
    size_t frames() const;
    size_t blank_flips() const;
};
}
