#pragma once
#include "gpu/metal/cache_stats.hpp"
#include "gpu/metal/observed_batch.hpp"
#include "gpu/metal/slots.hpp"

#include <memory>

namespace ps5::gpu::metal {
// A session owns one renderer and its texture cache per slot. Use a fresh
// nonzero session on restart. Public methods serialize CPU access, including
// encoding, but never wait for a GPU or a texture consumer.
class Executor {
    struct State;
    std::shared_ptr<State> state;

public:
    using Completion = void (^)(Ticket, id<MTLTexture>, double gpu_seconds, NSError*);

    Executor(id<MTLDevice> device, std::uint64_t session, std::size_t capacity = 2);
    Executor(const Executor&) = delete;
    Executor& operator=(const Executor&) = delete;

    // Only accepted work delivers a callback. It can run before submit
    // returns, on a Metal thread, outside the executor lock. Capture owned
    // state in the block: delivery survives destruction of this wrapper.
    // A precommit error throws and leaves the sequence available for retry.
    Reservation submit(std::uint64_t sequence, const ObservedBatch&, Completion);

    // Retire once after the last consumer of the read-only output finishes,
    // or after receiving a GPU error with no texture. No further consumers
    // may access the texture after successful retirement.
    bool retire(Ticket);
    void stop(); // Close admission, preserving committed deliveries and leases.
    bool stopped() const;
    std::size_t capacity() const;
    std::size_t occupancy() const;
    std::size_t peak() const;
    std::uint64_t stalls() const;
    CacheStats stats() const;
};
}
