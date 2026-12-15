#pragma once
#include "gpu/metal/slots.hpp"
#include <optional>
#include <stop_token>

namespace ps5::macos {
// Only the session's serial producer runs Job. It can outlive the main-
// thread owner and never needs a pointer back to the session.
class FrameProducer {
    std::stop_source cancellation;

public:
    struct Job {
        std::stop_token stop;

        std::optional<gpu::metal::Reservation> run(auto prepare, auto submit) const {
            if (stop.stop_requested()) return {};
            auto batch = prepare();
            if (stop.stop_requested()) return {};
            // Once submission starts, preserve its result and completion.
            // The existing lease must still drain if cancellation races it.
            return submit(*batch);
        }
    };

    uint64_t queued{}, submitted{};
    Job enqueue() {
        ++queued;
        return {cancellation.get_token()};
    }
    void cancel() { cancellation.request_stop(); }
    bool accepted(uint64_t sequence) {
        if (sequence > queued || sequence != submitted + 1) return false;
        ++submitted;
        return true;
    }
};
}
