#pragma once
#include <chrono>
#include <future>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

namespace shader_test {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

inline void check(bool condition, std::source_location site = std::source_location::current()) {
    if (!condition) throw std::logic_error("shader_queue assertion at line " + std::to_string(site.line()));
}

template<class Error = std::runtime_error>
void expect(std::string_view message, auto operation) {
    try { operation(); }
    catch (const Error& e) {
        if (e.what() == message) return;
        throw;
    }
    throw std::logic_error("expected " + std::string(message));
}

// Synchronize on actual entry into the fake compiler. Deadlines only guard against hangs.
struct Gate {
    std::promise<void> entered, release;
    void pause() {
        entered.set_value();
        check(release.get_future().wait_for(5s) == std::future_status::ready);
    }
    void started() { check(entered.get_future().wait_for(5s) == std::future_status::ready); }
    void open() { release.set_value(); }
};
}
