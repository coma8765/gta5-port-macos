#pragma once

#include "services/scoped_pad.hpp"
#include "window.hpp"

#include <array>
#include <charconv>
#include <cstddef>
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
    static constexpr unsigned max_buttons = 8;
    static constexpr Button down{0x40, "down"}, cross{0x4000, "cross"};

    std::array<Button, max_buttons> script{down, cross};
    std::array<uint64_t, max_buttons + 1> targets{};
    unsigned named_buttons{}, target_count{};
    uint64_t restored_flips{}, sequence{}, fresh_surfaces{};
    std::array<uint64_t, 2 * max_buttons> delivery_surfaces{};
    uint64_t automatic_dispatches{}, automatic_flips{}, chain_dispatches{};
    unsigned captures{}, deliveries{};

    bool enabled() const { return target_count != 0; }
    bool complete() const { return enabled() && captures == target_count; }

    // Validate the pair after parsing so either option may come first.
    bool valid_schedule() const {
        if (!enabled()) return !named_buttons;
        return target_count == (named_buttons ? named_buttons : 2) + 1;
    }

    template<class T, std::size_t N>
    static bool parse_list(std::string_view arg, std::array<T, N>& list, unsigned& count,
                           unsigned minimum, auto parse_item) {
        if (count) return false;
        std::array<T, N> parsed{};
        unsigned size{};
        for (;;) {
            const auto comma = arg.find(',');
            const auto item = arg.substr(0, comma);
            if (size == N || item.empty() || !parse_item(item, parsed[size])) return false;
            ++size;
            if (comma == arg.npos) break;
            arg.remove_prefix(comma + 1);
        }
        if (size < minimum) return false;
        list = parsed;
        count = size;
        return true;
    }

    bool parse_buttons(std::string_view arg) {
        return parse_list(arg, script, named_buttons, 1, [](std::string_view item, Button& value) {
            constexpr Button choices[] = {{0x10, "up"}, {0x20, "right"}, down,
                                          {0x80, "left"}, {0x2000, "circle"}, cross};
            for (auto button : choices) {
                if (item != button.name) continue;
                value = button;
                return true;
            }
            return false;
        });
    }

    bool parse(std::string_view arg) {
        uint64_t previous{};
        return parse_list(arg, targets, target_count, 2, [&](std::string_view item, uint64_t& value) {
            if (item.front() == '0') return false;
            const auto end = item.data() + item.size();
            auto [next, error] = std::from_chars(item.data(), end, value);
            if (error != std::errc{} || next != end || value <= previous) return false;
            previous = value;
            return true;
        });
    }

    // Bind only after archive verification. A blank retirement also occupies
    // an absolute sequence number, even when there is no current surface.
    void start(services::ScopedPad& pad, uint64_t restored) {
        restored_flips = sequence = restored;
        if (targets.front() <= restored) throw std::runtime_error("menu_probe_target_passed");
        pad.bind([this] { return window_pad_input(buttons()); });
    }

    bool select(uint64_t retired, auto&& publish) {
        if (retired <= sequence) throw std::runtime_error("menu_probe_stale_surface");
        ++fresh_surfaces;
        sequence = retired;
        if (retired < targets.at(captures)) return false;
        if (retired != targets[captures]) throw std::runtime_error("menu_probe_missing_surface");
        if (deliveries != captures * 2) throw std::runtime_error("menu_probe_missing_input");
        publish(); // A failed or colliding readback cannot arm input or complete the probe.
        ++captures;
        return true;
    }

    bool pending() const {
        return captures < target_count && deliveries < captures * 2;
    }

    uint32_t buttons() const {
        return pending() && deliveries % 2 == 0 ? script[deliveries / 2].mask : 0;
    }

    void observe_read(const services::ScopedPad& pad, uint32_t handle, std::string_view nid, uint64_t result) {
        if (pad.connected(handle) && ((nid == services::pad_read_nid && result == 1) ||
            (nid == services::scoped_pad_nids[1] && result == 0))) delivered();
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
