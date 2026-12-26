#pragma once
#include "runtime/dynamic_import.hpp"
#include "ps5/cpu.hpp"
#ifdef PS5_ARM_NATIVE_SERVICES
#include "cpu/native_service_text.hpp"
#endif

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
        Clock::duration total{}, transfer{}, returns{}, guards{}, engine{};
        void add(const Row& sample) {
            calls += sample.calls;
            checked += sample.checked;
            reads += sample.reads;
            writes += sample.writes;
            total += sample.total;
            transfer += sample.transfer;
            returns += sample.returns;
            guards += sample.guards;
            engine += sample.engine;
        }
    };
    std::map<uint64_t, Row> rows;
    Row* current{};
    // Only detailed native diagnostics group imports across trap sites. The
    // existing per-PC report is independently opt-in and remains launch-wide.
    std::map<std::pair<Service, uint64_t>, Row> frame_rows;
    Clock::time_point start{};
    Service resolved{};
    const Clock::duration* engine_time{};
    bool legacy = service_option("PS5_SERVICE_PROFILE");
    bool enabled{};
    cpu::Engine& engine;
#ifdef PS5_ARM_NATIVE_SERVICES
    cpu::NativeServiceText* unary = service_option("PS5_EXPERIMENT_ARM_SCALAR_ABI")
        ? cpu::native_service_text(engine) : nullptr;
#endif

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
    // Only a live ARM backend with detailed timers supplies this clock.
    explicit ServiceProfile(cpu::Engine& cpu, const Clock::duration* measured = nullptr)
        : engine_time(measured), enabled(legacy || measured), engine(cpu) {}
    void validated(Service service) {
        if (!current || !engine_time) return;
        resolved = service; // Payload imports can resolve to scratch patches.
        current->guards = Clock::now() - start;
    }
    void frame(unsigned sequence) {
        if (!engine_time) return;
        unsigned count = 0;
        for (auto& [key, row] : frame_rows) {
            if (!row.calls) continue;
            ++count;
            // Engine time is already in the outer CPU measurement. Register
            // and return times are subsets of total, not additive costs.
            std::fprintf(stderr, "ARM_SERVICE frame=%u service=%u op=%llu calls=%llu "
                         "checked=%llu total_ns=%lld guards_ns=%lld register_ns=%lld "
                         "return_ns=%lld engine_ns=%lld\n",
                         sequence, static_cast<unsigned>(key.first),
                         static_cast<unsigned long long>(key.second), row.calls, row.checked,
                         ns(row.total), ns(row.guards), ns(row.transfer), ns(row.returns), ns(row.engine));
            row = {};
        }
        std::fprintf(stderr, "ARM_SERVICE_END frame=%u rows=%u\n", sequence, count);
    }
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
        const auto prior = engine_time ? *engine_time : Clock::duration{};
        start = Clock::now();
        auto handled = invoke();
        sample.total = Clock::now() - start;
        if (handled && *handled) {
            sample.calls = 1;
            sample.checked = checked - initial;
            if (engine_time) {
                sample.engine = *engine_time - prior;
                frame_rows[{resolved, import.operation}].add(sample);
            }
            if (!legacy) return handled;
            auto& row = rows[pc];
            if (!row.calls) {
                auto symbol = import.binding->symbol;
                for (auto& ch : symbol)
                    if (static_cast<unsigned char>(ch) <= 32 || ch == 127) ch = '_';
                std::fprintf(stderr, "SERVICE_ID pc=%llx service=%u operation=%llu symbol=%s\n",
                             static_cast<unsigned long long>(pc), static_cast<unsigned>(*import.service),
                             static_cast<unsigned long long>(import.operation), symbol.c_str());
            }
            row.add(sample);
        }
        return handled;
    }
    auto time_return() { return Timer(current ? &current->returns : nullptr); }
    float unary_arg(unsigned thread) {
        auto timer = transfer(false);
#ifdef PS5_ARM_NATIVE_SERVICES
        float value;
        if (unary && unary->read_service_float(thread, value)) return value;
#endif
        return engine.scalar_args(thread)[0];
    }
    void set_unary_result(unsigned thread, float value) {
        auto timer = transfer(true);
#ifdef PS5_ARM_NATIVE_SERVICES
        if (unary && unary->write_service_float(thread, value)) return;
#endif
        engine.set_scalar_result(thread, value);
    }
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
