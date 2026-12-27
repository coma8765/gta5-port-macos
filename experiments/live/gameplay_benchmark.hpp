#pragma once
#include "progression_input.hpp"
#include "realtime.hpp"

#include "validation_profile.hpp"
#include <optional>
#include <stdexcept>
#include <string>

namespace ps5::runtime::live_profile {
struct GameplayProfile {
    gpu::Word intro{}, checkpoint{}, queue{}, slot{}, digest_from{};
    uint64_t ticket{};
    StepControl action{};
    struct Pair {
        size_t pixels;
        std::string intro, checkpoint;
        bool operator==(const Pair&) const = default;
    };
    std::vector<Pair> pairs;

    static GameplayProfile parse(std::string_view text) {
        ProfileReader in(text);
        GameplayProfile profile;
        in.check(in.field() == "gameplay-v1");
        profile.intro = in.number();
        profile.checkpoint = in.number();
        profile.queue = in.number();
        profile.slot = in.number();
        profile.ticket = in.number<uint64_t>();
        profile.digest_from = in.number();
        profile.action = step_action(in.field('\n'));
        in.check(profile.intro && profile.intro < profile.checkpoint && profile.ticket && profile.digest_from &&
                 profile.action != StepControl::invalid);
        while (!in.text.empty()) {
            in.check(profile.pairs.size() < 32 && in.field() == "pair");
            Pair pair{in.number<size_t>(), in.digest(' '), in.digest('\n')};
            in.check(pair.pixels && std::find(profile.pairs.begin(), profile.pairs.end(), pair) == profile.pairs.end());
            profile.pairs.push_back(std::move(pair));
        }
        in.check(!profile.pairs.empty());
        return profile;
    }
};

// Only the legacy gameplay harness opts into this script. Verification follows
// capture so a mismatched nonblack frame still leaves diagnostic evidence.
class GameplayBenchmark {
    GameplayProfile profile;
    bool advance, record;
    bool menu_seen{};
    std::string intro_digest;
public:
    GameplayBenchmark(GameplayProfile data, bool advance, bool record)
        : profile(std::move(data)), advance(advance), record(record) {}

    bool digest_enabled(gpu::Word sequence) const { return sequence >= profile.digest_from; }
    bool can_defer(gpu::Word sequence, bool compact) const {
        return menu_seen ? advance && !record : sequence < profile.checkpoint && !(compact && !advance);
    }
    bool intro(const RealtimeFrameTiming& timing) const { return !menu_seen && timing.sequence < profile.checkpoint; }
    bool allow_compact() const { return menu_seen; }

    template<class Digest>
    bool observe(const RealtimeFrameTiming& timing, size_t nonblack_pixels, Digest digest, bool compact = false) {
        if (menu_seen) return !advance || record;
        if (timing.sequence == profile.intro) intro_digest = digest();
        if (timing.sequence == profile.checkpoint && !nonblack_pixels)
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
        const bool known_pair = std::any_of(profile.pairs.begin(), profile.pairs.end(), [&](const auto& pair) {
            return nonblack_pixels == pair.pixels && intro_digest == pair.intro && digest == pair.checkpoint;
        });
        if (timing.sequence != profile.checkpoint || timing.queue != profile.queue || timing.slot != profile.slot ||
            timing.display_ticket != profile.ticket || !known_pair)
            throw std::runtime_error("realtime_menu_did_not_match");
        menu_seen = true;
        return profile.action;
    }
};
}
