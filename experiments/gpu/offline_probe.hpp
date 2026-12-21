#pragma once
#include "offline_clear.hpp"
#include <string_view>

namespace ps5::gpu::offline {
// Inspect true packet boundaries, never search payloads for a dispatch tag.
// A probe only takes inputs from the immediately preceding, uninterrupted
// run of register setters. No earlier commands are treated as executed.
inline CommandEvent isolated_dispatch(const SubmissionCapture& capture, size_t selected) {
    const std::span<const Word> words = capture.commands.words;
    size_t start{};
    for (size_t at = 0; at < words.size() && at <= selected;) {
        const Word h = words[at];
        const size_t n = h == 0xffff1000 ? 1 : ((h >> 16) & 0x3fff) + 2;
        if ((h >> 30) != 3 || n > words.size() - at)
            throw Error{"invalid_packet_boundary", at, 0, 0, "packet", h};
        if (at == selected) {
            if (h != 0xc0031500)
                throw Error{"expected_direct_dispatch", at, 0, 0, "packet", h};
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            try {
                const auto events = CommandReducer{}.reduce({words.subspan(start, at + n - start), memory});
                if (events.size() != 1 || events[0].kind != CommandKind::dispatch ||
                    events[0].offset != selected - start)
                    throw Error{"invalid_dispatch_setup", selected - start, 0, 0, "packet"};
                auto cmd = events[0];
                cmd.offset = selected;
                return cmd;
            } catch (Error& e) {
                if (e.stage && std::string_view(e.stage) == "packet") e.offset += start;
                throw;
            }
        }
        switch (h & 0xc000ffffu) {
        case 0xc0009f00: case 0xc0006400: case 0xc0006300: case 0xc0007600:
            break;
        default:
            start = at+n;
        }
        at += n;
    }
    throw Error{"not_packet_boundary", selected, 0, 0, "packet"};
}
}
