#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace ps5::runtime::live_profile {
// Diagnostic only. Stop the clock before emitting the sample.
template<auto Now>
struct BasicServiceTimer {
    static uint64_t now() { return Now(); }
    static bool active() {
        static const bool on = [] {
            auto* value = std::getenv("PS5_SERVICE_TIMING");
            return value && std::string_view(value) == "1";
        }();
        return on;
    }
    const std::string& nid;
    std::string_view module;
    const uint64_t& completed;
    uint64_t before, flips, start;
    BasicServiceTimer(const std::string& n, std::string_view m, const uint64_t& c, uint64_t f)
        : nid(n), module(m), completed(c), before(c), flips(f),
          start(active() ? Now() : 0) {}
    ~BasicServiceTimer() {
        if (!active()) return;
        auto end = Now();
        std::fprintf(stderr, "SERVICE_NS %llu %llu %.*s %s %llu %d\n",
                     before, flips, int(module.size()), module.empty() ? "" : module.data(), nid.c_str(), end-start,
                     int(completed > before));
    }
};
}
