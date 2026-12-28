#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <iterator>
#include <map>
#include <vector>

namespace ps5::cpu {

// Called by the owner after successful publication. The stream must outlive
// subsequent guest execution. Host reads and instruction fetches are excluded.
void watch_uma_outputs(Engine&, uint32_t sequence, std::span<const GpuWriteRange> ranges,
                       std::FILE* log = stderr);

// Owner-thread diagnostic. Publish only committed GPU outputs. A read does
// not retire the bytes: later guest reads count until a CPU or GPU overwrite.
// Inclusive endpoints allow a one-byte access at UINT64_MAX.
class UmaReads {
    struct Span {
        uint64_t last, base;
        uint32_t sequence;
    };
    std::map<uint64_t, Span> live;
    std::FILE* log;

    auto first_overlap(uint64_t address) {
        auto it = live.upper_bound(address);
        if (it != live.begin() && std::prev(it)->second.last >= address) --it;
        return it;
    }

    void overwrite(uint64_t address, uint64_t last) {
        auto it = first_overlap(address);
        while (it != live.end() && it->first <= last) {
            const auto prior = it->second;
            if (it->first < address) {
                it->second.last = address - 1;
                ++it;
            } else {
                it = live.erase(it);
            }
            if (prior.last > last) {
                live.emplace_hint(it, last + 1, prior);
                break;
            }
        }
    }

public:
    explicit UmaReads(std::FILE* output = stderr) : log(output) {}

    void publish(uint32_t sequence, uint64_t address, uint64_t size) {
        if (!sequence || !size || size - 1 > UINT64_MAX - address) return;
        const auto last = address + (size - 1);
        overwrite(address, last);
        live.emplace(address, Span{last, address, sequence});
    }

    bool overlaps(uint64_t address, uint64_t size) {
        const auto it = first_overlap(address);
        return size && it != live.end() && (it->first <= address || it->first - address < size);
    }

    void access(uint64_t address, uint64_t size, bool write) {
        if (live.empty() || !size || size - 1 > UINT64_MAX - address) return;
        const auto last = address + (size - 1);
        if (write) return overwrite(address, last);
        for (auto it = first_overlap(address); it != live.end() && it->first <= last; ++it) {
            const auto& span = it->second;
            const auto start = std::max(address, it->first);
            const auto count = std::min(last, span.last) - start + 1;
            std::fprintf(log, "uma_guest_read\t%" PRIu32 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\n",
                         span.sequence, span.base, start - span.base, count);
        }
    }

    std::vector<GpuWriteRange> ranges() const {
        std::vector<GpuWriteRange> result;
        result.reserve(live.size());
        for (const auto& [start, span] : live)
            result.push_back({start, span.last - start + 1});
        return result;
    }
};

}
