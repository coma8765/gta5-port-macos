#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::runtime::live_profile {
// Each engine owner serializes publication. Its one outstanding fence may
// outlive submit() when the renderer runs on a worker. Dropping the last
// copy of an unpublished ticket abandons it without advancing any slot.
class QueueCompletion {
    struct Reservation {
        std::optional<uint32_t> slot;
        bool publishing{};
    };
    std::weak_ptr<Reservation> active;
    std::vector<uint64_t> retired;

public:
    [[nodiscard]] bool busy() const { return !active.expired(); }
    [[nodiscard]] bool flip_pending() const {
        auto pending = active.lock();
        return pending && pending->slot.has_value();
    }

    explicit QueueCompletion(std::size_t slots) : retired(slots) {}
    QueueCompletion(const QueueCompletion&) = delete;
    QueueCompletion& operator=(const QueueCompletion&) = delete;

    // Only retired values are durable. A borrowed reservation or a write in
    // progress would make the boundary ambiguous.
    template<class A> void checkpoint(A& ar, uint64_t submissions) {
        if (busy()) throw std::runtime_error("checkpoint_queue_busy");
        for (auto& count : retired) {
            ar(count);
            if (count > submissions) throw std::runtime_error("checkpoint_queue_retired");
            submissions -= count;
        }
    }

    class Ticket {
        friend class QueueCompletion;
        std::shared_ptr<Reservation> owner;
        Ticket(std::shared_ptr<Reservation> reservation, uint64_t slot, uint64_t wait)
            : owner(std::move(reservation)), slot_ticket(slot), wait_ticket(wait) {}
    public:
        const uint64_t slot_ticket, wait_ticket;
    };

    [[nodiscard]] Ticket reserve(std::optional<uint32_t> slot = {}, std::optional<uint32_t> wait = {}) {
        if (slot && *slot >= retired.size()) throw std::runtime_error("invalid_live_flip_slot");
        if (wait && *wait >= retired.size()) throw std::runtime_error("invalid_live_rendering_wait");
        if (auto pending = active.lock()) {
            if (slot && slot == pending->slot) throw std::runtime_error("live_flip_slot_still_reserved");
            if (wait && wait == pending->slot) throw std::runtime_error("live_rendering_wait_pending");
            throw std::runtime_error("queue_completion_pending");
        }
        if (slot && retired[*slot] == UINT64_MAX) throw std::runtime_error("flip_ticket_overflow");
        const auto next = slot ? retired[*slot] + 1 : 0;
        // A terminal wait after a flip names the new reservation on that slot.
        const auto fence = wait ? (wait == slot ? next : retired[*wait]) : 0;
        auto owner = std::make_shared<Reservation>(slot);
        active = owner;
        return Ticket(std::move(owner), next, fence);
    }

    // Validate ownership before touching UMA. A failed publication consumes
    // its ticket, but neither retires a slot nor signals display completion.
    template<class Write, class Flip = decltype([](uint32_t) {})>
    void publish(const Ticket& ticket, Write&& write, Flip&& flip = {}) {
        auto pending = active.lock();
        if (!pending || pending != ticket.owner || pending->publishing)
            throw std::runtime_error("stale_queue_completion");
        pending->publishing = true;
        try {
            write();
        } catch (...) {
            active.reset();
            throw;
        }
        if (pending->slot) retired[*pending->slot] = ticket.slot_ticket;
        active.reset();
        if (pending->slot) flip(*pending->slot);
    }
};
}
