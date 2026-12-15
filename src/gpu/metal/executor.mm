#include "gpu/metal/executor.hpp"

#include <exception>
#include <mutex>
#include <vector>

namespace ps5::gpu::metal {
struct Executor::State {
    std::mutex mutex;
    Slots slots;
    std::vector<std::unique_ptr<BatchRenderer>> renderers;
    std::vector<CacheStats> snapshots;

    State(id<MTLDevice> device, std::uint64_t session, std::size_t capacity)
        : slots(session, capacity), snapshots(capacity) {
        for (std::size_t i = 0; i < capacity; ++i)
            renderers.push_back(std::make_unique<BatchRenderer>(device));
    }
};

Executor::Executor(id<MTLDevice> device, std::uint64_t session, std::size_t capacity)
    : state(std::make_shared<State>(device, session, capacity)) {}

Reservation Executor::submit(std::uint64_t sequence, const ObservedBatch& batch,
                             Completion completion) {
    if (!completion) throw Error{"missing_executor_completion", 0};
    auto owner = state;
    const auto reservation = [&] {
        std::lock_guard lock(owner->mutex);
        return owner->slots.reserve(sequence);
    }();
    if (reservation.status != Admission::accepted) return reservation;

    // Slots permits one reservation. Only its owner accesses this renderer
    // until commit or rollback. Stop closes admission before releasing it,
    // so even cancelled encoding cannot race a new user of the slot.
    const auto ticket = reservation.ticket;
    auto& renderer = *owner->renderers[ticket.slot];
    @autoreleasepool {
        BatchRenderer::Pending pending;
        std::exception_ptr failure;
        try {
            if (batch.prepare(renderer, ticket.generation, pending))
                throw Error{"executor_submission_failed", 0};
        } catch (...) {
            failure = std::current_exception();
        }
        const auto snapshot = renderer.stats();
        auto callback = ^(uint64_t token, id<MTLTexture> texture, double seconds, NSError* error) {
            {
                std::lock_guard guard(owner->mutex);
                if (token != ticket.generation || !owner->slots.complete(ticket, !error)) return;
            }
            completion(ticket, texture, seconds, error);
        };

        // Publish cache counters and decide admission in one short critical
        // section. Completion cannot see the gap between commit and schedule.
        std::lock_guard lock(owner->mutex);
        owner->snapshots[ticket.slot] = snapshot;
        if (owner->slots.stopped()) return {Admission::stopped, {}};
        if (failure) {
            owner->slots.rollback(ticket);
            std::rethrow_exception(failure);
        }
        renderer.commit(pending, ticket.generation, callback);
        owner->slots.schedule(ticket);
        return reservation;
    }
}

bool Executor::retire(Ticket ticket) {
    std::lock_guard lock(state->mutex);
    const auto current = state->slots.state(ticket);
    if (current != SlotState::completed && current != SlotState::failed) return false;
    if (!state->renderers[ticket.slot]->retire(ticket.generation)) return false;
    return state->slots.retire(ticket);
}

void Executor::stop() {
    std::lock_guard lock(state->mutex);
    state->slots.stop();
}

bool Executor::stopped() const {
    std::lock_guard lock(state->mutex);
    return state->slots.stopped();
}

std::size_t Executor::capacity() const {
    return state->slots.capacity();
}

std::size_t Executor::occupancy() const {
    std::lock_guard lock(state->mutex);
    return state->slots.occupancy();
}

std::size_t Executor::peak() const {
    std::lock_guard lock(state->mutex);
    return state->slots.peak();
}

std::uint64_t Executor::stalls() const {
    std::lock_guard lock(state->mutex);
    return state->slots.stalls();
}

CacheStats Executor::stats() const {
    std::lock_guard lock(state->mutex);
    CacheStats total;
    for (const auto& snapshot : state->snapshots) total += snapshot;
    return total;
}
}
