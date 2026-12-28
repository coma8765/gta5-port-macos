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

struct PlanningStats {
    size_t prefixes{}, mutations{}, consumed{}, rejected{}, canceled{}, dropped{}, full{}, late{};
    uint64_t snapshot_ns{}, worker_ns{}, queue_ns{}, overlap_ns{}, overlapping{};
};

// Packet agreement measures coverage only. Resources can still change after a draw.
class DrawTimeline {
    struct Entry {
        uint64_t packet, production, commit;
        uint32_t count;
    };
    std::vector<Entry> entries;
    struct Interval { uint64_t start, end; };
    std::vector<Interval> execution;
    std::string line;
    uint64_t generation{}, dcb{}, bottom{}, top{}, cursor{};
    uint64_t activation{}, handoff{};
    bool invalid{}, truncated{};

public:
    PlanningStats planning;
    static constexpr size_t limit = 4096;
    void ran(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) {
        if (entries.empty() || handoff || execution.size() == gpu::max_submission_words) return;
        auto ns = [](auto t) -> uint64_t {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
        };
        execution.push_back({ns(start), ns(end)});
    }
    // Count only the intersection with observed guest engine calls. Queue
    // delay, other services and the wait for the preceding frame earn no credit.
    void overlap(uint64_t start, uint64_t end) {
        if (!handoff || end > handoff || start >= end) return;
        auto it = std::ranges::upper_bound(execution, start, {}, &Interval::end);
        const auto before = planning.overlap_ns;
        for (; it != execution.end() && it->start < end; ++it)
            planning.overlap_ns += std::min(end, it->end) - std::max(start, it->start);
        planning.overlapping += before != planning.overlap_ns;
    }
    static bool requested(const char* value) { return value && std::string_view(value) == "1"; }
    static uint64_t now() {
        using namespace std::chrono;
        return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    }
    DrawTimeline() {
        entries.reserve(limit);
        execution.reserve(gpu::max_submission_words);
        line.reserve(512 + 42 * limit);
    }
    void reset() {
        entries.clear();
        execution.clear();
        planning = {};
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
    void submit(uint64_t cutoff = now()) {
        if (handoff) invalid = true;
        handoff = cutoff;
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
        auto field = [&](const char* name, uint64_t value) {
            line += ",\""; line += name; line += "\":"; number(value);
        };
        const auto lead = [&](uint64_t start) { return start && start <= handoff ? handoff - start : 0; };
        field("production_to_submit_ns", entries.empty() ? 0 : lead(entries.front().production));
        field("eligible_ns", entries.empty() ? 0 : lead(entries.front().commit));
        field("complete_prefixes", planning.prefixes);
        field("mutations", planning.mutations);
        field("snapshot_ns", planning.snapshot_ns);
        field("worker_ns", planning.worker_ns);
        field("queue_ns", planning.queue_ns);
        field("overlap_ns", planning.overlap_ns);
        field("overlapping", planning.overlapping);
        field("consumed", planning.consumed);
        field("rejected", planning.rejected);
        field("canceled", planning.canceled);
        field("dropped", planning.dropped);
        field("full", planning.full);
        field("late", planning.late);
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
