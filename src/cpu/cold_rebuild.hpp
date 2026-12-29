#pragma once

#include "cold_mutations.hpp"
#include <array>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <vector>

namespace ps5::cpu::cold {

struct CompileCost {
    uint64_t count{}, ns{};
    void add(uint64_t elapsed) { ++count; ns += elapsed; }
};

// Diagnostic histories deliberately survive executable cache eviction.
// A stale slot in the production index alone cannot tell whether an erased
// key has been seen before, or which invalidation affected its bytes.
class NativeRebuilds {
    struct Extent { uint64_t start, end, serial; };
    std::shared_ptr<const Mutations> events;
    std::unordered_map<uint64_t, Extent> history;
    std::vector<Extent> live;
    CompileCost first, overlap, disjoint, unknown, overflow;
    uint64_t lost_overlap{}, lost_disjoint{}, lost_unknown{};
public:
    explicit NativeRebuilds(std::shared_ptr<const Mutations> changes) : events(std::move(changes)) {}

    void invalidate(std::shared_ptr<const Mutations> current) {
        if (current != events) {
            lost_unknown += live.size();
            live.clear();
            history.clear();
            events = std::move(current);
            return;
        }
        for (const auto& old : live) {
            switch (events->since(old.serial, old.start, old.end)) {
            case Impact::overlap: ++lost_overlap; break;
            case Impact::disjoint: ++lost_disjoint; break;
            case Impact::unknown: ++lost_unknown; break;
            }
        }
        live.clear();
    }

    void published(uint64_t key, uint64_t start, uint64_t end, uint64_t elapsed) {
        const Extent fresh{start, end, events->serial};
        live.push_back(fresh);
        auto found = history.find(key);
        if (found == history.end()) {
            if (history.size() >= 262144) return overflow.add(elapsed);
            history.emplace(key, fresh);
            return first.add(elapsed);
        }
        auto& old = found->second;
        switch (events->since(old.serial, old.start, old.end)) {
        case Impact::overlap: overlap.add(elapsed); break;
        case Impact::disjoint: disjoint.add(elapsed); break;
        case Impact::unknown: unknown.add(elapsed); break;
        }
        old = fresh;
    }

    void report(uint64_t frame) const {
        std::fprintf(stderr, "ARM_COLD_CHANGE frame=%llu writes=%llu rx_maps=%llu rights=%llu "
                     "unmaps=%llu rollbacks=%llu unknown=%llu lost_overlap=%llu lost_disjoint=%llu "
                     "lost_unknown=%llu\n", frame, events->writes, events->maps, events->rights,
                     events->unmaps, events->rollbacks, events->unknown, lost_overlap, lost_disjoint, lost_unknown);
        std::fprintf(stderr, "ARM_COLD_REBUILD frame=%llu first=%llu first_ns=%llu overlap=%llu "
                     "overlap_ns=%llu disjoint=%llu disjoint_ns=%llu unknown=%llu unknown_ns=%llu "
                     "overflow=%llu overflow_ns=%llu\n", frame, first.count, first.ns,
                     overlap.count, overlap.ns, disjoint.count, disjoint.ns, unknown.count, unknown.ns,
                     overflow.count, overflow.ns);
    }
};

class CheckedRebuilds {
    struct Sample { uint64_t pc, ns; };
    // Never allocate while FEX calls PreCompile. The dispatcher drains the
    // buffer at owner boundaries, including the final compile of each run.
    std::array<Sample, 4096> pending;
    size_t used{};
    uint64_t compiled{}, elapsed{}, bytes{}, clears{}, known{}, discarded{};
    std::unordered_map<uint64_t, uint64_t> generations;
    CompileCost first, after_clear, same, unresolved;
public:
    void sample(uint64_t count, uint64_t ns, uint64_t emitted, uint64_t last_pc) noexcept {
        if (compiled == count && elapsed == ns && bytes == emitted) return;
        // GenerateIR may count work without publishing a new entry. Never
        // charge stale DebugLastCompiledGuestRip or a batch to one PC.
        if (count == compiled+1 && emitted > bytes && last_pc && used < pending.size())
            pending[used++] = {last_pc, ns-elapsed};
        else {
            unresolved.count += count-compiled;
            unresolved.ns += ns-elapsed;
        }
        compiled = count;
        elapsed = ns;
        bytes = emitted;
    }

    void drain() {
        for (size_t i = 0; i < used; ++i) {
            const auto [pc, ns] = pending[i];
            auto found = generations.find(pc);
            if (found == generations.end()) {
                if (generations.size() >= 262144) {
                    unresolved.add(ns);
                    continue;
                }
                generations.emplace(pc, clears);
                first.add(ns);
                ++known;
            } else if (found->second != clears) {
                found->second = clears;
                after_clear.add(ns);
                ++known;
            } else same.add(ns);
        }
        used = 0;
    }

    void clear() {
        drain();
        ++clears;
        discarded += known;
        known = 0;
    }

    void report(uint64_t frame) {
        drain();
        std::fprintf(stderr, "ARM_CHECKED_REBUILD frame=%llu clears=%llu starts_at_clear=%llu "
                     "first=%llu first_ns=%llu after_clear=%llu after_clear_ns=%llu "
                     "same=%llu same_ns=%llu unresolved=%llu unresolved_ns=%llu\n",
                     frame, clears, discarded, first.count, first.ns, after_clear.count, after_clear.ns,
                     same.count, same.ns, unresolved.count, unresolved.ns);
    }
};
}
