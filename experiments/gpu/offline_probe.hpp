#pragma once
#include "offline_clear.hpp"
#include "offline_sync.hpp"
#include <string_view>

namespace ps5::gpu::offline {
inline size_t packet_size(std::span<const Word> words, size_t at) {
    const Word h = words[at];
    const size_t n = h == 0xffff1000 ? 1 : ((h >> 16) & 0x3fff) + 2;
    if ((h >> 30) != 3 || n > words.size() - at)
        throw Error{"invalid_packet_boundary", at, 0, 0, "packet", h};
    return n;
}

inline bool setter(Word header) {
    switch (header & 0xc000ffffu) {
    case 0xc0009f00: case 0xc0006400: case 0xc0006300: case 0xc0007600:
        return true;
    default: return false;
    }
}

// Only the serial, unaddressed EVENT_WRITE + full ACQUIRE_MEM pairs.
// Neither changes shader registers. Scratch barriers are checked separately.
inline bool compute_acquire(std::span<const Word> w) {
    if (w.size() < 10 || w[0] != 0xc0004600 || w[2] != 0xc0065800 || w[7] || w[8] != 0x19)
        return false;
    return (w[1] == 0x407 && !w[3] && w[4] == UINT32_MAX && w[5] == 255 && !w[6] && w[9] == 0x103c0) ||
           (w[1] == 0x2c && w[3] == 0x4000 && w[4] == UINT32_MAX-1 && w[5] == 255 && w[6] == 1 && !w[9]);
}

inline void load_setters(CommandReducer& reducer, const SubmissionCapture& capture,
                         size_t start, size_t end) {
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    try {
        reducer.reduce({std::span(capture.commands.words).subspan(start, end-start), memory});
    } catch (Error& e) {
        if (e.stage && std::string_view(e.stage) == "packet") e.offset += start;
        throw;
    }
}

// The original packet retains Y and Z for the typed kernel to check. Keep
// the one-dimensional CommandReducer contract unchanged for other consumers.
inline CommandEvent direct_dispatch(const CommandReducer& reducer, std::span<const Word> words, size_t at) {
    if (words[at] != 0xc0031500 || words.size()-at < 5)
        throw Error{"expected_direct_dispatch", at, 0, 0, "packet", words[at]};
    if (!words[at+1] || !words[at+2] || !words[at+3] || words[at+4] != 0x41)
        throw Error{"unsupported_dispatch", at, 0, 0, "packet", words[at]};
    return {CommandKind::dispatch, at, words[at+1], reducer.register_state()};
}

// Isolate the latest setup window. Recognize only proven register-preserving
// barriers between setters and dispatch. No previous output is inferred.
inline CommandEvent isolated_dispatch(const SubmissionCapture& capture, size_t selected) {
    const std::span<const Word> words = capture.commands.words;
    std::vector<std::pair<size_t,size_t>> runs;
    for (size_t at = 0; at < words.size() && at <= selected;) {
        const auto n = packet_size(words, at);
        if (at == selected) {
            CommandReducer reducer;
            for (auto [start,end] : runs) load_setters(reducer, capture, start, end);
            return direct_dispatch(reducer, words, selected);
        }
        if (setter(words[at])) {
            if (runs.empty() || runs.back().second != at) runs.emplace_back(at, at+n);
            else runs.back().second += n;
        } else if (compute_acquire(words.subspan(at)) && at+10 <= selected) {
            at += 10;
            continue;
        } else if (words[at] == 0xc0004600 && words.size()-at >= 55 && at+55 <= selected) {
            try {
                decode_scoped_sync(words.subspan(at,55), capture.commands.address+at*4);
                at += 55;
                continue;
            } catch (const SyncDecodeError&) { runs.clear(); }
        } else runs.clear();
        at += n;
    }
    throw Error{"not_packet_boundary", selected, 0, 0, "packet"};
}
}
