#include "gpu/metal/executor.hpp"

#include <mutex>
#include <vector>

namespace ps5::gpu::metal {
struct Executor::State {
    std::mutex mutex;
    Slots slots;
    std::vector<std::unique_ptr<BatchRenderer>> renderers;

    State(id<MTLDevice> device, std::uint64_t session, std::size_t capacity)
        : slots(session, capacity) {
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
    std::lock_guard lock(owner->mutex);
    const auto reservation = owner->slots.reserve(sequence);
    if (reservation.status != Admission::accepted) return reservation;
    const auto ticket = reservation.ticket;
    try {
        auto callback = ^(uint64_t token, id<MTLTexture> texture, double seconds, NSError* error) {
            {
                std::lock_guard guard(owner->mutex);
                if (token != ticket.generation || !owner->slots.complete(ticket, !error)) return;
            }
            completion(ticket, texture, seconds, error);
        };
        if (batch.submit(*owner->renderers[ticket.slot], ticket.generation, callback))
            throw Error{"executor_submission_failed", 0};
    } catch (...) {
        owner->slots.rollback(ticket);
        throw;
    }
    // Neither stop nor the Metal completion can observe the transition
    // between command buffer commit and publishing the scheduled ticket.
    owner->slots.schedule(ticket);
    return reservation;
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
    for (const auto& renderer : state->renderers) total += renderer->stats();
    return total;
}
}
