#pragma once
#include "runtime/dynamic_import.hpp"
#include "ps5/cpu.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string_view>

namespace ps5::runtime {
inline bool service_option(const char* name) {
    const auto* value = std::getenv(name);
    return value && std::string_view(value) == "1";
}

// Only dynamic calls are timed. Never include guest execution up to the next trap.
class ServiceProfile {
    using Clock = std::chrono::steady_clock;
    struct Row {
        unsigned long long calls{}, checked{}, reads{}, writes{};
        Clock::duration total{}, transfer{}, returns{};
    };
    std::map<uint64_t, Row> rows;
    Row* current{};
    bool enabled = service_option("PS5_SERVICE_PROFILE");
    cpu::Engine& engine;

    struct Timer {
        Clock::duration* target;
        Clock::time_point start;
        explicit Timer(Clock::duration* out)
            : target(out), start(out ? Clock::now() : Clock::time_point{}) {}
        ~Timer() { if (target) *target += Clock::now() - start; }
    };
    Timer transfer(bool write) {
        if (current) ++(write ? current->writes : current->reads);
        return Timer(current ? &current->transfer : nullptr);
    }
    static long long ns(Clock::duration d) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    }

public:
    explicit ServiceProfile(cpu::Engine& cpu) : engine(cpu) {}
    ~ServiceProfile() {
        for (const auto& [pc, row] : rows) {
            if (!row.calls) continue;
            std::fprintf(stderr, "SERVICE_PROFILE pc=%llx calls=%llu total_ns=%lld "
                         "reads=%llu writes=%llu register_ns=%lld return_ns=%lld checked=%llu\n",
                         static_cast<unsigned long long>(pc), row.calls, ns(row.total),
                         row.reads, row.writes, ns(row.transfer), ns(row.returns), row.checked);
        }
    }
    std::optional<bool> call(uint64_t pc, const DynamicImport& import, const unsigned& checked, auto invoke) {
        if (!enabled) return invoke();
        Row sample;
        struct Reset {
            Row*& active;
            ~Reset() { active = nullptr; }
        } reset{current};
        current = &sample;
        const auto initial = checked;
        const auto start = Clock::now();
        auto handled = invoke();
        const auto elapsed = Clock::now() - start;
        if (handled && *handled) {
            auto& row = rows[pc];
            if (!row.calls) {
                auto symbol = import.binding->symbol;
                for (auto& ch : symbol)
                    if (static_cast<unsigned char>(ch) <= 32 || ch == 127) ch = '_';
                std::fprintf(stderr, "SERVICE_ID pc=%llx service=%u operation=%llu symbol=%s\n",
                             static_cast<unsigned long long>(pc), static_cast<unsigned>(*import.service),
                             static_cast<unsigned long long>(import.operation), symbol.c_str());
            }
            ++row.calls;
            row.total += elapsed;
            row.checked += checked - initial;
            row.reads += sample.reads;
            row.writes += sample.writes;
            row.transfer += sample.transfer;
            row.returns += sample.returns;
        }
        return handled;
    }
    auto time_return() { return Timer(current ? &current->returns : nullptr); }
    auto scalar_args(unsigned thread) {
        auto timer = transfer(false);
        return engine.scalar_args(thread);
    }
    double double_arg(unsigned thread, unsigned index = 0) {
        auto timer = transfer(false);
        return engine.double_arg(thread, index);
    }
    void set_scalar_result(unsigned thread, float value) {
        auto timer = transfer(true);
        engine.set_scalar_result(thread, value);
    }
    void set_double_result(unsigned thread, double value) {
        auto timer = transfer(true);
        engine.set_double_result(thread, value);
    }
    void set_rax(unsigned thread, uint64_t value) {
        auto timer = transfer(true);
        engine.set_rax(thread, value);
    }
};
}
