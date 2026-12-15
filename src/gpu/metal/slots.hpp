#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace ps5::gpu::metal {
struct Ticket {
    std::uint64_t session{}, sequence{};
    std::size_t slot{};
    std::uint64_t generation{};
    bool operator==(const Ticket&) const = default;
};

enum class Admission { accepted, busy, stopped, invalid_sequence };
struct Reservation {
    Admission status;
    Ticket ticket;
};

enum class SlotState { stale, reserved, scheduled, completed, failed };

// One owner per queue. Supply a distinct nonzero session ID on restart.
// The adapter serializes all access, including callbacks, and retains the
// underlying resources until retire succeeds. Slots does not wait for work.
class Slots {
    struct Entry {
        Ticket ticket{};
        SlotState state = SlotState::stale;
    };
    std::array<Entry, 3> entries{};
    const std::uint64_t session;
    const std::size_t limit;
    std::uint64_t scheduled_sequence{}, blocked{};
    std::size_t occupied{}, high_water{};
    bool stopping{};

    void release(Entry& entry) noexcept {
        entry.state = SlotState::stale;
        --occupied;
    }

public:
    explicit Slots(std::uint64_t session_id, std::size_t capacity = 2)
        : session(session_id), limit(capacity) {
        if (!session || !limit || limit > entries.size())
            throw std::invalid_argument("invalid Metal session or slot count");
    }
    Slots(const Slots&) = delete;
    Slots& operator=(const Slots&) = delete;

    std::size_t capacity() const noexcept { return limit; }
    std::size_t occupancy() const noexcept { return occupied; }
    std::size_t peak() const noexcept { return high_water; }
    std::uint64_t stalls() const noexcept { return blocked; }
    bool stopped() const noexcept { return stopping; }

    SlotState state(Ticket t) const noexcept {
        if (t.slot >= limit || t != entries[t.slot].ticket) return SlotState::stale;
        return entries[t.slot].state;
    }

    // Keep a single uncommitted reservation so rollback can retry the same
    // sequence without moving the scheduled sequence backwards.
    [[nodiscard]] Reservation reserve(std::uint64_t sequence) noexcept {
        if (stopping) return {Admission::stopped, {}};
        if (sequence <= scheduled_sequence) return {Admission::invalid_sequence, {}};
        auto free = limit;
        for (std::size_t i = 0; i < limit; ++i) {
            const auto& entry = entries[i];
            if (entry.state == SlotState::reserved) {
                free = limit;
                break;
            }
            if (entry.state == SlotState::stale && free == limit &&
                entry.ticket.generation < std::numeric_limits<std::uint64_t>::max())
                free = i;
        }
        if (free == limit) {
            ++blocked;
            return {Admission::busy, {}};
        }
        auto& entry = entries[free];
        entry.ticket = {session, sequence, free, entry.ticket.generation + 1};
        entry.state = SlotState::reserved;
        if (++occupied > high_water) high_water = occupied;
        return {Admission::accepted, entry.ticket};
    }

    bool rollback(Ticket t) noexcept {
        if (state(t) != SlotState::reserved) return false;
        release(entries[t.slot]);
        return true;
    }

    // Commit the reservation before a completion callback can observe it.
    bool schedule(Ticket t) noexcept {
        if (state(t) != SlotState::reserved) return false;
        entries[t.slot].state = SlotState::scheduled;
        scheduled_sequence = t.sequence;
        return true;
    }

    bool complete(Ticket t, bool success = true) noexcept {
        if (state(t) != SlotState::scheduled) return false;
        entries[t.slot].state = success ? SlotState::completed : SlotState::failed;
        return true;
    }

    // A failed GPU submission also needs an explicit consumer release.
    bool retire(Ticket t) noexcept {
        const auto current = state(t);
        if (current != SlotState::completed && current != SlotState::failed) return false;
        release(entries[t.slot]);
        return true;
    }

    // Stop admission immediately. Committed work still drains normally,
    // including callbacks from before stop, but cannot be recycled here.
    void stop() noexcept {
        stopping = true;
        for (auto& entry : entries)
            if (entry.state == SlotState::reserved) release(entry);
    }
};
}
