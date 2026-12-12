#pragma once
#include "gpu/queue.hpp"

#include <functional>

namespace ps5::gpu {
// Version 1 describes the fixed synthetic draw ABI. No borrowed guest memory.
enum class SyncKind : Word { submit = 1, complete, flip, discard, presented };
struct SyncRecord {
    SyncKind kind;
    Word fence;
    bool operator==(const SyncRecord&) const = default;
};

struct CapturedDraw {
    Address submit_pc, flip_pc;
    Address commands_address, shader_address, texture_address;
    std::array<Word, 18> commands;
    std::array<Word, 6> shader; // Fragment followed by vertex
    std::array<uint8_t, 16> texture;
    uint64_t texture_version;
    std::array<SyncRecord, 4> sync;
    bool operator==(const CapturedDraw&) const = default;
};

// One ordered queue per capture. Record from the first submission of a session.
inline constexpr std::size_t max_capture_draws = 1024;
inline constexpr std::size_t max_capture_bytes = 20 + 192 * max_capture_draws;
struct Capture {
    Word queue_id = 1;
    std::vector<CapturedDraw> draws;
    bool operator==(const Capture&) const = default;
};

std::vector<uint8_t> encode_capture(const Capture&);
Capture decode_capture(std::span<const uint8_t> bytes);

// Validate the entire stream before invoking a synchronous offscreen renderer.
// A nonzero renderer status stops replay. Recorded presentations are never reissued.
using ReplayDraw = std::function<int(const Frame&)>;
int replay(const Capture&, const ReplayDraw&);
}
