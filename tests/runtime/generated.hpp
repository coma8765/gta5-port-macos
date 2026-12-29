#pragma once
#include "runtime/bounded.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/startup.hpp"
#include <algorithm>
#include <array>

namespace ps5::runtime {
// Trusted synthetic ELF fixtures only. Keep the reference engine out of live launch.
namespace generated_fixture {
inline void attempt(Result& result, const loader::Reader& read, const loader::LinkOptions& options,
                    Limits limits, std::chrono::steady_clock::time_point deadline) {
    auto interrupted = [&] {
        if (limits.cancel.stop_requested()) result.reason = "cancelled";
        else if (std::chrono::steady_clock::now() >= deadline) result.reason = "deadline";
        else return false;
        return true;
    };
    if (interrupted()) return;
    // Snapshot each module once. Map exactly the bytes used for planning,
    // even if the reader changes or a path reappears in the dependency graph.
    GeneratedImages files;
    auto plan = loader::plan_typed(result.module, [&](std::string_view name)
                                  -> std::optional<std::vector<uint8_t>> {
        if (interrupted()) return std::nullopt;
        if (auto it = files.find(name); it != files.end()) return it->second;
        auto file = read(name);
        if (file) files.emplace(name, *file);
        return file;
    }, options);
    if (interrupted()) return;
    if (auto blockers = startup_blockers(plan); !blockers.empty()) {
        result.reason = blockers.front();
        return;
    }
    auto engine = cpu::unicorn();
    result.stage = "mapping";
    auto startup = prepare_generated(*engine, plan, files, std::array{result.module});
    if (!interrupted()) run_prepared(*engine, startup, result, limits, deadline);
}
}

inline Result run_generated(std::string entry, const loader::Reader& read,
                            const loader::LinkOptions& options, Limits limits = {}) {
    using namespace std::chrono;
    auto start = steady_clock::now();
    Result result;
    result.module = std::move(entry);
    try {
        auto timeout = std::clamp(limits.timeout, milliseconds::zero(), milliseconds(5000));
        generated_fixture::attempt(result, read, options, limits, start + timeout);
    } catch (const std::exception& error) {
        result.reason = error.what();
    }
    result.elapsed_us = duration_cast<microseconds>(steady_clock::now() - start).count();
    return result;
}
}
