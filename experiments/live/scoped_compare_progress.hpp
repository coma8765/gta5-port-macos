#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string_view>

namespace ps5::runtime::live_profile {
// Observes completed comparisons without reading guest memory. Guest pointers
// are used only for equality and ordering inside this host session.
class ScopedCompareProgress {
    struct Pair {
        uint64_t left{}, right{};
        bool operator==(const Pair&) const = default;
    };
    struct Window {
        unsigned calls{}, lt{}, eq{}, gt{}, repeats{}, left_up{}, left_down{}, right_up{}, right_down{};
        std::array<unsigned, 4> limits{};
        std::array<Pair, 64> pairs{};
        unsigned distinct{};
        Pair previous{};
        void add(Pair p, bool bounded, uint64_t n, uint32_t result) {
            if (calls++) {
                repeats += p == previous;
                left_up += p.left > previous.left;
                left_down += p.left < previous.left;
                right_up += p.right > previous.right;
                right_down += p.right < previous.right;
            }
            previous = p;
            if (!result) ++eq;
            else if (result >> 31) ++lt;
            else ++gt;
            if (bounded) ++limits[n == 0 ? 0 : n <= 16 ? 1 : n <= 256 ? 2 : 3];
            if (distinct < pairs.size()) {
                for (unsigned i = 0; i < distinct; ++i) if (pairs[i] == p) return;
                pairs[distinct++] = p;
            }
        }
    };
    struct Site {
        uint64_t caller{}, id{}, last_batch{};
        unsigned thread{}, op{};
        Window window;
    };
    static constexpr std::array<std::string_view, 4> nids{
        "Ovb2dSJOAuE", "AV6ipCNa4Rw", "aesyjrHVWy4", "pXvbDfchu6k"};
    static constexpr std::array names{"strcmp", "strcasecmp", "strncmp", "strncasecmp"};
    std::array<Site, 64> sites{};
    unsigned used{}, calls{}, dropped{};
    uint64_t first{}, last{}, sequence{}, assigned{};
    std::FILE* output;

    void flush() noexcept {
        if (!calls) return;
        ++sequence;
        for (unsigned i = 0; i < used; ++i) {
            auto& site = sites[i];
            auto& w = site.window;
            if (!w.calls) continue;
            std::fprintf(output, "COMPARE_PROGRESS batch=%llu first=%llu last=%llu site=%llu thread=%u op=%s "
                "calls=%u lt=%u eq=%u gt=%u pairs=%u repeats=%u left_up=%u left_down=%u right_up=%u right_down=%u "
                "limits=%u,%u,%u,%u\n",
                sequence, first, last, site.id, site.thread, names[site.op], w.calls, w.lt, w.eq, w.gt,
                w.distinct, w.repeats, w.left_up, w.left_down, w.right_up, w.right_down,
                w.limits[0], w.limits[1], w.limits[2], w.limits[3]);
            site.last_batch = sequence;
            w = {};
        }
        if (dropped) std::fprintf(output, "COMPARE_OVERFLOW batch=%llu first=%llu last=%llu dropped=%u\n",
                                  sequence, first, last, dropped);
        calls = dropped = 0;
    }
public:
    explicit ScopedCompareProgress(std::FILE* stream) : output(stream) {}
    ~ScopedCompareProgress() { flush(); }
    static std::unique_ptr<ScopedCompareProgress> open() {
        const auto* flag = std::getenv("PS5_TRACE_COMPARISONS");
        if (!flag || std::string_view(flag) != "1") return {};
        return std::unique_ptr<ScopedCompareProgress>(new (std::nothrow) ScopedCompareProgress(stderr));
    }

    void observe(uint64_t flips, unsigned thread, uint64_t caller, std::string_view nid,
                 const cpu::Registers& regs, uint64_t result) noexcept {
        if (calls && flips / 128 != first / 128) flush();
        unsigned op = 0;
        while (op < nids.size() && nid != nids[op]) ++op;
        if (op == nids.size()) return;
        if (!calls) first = flips;
        last = flips;
        unsigned i = 0;
        while (i < used && (sites[i].caller != caller || sites[i].thread != thread || sites[i].op != op)) ++i;
        if (i == used) {
            if (used < sites.size()) ++used;
            else {
                // Never evict unreported observations. Prefer the oldest inactive group.
                for (unsigned j = 0; j < used; ++j)
                    if (!sites[j].window.calls && (i == used || sites[j].last_batch < sites[i].last_batch))
                        i = j;
            }
            if (i != used) sites[i] = {.caller=caller, .id=++assigned, .thread=thread, .op=op};
        }
        if (i == used) ++dropped;
        else sites[i].window.add({regs.rdi, regs.rsi}, op >= 2, regs.rdx, uint32_t(result));
        if (++calls == 32768) flush();
    }
};
}
