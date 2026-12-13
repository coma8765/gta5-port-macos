#pragma once
#include "gpu/queue.hpp"

namespace ps5::gpu {
// Origin describes the producer. Replaying a snapshot never constitutes live execution.
enum class Origin : Word { generated = 1, live = 2 };

struct WordBuffer {
    Address address{};
    std::vector<Word> words;
    bool operator==(const WordBuffer&) const = default;
};
struct Resource {
    Address address{};
    std::vector<uint8_t> bytes;
    bool operator==(const Resource&) const = default;
};

// One pre-decode observation. No successful fence, flip or presentation implied.
struct SubmissionCapture {
    Origin origin{};
    Word queue_id{};
    Word sequence{}; // one-based within queue
    Address submit_pc{};
    WordBuffer commands, vertex, fragment;
    std::vector<Resource> resources;
    bool operator==(const SubmissionCapture&) const = default;
};

inline constexpr std::size_t max_submission_bytes = 4 * 1024 * 1024;
inline constexpr std::size_t max_submission_words = 65536;
inline constexpr std::size_t max_submission_resources = 256;

struct BufferRange {
    Address address;
    std::size_t bytes;
};

// Preflight the entire guest layout before allocating or reading any payload.
void validate_ranges(BufferRange commands, BufferRange vertex, BufferRange fragment,
                     std::span<const BufferRange> resources);
void validate_submission(const SubmissionCapture&);
std::vector<uint8_t> encode_submission(const SubmissionCapture&);
SubmissionCapture decode_submission(std::span<const uint8_t> bytes);
}
