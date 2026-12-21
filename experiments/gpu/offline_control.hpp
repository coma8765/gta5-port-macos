#pragma once
#include "offline_display.hpp"
#include "gpu/submission.hpp"

#include <algorithm>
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
    size_t words_left = 1u << 20, table_words_left = max_submission_words, events_left = 4096;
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

    // Inspect each child table independently. A bad list must not prevent
    // later packets from reporting their own missing inputs. Do not apply
    // any of these writes to the parent reducer.
    void table(std::span<const Word> p, size_t at, Address base, const char* bank) {
        if (!event(at, base, "indirect_register_table")) return;
        out << R"(,"bank":")" << bank << R"(","opcode":)" << ((p[0] >> 8) & 255);
        if (p.size() != 5) {
            out << R"(,"reason":"invalid_table_size","header":)" << p[0] << '}';
            return;
        }
        const Address address = p[1] | (Address(p[2]) << 32);
        const auto bytes = size_t(p[4]) * 8;
        out << R"(,"address":)" << address << R"(,"pairs":)" << p[4] << R"(,"bytes":)" << bytes;
        constexpr Address limit = Address{1} << 48;
        if (!address || address >= limit || bytes > limit - address || !p[4] || p[4] > 0x3fff) {
            out << R"(,"reason":"invalid_table_range"})";
            return;
        }
        if (bytes / 4 > table_words_left) {
            out << R"(,"reason":"indirect_table_limit"})";
            truncated = true;
            return;
        }
        table_words_left -= bytes / 4;
        // Include adjacent contributors as inspect() can read a split list.
        auto first = std::ranges::upper_bound(memory, address, {}, &Snapshot::address);
        if (first != memory.begin()) --first;
        auto end = std::ranges::lower_bound(memory, address + bytes, {}, &Snapshot::address);
        try {
            const auto checked = inspect({p, std::span<const Snapshot>(first, end)});
            const auto& pairs = checked.front().pairs;
            for (size_t i = 0; i < pairs.size(); i += 2) {
                if (pairs[i] < 0x400) continue;
                out << R"(,"reason":"unsupported_register","pair":)" << i/2
                    << R"(,"register":)" << pairs[i] << '}';
                return;
            }
            out << R"(,"validated":true})";
        } catch (const Error& e) {
            out << R"(,"reason":")" << e.reason << '"';
            if (e.bytes) out << R"(,"fault_address":)" << e.address << R"(,"fault_bytes":)" << e.bytes;
            out << '}';
        }
    }

    void nested_packet(std::span<const Word> p, size_t at, Address base, Word op) {
        switch (op) {
        case 0x63: return table(p, at, base, "SH");
        case 0x64: return table(p, at, base, "UC");
        case 0x9f: return table(p, at, base, "CX");
        case 0x20: case 0x3f:
            if (p.size() != 4 && event(at, base, "invalid_indirect_packet"))
                out << R"(,"reason":"invalid_control_size","opcode":)" << op
                    << R"(,"header":)" << p[0] << '}';
            return;
        // These families have decoders elsewhere. Inventory is independent
        // of execution support for a particular shape or register layout.
        case 0x10: case 0x12: case 0x15: case 0x2d: case 0x2f: case 0x37: case 0x3c:
        case 0x46: case 0x49: case 0x50: case 0x58: case 0x76: case 0x79:
            return;
        default:
            if (event(at, base, "unsupported_indirect_opcode"))
                out << R"(,"opcode":)" << op << R"(,"header":)" << p[0] << '}';
        }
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
            if (depth) {
                ++counts[op];
                nested_packet(p, at, base, op);
            }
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
        std::ranges::sort(memory, {}, &Snapshot::address);
        active.insert(capture.commands.address);
        out << R"({"executed":false,"diagnostic_only":true,"events":[)";
        scan(capture.commands.words, capture.commands.address, 0);
        out << R"(],"truncated":)" << std::boolalpha << truncated << '}';
    }
};
}
