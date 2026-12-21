#pragma once
#include "offline_display.hpp"
#include "gpu/submission.hpp"

#include <cstring>
#include <map>
#include <ostream>
#include <set>

namespace ps5::gpu::offline {
// Inventory potential work even when a predicate or timestamp depends on
// GPU execution. Never evaluate a branch from the pre-execution snapshot.
// AnyPS5 7251c7a8 libSceAgc/Command/src/Control.cpp, WriteJump and
// libSceAgcDriver/Execution/src/Pm4.cpp, PredicationBytes.
class ControlInventory {
    std::vector<Snapshot> memory;
    const OfflineDisplay* display;
    std::ostream& out;
    std::set<Address> active;
    size_t words_left = 1u << 20, events_left = 4096;
    bool comma{}, truncated{};

    bool event(size_t at, Address base, const char* kind) {
        if (!events_left) {
            truncated = true;
            return false;
        }
        --events_left;
        if (comma) out << ',';
        comma = true;
        out << R"({"kind":")" << kind << R"(","command_address":)" << base
            << R"(,"packet_offset":)" << at;
        return true;
    }

    std::span<const uint8_t> observe(Address base, size_t size) const {
        if (!base || !size || base >= (Address{1} << 48) || size > (Address{1} << 48) - base) return {};
        return find_resource_range(base, size, memory);
    }

    void scan(std::span<const Word> words, Address base, unsigned depth) {
        std::map<Word, size_t> counts;
        for (size_t at = 0; at < words.size() && !truncated;) {
            const auto header = words[at];
            const auto n = header == 0xffff1000 ? 1 : 2 + ((header >> 16) & 0x3fff);
            if ((header >> 30) != 3 || n > words.size() - at) {
                if (depth && event(at, base, "invalid_indirect_packet"))
                    out << R"(,"header":)" << header << '}';
                break;
            }
            const auto p = words.subspan(at, n);
            const auto op = (header >> 8) & 255;
            auto addr = [&](size_t i) { return p[i] | (Address(p[i+1]) << 32); };
            if (depth) ++counts[op];
            if (header == 0xc004105c && event(at, base, "flip_request")) {
                out << R"(,"handle":)" << p[1] << R"(,"slot":)" << p[2] << R"(,"mode":)" << p[3]
                    << R"(,"argument":)" << addr(4);
                if (p[2] == UINT32_MAX) out << R"(,"blank":true)";
                else if (display && display->handle == p[1] && p[2] < display->addresses.size()) {
                    const auto surface = display->addresses[p[2]];
                    const auto pitch = display->pitch ? display->pitch : display->width;
                    const auto bytes = display->mode ? size_t(pitch)*display->height*4 :
                                                       rgba_tiles(surface, display->width, display->height).size;
                    out << R"(,"target":)" << surface << R"(,"bytes":)" << bytes
                        << R"(,"initial_backing":)" << std::boolalpha << !observe(surface, bytes).empty();
                } else out << R"(,"reason":"missing_flip_registration")";
                out << '}';
            } else if (op == 0x20 && n == 4 && event(at, base, "predicate")) {
                const auto action = (p[1] >> 16) & 7;
                out << R"(,"operation":)" << action;
                if (action == 3 || action == 4)
                    out << R"(,"address":)" << addr(2) << R"(,"captured":)"
                        << std::boolalpha << !observe(addr(2), action == 3 ? 8 : 4).empty();
                out << '}';
            } else if (op == 0x3f && n == 4 && event(at, base, "indirect_buffer")) {
                const auto address = addr(1);
                const auto count = p[3] & 0xfffff;
                const auto bytes = observe(address, size_t(count)*4);
                out << R"(,"address":)" << address << R"(,"words":)" << count
                    << R"(,"predicated":)" << std::boolalpha << bool(header & 1)
                    << R"(,"chain":)" << bool(p[3] & (1u << 20));
                if (!count || address % 4) out << R"(,"reason":"invalid_indirect_range"})";
                else if (bytes.empty()) out << R"(,"reason":"missing_indirect_buffer"})";
                else if (active.contains(address)) out << R"(,"reason":"indirect_cycle"})";
                else if (depth >= 8 || count > words_left) {
                    out << R"(,"reason":"indirect_analysis_limit"})";
                    truncated = true;
                } else {
                    out << '}';
                    words_left -= count;
                    std::vector<Word> nested(count);
                    std::memcpy(nested.data(), bytes.data(), bytes.size());
                    active.insert(address);
                    scan(nested, address, depth+1);
                    active.erase(address);
                }
            }
            at += n;
        }
        if (depth && event(0, base, "indirect_inventory")) {
            out << R"(,"opcodes":[)";
            bool sep = false;
            for (auto [opcode, count] : counts) {
                if (sep) out << ',';
                out << R"({"opcode":)" << opcode << R"(,"count":)" << count << '}';
                sep = true;
            }
            out << "]}";
        }
    }

public:
    ControlInventory(const SubmissionCapture& capture, const OfflineDisplay* registration, std::ostream& result)
        : display(registration), out(result) {
        for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
        active.insert(capture.commands.address);
        out << R"({"executed":false,"events":[)";
        scan(capture.commands.words, capture.commands.address, 0);
        out << R"(],"truncated":)" << std::boolalpha << truncated << '}';
    }
};
}
