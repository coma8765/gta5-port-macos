#pragma once

#include "runtime/agc_dynamic.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::runtime {

// Packet agreement measures coverage only. Resources can still change after a draw.
class DrawTimeline {
    struct Entry {
        uint64_t packet, production, commit;
        uint32_t count;
    };
    std::vector<Entry> entries;
    std::string line;
    uint64_t generation{}, dcb{}, bottom{}, top{}, cursor{};
    uint64_t activation{}, handoff{};
    bool invalid{}, truncated{};

public:
    static constexpr size_t limit = 4096;
    static bool requested(const char* value) { return value && std::string_view(value) == "1"; }
    static uint64_t now() {
        using namespace std::chrono;
        return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    }
    DrawTimeline() {
        entries.reserve(limit);
        line.reserve(512 + 42 * limit);
    }
    void reset() {
        entries.clear();
        activation = handoff = 0;
        invalid = truncated = false;
    }
    void activate(const DynamicCaptureBaseline& b) {
        reset();
        activation = now();
        generation = b.generation;
        dcb = b.dcb;
        bottom = b.bottom;
        top = b.top;
        cursor = b.cursor;
    }
    void commit(const DynamicDrawToken& draw, uint64_t production) {
        const auto end = now();
        if (entries.size() == limit) {
            truncated = true;
            return;
        }
        const auto packet = draw.draw_packet;
        if (!activation || handoff || draw.generation != generation || draw.dcb != dcb ||
            draw.bottom != bottom || draw.top != top || packet < cursor || packet % 4 ||
            packet > UINT64_MAX - 12 || draw.draw_end != packet + 12 ||
            draw.draw_end > draw.up || draw.up > top ||
            production < activation || end < production ||
            (!entries.empty() && (packet < entries.back().packet + 12 || production < entries.back().commit))) {
            invalid = true;
            return;
        }
        entries.push_back({packet, production, end, draw.draw_count});
    }
    void submit() {
        if (handoff) invalid = true;
        handoff = now();
    }

    struct Coverage {
        size_t total{}, matched{}, preexisting{};
        bool complete{};
        const char* failure{"packet_boundary"};
    };
    Coverage match(const gpu::WordBuffer& commands, uint64_t current,
                   const std::optional<DynamicCaptureBaseline>& baseline) const {
        const auto& words = commands.words;
        const bool same = activation && baseline && generation == current && baseline->generation == current &&
            baseline->dcb == dcb && baseline->bottom == bottom && baseline->top == top &&
            baseline->cursor == cursor && commands.address == bottom && bottom <= cursor && cursor <= top &&
            words.size() <= (top - bottom) / 4 && baseline->words.size() <= words.size() &&
            cursor - bottom == baseline->words.size() * 4 &&
            std::equal(baseline->words.begin(), baseline->words.end(), words.begin());
        Coverage result;
        size_t next = 0;
        for (size_t i = 0; i < words.size();) {
            const auto header = words[i];
            if (header == 0x80000000u) { ++i; continue; }
            if (header >> 30 != 3) return result;
            const size_t length = 2 + ((header >> 16) & 0x3fff);
            if (length > words.size() - i) return result;
            if (same && i < baseline->words.size() && i + length > baseline->words.size()) return result;
            if (((header >> 8) & 0xff) == 0x2d) {
                ++result.total;
                if (same && i < baseline->words.size()) ++result.preexisting;
                else if (same && next < entries.size()) {
                    const auto& entry = entries[next];
                    if (entry.packet == bottom + i * 4) {
                        ++next;
                        if (header == 0xc0012d00 && words[i + 1] == entry.count && words[i + 2] == 2)
                            ++result.matched;
                    }
                }
            }
            i += length;
        }
        result.failure = !same ? "baseline_or_generation" :
                         !handoff ? "missing_handoff" :
                         invalid ? "invalid_token_or_order" :
                         truncated ? "capacity" :
                         result.preexisting ? "preexisting_draw" :
                         !result.total ? "no_draw" :
                         result.total != result.matched || result.matched != entries.size()
                             ? "missing_or_mismatched_draw" : nullptr;
        result.complete = !result.failure;
        return result;
    }

    void emit(const gpu::SubmissionCapture& capture, uint64_t begin, uint64_t current,
              const std::optional<DynamicCaptureBaseline>& baseline) {
        const auto coverage = match(capture.commands, current, baseline);
        line = "DRAW_TIMELINE {\"sequence\":";
        auto number = [&](uint64_t value) {
            char digits[20];
            line.append(digits, std::to_chars(digits, digits + sizeof digits, value).ptr);
        };
        number(capture.sequence);
        line += ",\"activation_ns\":"; number(activation);
        line += ",\"handoff_ns\":"; number(handoff);
        line += ",\"capture_begin_ns\":"; number(begin);
        auto times = [&](auto field) {
            line += '[';
            for (size_t i = 0; i < entries.size(); ++i) {
                if (i) line += ',';
                number(entries[i].*field);
            }
            line += ']';
        };
        line += ",\"production_ns\":"; times(&Entry::production);
        line += ",\"commit_ns\":"; times(&Entry::commit);
        line += ",\"total_draws\":"; number(coverage.total);
        line += ",\"matched_draws\":"; number(coverage.matched);
        line += ",\"preexisting_draws\":"; number(coverage.preexisting);
        if (coverage.failure) {
            line += ",\"failure\":\"";
            line += coverage.failure;
            line += '"';
        }
        line += coverage.complete ? ",\"complete\":true" : ",\"complete\":false";
        line += truncated ? ",\"truncated\":true}\n" : ",\"truncated\":false}\n";
        std::fwrite(line.data(), 1, line.size(), stderr);
    }
};
}
