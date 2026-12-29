#pragma once

#include <array>
#include <cstdint>

namespace ps5::cpu::cold {

enum class Mutation { write, map, rollback, protect, unmap, unknown };
enum class Impact { overlap, disjoint, unknown };

// Paused owner only. No allocation, synchronization or permission decision
// at a mapping commit. Loss of diagnostic history yields unknown impact.
struct Mutations {
    struct Event { uint64_t start, size; };
    std::array<Event, 1024> ring{};
    uint64_t serial{}, writes{}, maps{}, rollbacks{}, rights{}, unmaps{}, unknown{};

    void record(Mutation type, uint64_t start, uint64_t size) noexcept {
        switch (type) {
        case Mutation::write: ++writes; break;
        case Mutation::map: ++maps; break;
        case Mutation::rollback: ++rollbacks; break;
        case Mutation::protect: ++rights; break;
        case Mutation::unmap: ++unmaps; break;
        case Mutation::unknown: ++unknown; size = 0; break;
        }
        ring[serial++ % ring.size()] = {start, size};
    }

    Impact since(uint64_t prior, uint64_t start, uint64_t end) const {
        if (serial - prior > ring.size() || prior == serial || end <= start) return Impact::unknown;
        auto result = Impact::disjoint;
        for (; prior < serial; ++prior) {
            const auto event = ring[prior % ring.size()];
            if (!event.size) result = Impact::unknown;
            else if (event.start < end && (event.start >= start || start-event.start < event.size))
                return Impact::overlap;
        }
        return result;
    }
};
}
