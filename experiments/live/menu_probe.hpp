#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// One sample per successful connected read. Retired surface IDs, including
// gaps for blank flips, match the existing flip-N.ppm readback convention.
struct MenuProbe {
    std::array<uint64_t, 3> targets{};
    uint64_t sequence{};
    uint64_t automatic_dispatches{}, automatic_flips{}, chain_dispatches{};
    unsigned captures{}, deliveries{};

    bool enabled() const { return targets[0] != 0; }
    bool complete() const { return captures == targets.size(); }

    bool parse(std::string_view arg) {
        if (enabled()) return false;
        uint64_t previous{};
        for (auto& value : targets) {
            if (arg.empty() || arg.front() == '0') return false;
            const auto end = arg.data() + arg.size();
            auto [next, error] = std::from_chars(arg.data(), end, value);
            if (error != std::errc{} || value <= previous) return false;
            previous = value;
            if (next == end) return &value == &targets.back();
            if (*next != ',') return false;
            arg.remove_prefix(next + 1 - arg.data());
        }
        return false;
    }

    bool select(uint64_t retired) {
        sequence = retired;
        if (retired < targets.at(captures)) return false;
        if (retired != targets[captures]) throw std::runtime_error("menu_probe_missing_surface");
        if (deliveries != captures * 2) throw std::runtime_error("menu_probe_missing_input");
        ++captures;
        return true;
    }

    uint32_t buttons() const {
        if (deliveries == 0 && captures == 1) return 0x40;   // Down
        if (deliveries == 2 && captures == 2) return 0x4000; // Cross
        return 0;
    }

    void delivered() {
        if (captures <= 2 && deliveries < captures * 2) ++deliveries;
    }
};
}
