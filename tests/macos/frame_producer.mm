#include "FrameProducer.hpp"
#include <dispatch/dispatch.h>

#include <cstdio>
#include <memory>

using ps5::macos::FrameProducer;
using namespace ps5::gpu::metal;

static void check(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

int main() try {
    // Suspend before dispatch. No discarded session can begin preparation
    // until every stop request and the replacement job have been queued.
    auto queue = dispatch_queue_create("frame.producer.test", DISPATCH_QUEUE_SERIAL);
    dispatch_suspend(queue);
    unsigned built = 0, attempts = 0;
    auto submit = [&](int value) {
        ++attempts;
        return Reservation{Admission::accepted, {uint64_t(value), 1, 0, 1}};
    };
    auto enqueue = [&](FrameProducer& session, int value) {
        auto job = session.enqueue();
        auto prepare = [&, value] {
            ++built;
            return std::make_unique<int>(value);
        };
        dispatch_async(queue, ^{ job.run(prepare, submit); });
    };
    for (unsigned i = 1; i <= 12; ++i) {
        FrameProducer discarded;
        enqueue(discarded, i);
        enqueue(discarded, i);
        discarded.cancel();
    }
    FrameProducer active;
    enqueue(active, 13);
    dispatch_resume(queue);
    dispatch_sync(queue, ^{});
    check(built == 1 && attempts == 1, "obsolete producer work ran after restart");
    check(active.queued == 1 && active.submitted == 0, "queued work reported as submitted");
    check(active.accepted(1) && active.submitted == 1 && !active.accepted(1), "admission count");

    FrameProducer cancelled;
    auto current = cancelled.enqueue();
    auto result = current.run([&] {
        cancelled.cancel();
        return std::make_unique<int>(14);
    }, submit);
    check(!result && attempts == 1 && !cancelled.submitted, "submitted after preparation was cancelled");

    FrameProducer rejected;
    auto reservation = rejected.enqueue().run([] { return std::make_unique<int>(15); },
        [](int) { return Reservation{Admission::busy, {}}; });
    check(reservation && reservation->status == Admission::busy && !rejected.submitted,
          "rejected submission counted");

    // Stop during admission cannot suppress a committed ticket. Complete
    // and retire through the same slot model used by the Metal executor.
    FrameProducer committed;
    Slots slots(16);
    auto accepted = committed.enqueue().run([] { return std::make_unique<int>(1); },
        [&](int sequence) {
            auto r = slots.reserve(sequence);
            check(slots.schedule(r.ticket), "failed to schedule ticket");
            committed.cancel();
            slots.stop();
            return r;
        });
    check(accepted && accepted->status == Admission::accepted &&
          slots.complete(accepted->ticket, true) && slots.retire(accepted->ticket) && !slots.occupancy(),
          "cancellation lost admitted work");
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
