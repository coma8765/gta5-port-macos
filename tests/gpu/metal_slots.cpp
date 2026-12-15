#include "gpu/metal/slots.hpp"

#include <iostream>
#include <source_location>

using namespace ps5::gpu::metal;

namespace {
void check(bool condition, std::source_location where = std::source_location::current()) {
    if (!condition) {
        std::cerr << "Metal slot check failed at " << where.line() << '\n';
        throw std::runtime_error("slot lifecycle");
    }
}

void invalid_config(std::uint64_t session, std::size_t capacity) {
    try {
        Slots slots(session, capacity);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("accepted invalid slot configuration");
}

Ticket schedule(Slots& slots, std::uint64_t sequence) {
    const auto [status, ticket] = slots.reserve(sequence);
    check(status == Admission::accepted && ticket.sequence == sequence);
    check(slots.state(ticket) == SlotState::reserved);
    check(!slots.complete(ticket) && !slots.retire(ticket));
    check(slots.schedule(ticket));
    check(slots.state(ticket) == SlotState::scheduled);
    check(!slots.schedule(ticket) && !slots.rollback(ticket) && !slots.retire(ticket));
    return ticket;
}

void stale(Slots& slots, Ticket ticket) {
    const auto before = slots.occupancy();
    check(slots.state(ticket) == SlotState::stale);
    check(!slots.schedule(ticket) && !slots.rollback(ticket));
    check(!slots.complete(ticket) && !slots.complete(ticket, false));
    check(!slots.retire(ticket) && slots.occupancy() == before);
}

void reordered() {
    Slots slots(77);
    check(slots.capacity() == 2 && !slots.stopped());
    const auto first = schedule(slots, 1);
    const auto second = schedule(slots, 2);
    check(first.slot != second.slot && slots.occupancy() == 2 && slots.peak() == 2);
    check(slots.reserve(3).status == Admission::busy);
    check(slots.complete(second));
    check(!slots.complete(second, false) && slots.state(second) == SlotState::completed);
    // The GPU finished the newer frame. The consumer still holds both.
    check(slots.reserve(3).status == Admission::busy);
    check(slots.retire(second));
    const auto third = schedule(slots, 3);
    check(third.slot == second.slot && third.generation != second.generation);
    stale(slots, second);
    for (auto forged : {Ticket{0,3,third.slot,third.generation},
                        Ticket{77,2,third.slot,third.generation},
                        Ticket{77,3,first.slot,third.generation},
                        Ticket{77,3,third.slot,second.generation},
                        Ticket{77,3,std::size_t(-1),third.generation}})
        stale(slots, forged);
    check(slots.complete(first, false));
    check(!slots.complete(first) && slots.state(first) == SlotState::failed);
    check(slots.reserve(4).status == Admission::busy);
    check(slots.retire(first) && !slots.retire(second));
    check(slots.complete(third) && slots.retire(third));
    check(slots.occupancy() == 0 && slots.stalls() == 3);
    check(slots.reserve(3).status == Admission::invalid_sequence);
    check(slots.reserve(1).status == Admission::invalid_sequence);
    check(slots.stalls() == 3);
}

void retry_and_stop() {
    Slots old(8);
    check(old.reserve(0).status == Admission::invalid_sequence);
    const auto [status, failed] = old.reserve(5);
    check(status == Admission::accepted && failed.session == 8);
    check(old.reserve(6).status == Admission::busy);
    check(old.rollback(failed) && old.occupancy() == 0);
    const auto retry = schedule(old, 5);
    check(failed.slot == retry.slot && failed.generation != retry.generation);
    stale(old, failed);
    const auto pending = old.reserve(6);
    check(pending.status == Admission::accepted);
    old.stop();
    old.stop();
    check(old.stopped() && old.occupancy() == 1);
    stale(old, pending.ticket);
    check(old.reserve(7).status == Admission::stopped);

    Slots fresh(9);
    const auto current = schedule(fresh, 5);
    check(current.sequence == failed.sequence && current.slot == failed.slot &&
          current.generation == failed.generation);
    stale(fresh, failed);
    stale(fresh, retry);
    stale(old, current);
    check(old.complete(retry) && old.retire(retry));
    check(old.occupancy() == 0 && old.reserve(8).status == Admission::stopped);
    check(fresh.complete(current));
    fresh.stop();
    check(fresh.occupancy() == 1 && fresh.retire(current));
}

void saturation(std::size_t capacity) {
    Slots slots(1, capacity);
    std::array<Ticket, 3> tickets{};
    std::uint64_t sequence{};
    for (unsigned round = 0; round < 1000; ++round) {
        for (std::size_t i = 0; i < capacity; ++i) {
            const auto old = tickets[i];
            tickets[i] = schedule(slots, ++sequence);
            stale(slots, old);
        }
        check(slots.reserve(sequence + 1).status == Admission::busy);
        for (std::size_t i = capacity; i; --i)
            check(slots.complete(tickets[i - 1], round % 2 == 0));
        check(slots.occupancy() == capacity);
        for (std::size_t i = 0; i < capacity; ++i) check(slots.retire(tickets[i]));
    }
    check(slots.peak() == capacity && slots.stalls() == 1000 && slots.occupancy() == 0);
    const auto last = schedule(slots, std::numeric_limits<std::uint64_t>::max());
    check(slots.complete(last) && slots.retire(last));
    check(slots.reserve(1).status == Admission::invalid_sequence);
}
}

int main() try {
    invalid_config(0, 2);
    invalid_config(1, 0);
    invalid_config(1, 4);
    reordered();
    retry_and_stop();
    for (auto capacity : {1, 2, 3}) saturation(capacity);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
