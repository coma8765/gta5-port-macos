#pragma once
#ifdef PS5_ARM_CAPTURE_COSTS
#include "gpu/submission.hpp"

#include <array>
#include <memory>

namespace ps5::gpu {
// Observe successful preflights in this thread's innermost scope. Never
// grants permission to skip validation, alias checks or payload reads.
class SubmissionProbe {
public:
    static constexpr std::size_t capacity = 16;
    uint64_t calls{}, repeats{}, ranges{}, comparisons{}, generated{}, overflow{};
    uint64_t validation_ns{}, repeated_ns{}, matching_ns{};

    explicit SubmissionProbe(bool enable) noexcept;
    ~SubmissionProbe();
    SubmissionProbe(const SubmissionProbe&) = delete;
    SubmissionProbe& operator=(const SubmissionProbe&) = delete;

private:
    struct Record {
        BufferRange commands, vertex, fragment;
        std::size_t count;
        std::array<BufferRange, max_submission_resources> resources;
    };
    std::unique_ptr<Record[]> records;
    std::size_t used{};
    SubmissionProbe* previous;
    static thread_local SubmissionProbe* active;

    bool match(BufferRange, BufferRange, BufferRange, std::span<const BufferRange>) noexcept;
    friend void validate_ranges(BufferRange, BufferRange, BufferRange,
                                std::span<const BufferRange>, Layout);
};
}
#endif
