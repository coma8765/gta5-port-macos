#pragma once

#include "arm_native.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string_view>

namespace ps5::cpu::arm_native {

// Exclusive dispatcher only. A batch ends before a possible grant change.
// No payload, resolver, callback or output inside the timed loops.
class WindowReplay {
    struct Probe {
        uint64_t address;
        uint8_t* resolved;
        unsigned width;
        bool write;
    };
    std::array<Probe, 512> probes{};
    size_t used{};
    uint64_t first_grant{};
    uint32_t seed{0x97a42c31};
    static constexpr unsigned passes = 32;

    static uint8_t* lookup(WindowCache& windows, FexMemory& memory, const Probe& p) {
        auto& slot = windows.select(p.address);
        return p.write ? slot.hit<true>(memory, p.address, p.width)
                       : slot.hit<false>(memory, p.address, p.width);
    }

    template<bool Checked>
    [[gnu::noinline]] uint64_t run(WindowCache& windows, FexMemory& memory) const {
        uint64_t sum{};
        for (unsigned pass = 0; pass < passes; ++pass) {
            // Reload the same records on every pass, even under LTO.
            asm volatile("" ::: "memory");
            for (size_t i = 0; i < used; ++i) {
                const auto& p = probes[i];
                // Match record loads, including mode and resolved pointer.
                asm volatile("" : : "r"(p.address), "r"(p.width), "r"(p.write), "r"(p.resolved));
                auto* result = Checked ? lookup(windows, memory, p) : p.resolved;
                sum += reinterpret_cast<uintptr_t>(result);
            }
        }
        return sum;
    }

    static uint64_t now() {
        timespec ts{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) return 0;
        return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
    }

    bool measure(WindowCache& windows, FexMemory& memory) {
        // The same address may have been granted again in a new epoch.
        // A batch cannot survive any refill, even of its first slot.
        if (windows.select(probes[0].address).grant != first_grant) return false;
        uint64_t expected{};
        for (size_t i = 0; i < used; ++i) {
            const auto& p = probes[i];
            auto* current = lookup(windows, memory, p);
            if (!current || current != p.resolved) return false;
            expected += reinterpret_cast<uintptr_t>(p.resolved);
        }
        uint64_t elapsed[2]{};
        for (unsigned round = 0; round < 4; ++round) {
            const bool checked = (round == 0 || round == 3) != bool(stats.batches & 1);
            const auto begin = now();
            const auto sum = checked ? run<true>(windows, memory) : run<false>(windows, memory);
            const auto end = now();
            if (!begin || end <= begin || sum != expected * passes) return false;
            elapsed[checked] += end - begin;
        }
        stats.control_ns += elapsed[0];
        stats.checked_ns += elapsed[1];
        stats.measured += used;
        ++stats.batches;
        return true;
    }

    void clear() noexcept {
        std::fill_n(probes.begin(), used, Probe{});
        used = 0;
        first_grant = 0;
    }

public:
    struct Totals {
        uint64_t dispatches{}, sampled{}, stack{}, fixed{}, direct{}, misses{}, denied{};
        uint64_t hits{}, short_hits{}, rejected{}, batches{}, measured{}, checked_ns{}, control_ns{};
    } stats;

    static bool enabled() {
        const auto* value = std::getenv("PS5_ARM_WINDOW_REPLAY");
        return value && std::string_view(value) == "1";
    }

    bool sample() {
        ++stats.dispatches;
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        if (seed & 127) return false;
        ++stats.sampled;
        return true;
    }

    void flush(WindowCache& windows, FexMemory& memory) {
        if (used < 64) stats.short_hits += used;
        else if (!measure(windows, memory)) stats.rejected += used;
        clear();
    }

    void reject_pending() noexcept {
        if (!used) return;
        stats.rejected += used;
        clear();
    }

    template<bool Write>
    void before_excluded(WindowCache& windows, FexMemory& memory, uint64_t address, unsigned width) {
        if (used && !windows.select(address).hit<Write>(memory, address, width))
            flush(windows, memory);
    }

    template<bool Write>
    uint8_t* access(WindowCache& windows, FexMemory& memory, uint64_t address, unsigned width) {
        auto& slot = windows.select(address);
        const bool hot = slot.hit<Write>(memory, address, width) != nullptr;
        if (!hot) flush(windows, memory);
        // Replay times primary hits only. A secondary probe can refill a
        // different slot, so keep the same flush boundary on primary misses.
        auto* result = windows.access<Write>(memory, address, width);
        if (hot) {
            if (!used) first_grant = slot.grant;
            ++stats.hits;
            probes[used++] = {address, result, width, Write};
            if (used == probes.size()) flush(windows, memory);
        } else {
            ++stats.misses;
            stats.denied += !result;
        }
        return result;
    }

    void report(uint64_t frame) {
        const auto& s = stats;
        std::fprintf(stderr, "ARM_WINDOW %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                     frame, s.dispatches, s.sampled, s.stack, s.fixed, s.direct, s.misses, s.denied,
                     s.hits, s.short_hits, s.rejected, s.batches, s.measured, s.measured * passes * 2,
                     s.checked_ns, s.control_ns);
        stats = {};
    }
};
}
