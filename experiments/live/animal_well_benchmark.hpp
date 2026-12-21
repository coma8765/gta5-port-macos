#pragma once
#include "progression_input.hpp"
#include "realtime.hpp"

#include <stdexcept>
#include <string>

namespace ps5::runtime::live_profile {
// Only the legacy gameplay harness opts into this script. Verification follows
// capture so a mismatched nonblack frame still leaves diagnostic evidence.
class AnimalWellBenchmark {
    bool advance, record;
    bool menu_seen{};
    std::string intro_digest;
public:
    AnimalWellBenchmark(bool advance, bool record) : advance(advance), record(record) {}

    bool can_defer(gpu::Word sequence, bool compact) const {
        return menu_seen ? advance && !record : sequence < 963 && !(compact && !advance);
    }
    bool intro(const RealtimeFrameTiming& timing) const { return !menu_seen && timing.sequence < 963; }
    bool allow_compact() const { return menu_seen; }

    template<class Digest>
    bool observe(const RealtimeFrameTiming& timing, size_t nonblack_pixels, Digest digest, bool compact = false) {
        if (menu_seen) return !advance || record;
        if (timing.sequence == 962) intro_digest = digest();
        if (timing.sequence == 963 && !nonblack_pixels)
            throw std::runtime_error("realtime_expected_menu_black");
        return !intro(timing) || (compact && !advance);
    }

    // No scripted action means wait for a receipt-bound step command.
    std::optional<StepControl> captured(const RealtimeFrameTiming& timing, size_t nonblack_pixels,
                                        std::string_view digest) {
        if (menu_seen) {
            if (advance) return StepControl::advance;
            return std::nullopt;
        }
        // Verify a complete reference pair. Never accept a tolerance or a
        // mixture of the two devices' intro and menu readbacks.
        const bool known_pair =
            (nonblack_pixels == 4245138 && intro_digest == "e62226092c9a57e85584300ef312ba34a98ab5fcc7a22cf7beb51563b93e1f9a" &&
             digest == "e7b5410b7f7c214510f4e9a35c007c8e3427ecc67e138af3841cc97d17c5ec40") ||
            (nonblack_pixels == 4233724 && intro_digest == "3c356e1178cb630a942c19b21b6be7467a431f6edafc8df54f253d3cef4ce2c2" &&
             digest == "e8dc4f9f81c7d11b68b7a8e125368738007dd92ac174870a1d125e83f4a105ad");
        if (!(timing.sequence == 963 && timing.queue == 1 && timing.slot == 0 && timing.display_ticket == 482 &&
                known_pair))
            throw std::runtime_error("realtime_menu_did_not_match");
        menu_seen = true;
        return StepControl::cross;
    }
};
}
