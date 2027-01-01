#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <ostream>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// One sample per successful connected read. Retired surface IDs, including
// gaps for blank flips, match the existing flip-N.ppm readback convention.
struct MenuProbe {
    struct Button {
        uint32_t mask;
        std::string_view name;
    };
    static constexpr std::array<Button, 2> defaults{{{0x40, "down"}, {0x4000, "cross"}}};
    std::array<Button, 2> script = defaults;

    std::array<uint64_t, 3> targets{};
    uint64_t sequence{};
    std::array<uint64_t, 2 * defaults.size()> delivery_surfaces{};
    uint64_t automatic_dispatches{}, automatic_flips{}, chain_dispatches{};
    unsigned captures{}, deliveries{};

    bool enabled() const { return targets[0] != 0; }
    bool complete() const { return captures == targets.size(); }

    bool parse_buttons(std::string_view arg) {
        constexpr Button choices[] = {{0x10, "up"}, {0x20, "right"}, {0x40, "down"},
                                      {0x80, "left"}, {0x2000, "circle"}, {0x4000, "cross"}};
        const auto comma = arg.find(',');
        if (comma == arg.npos) return false;
        decltype(script) parsed{};
        for (auto button : choices) {
            if (arg.substr(0, comma) == button.name) parsed[0] = button;
            if (arg.substr(comma + 1) == button.name) parsed[1] = button;
        }
        if (!parsed[0].mask || !parsed[1].mask) return false;
        script = parsed;
        return true;
    }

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

    bool pending() const {
        return captures <= script.size() && deliveries < captures * 2;
    }

    uint32_t buttons() const {
        return pending() && deliveries % 2 == 0 ? script[deliveries / 2].mask : 0;
    }

    void delivered() {
        // Sampling precedes the guest write. Only a successful read reaches here.
        if (pending()) delivery_surfaces[deliveries++] = sequence;
    }

    void print_input(std::ostream& out) const {
        out << R"("menu_deliveries":)" << deliveries << R"(,"menu_events":[)";
        for (unsigned i = 0; i < deliveries; ++i) {
            if (i) out << ',';
            out << R"({"event":")" << (i % 2 ? "release" : "press")
                << R"(","button":")" << script[i / 2].name
                << R"(","surface":)" << delivery_surfaces[i] << '}';
        }
        out << ']';
    }
};
}
