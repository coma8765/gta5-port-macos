#pragma once
#include <cstdint>
#include <memory>
#include <chrono>
#include <unicorn/unicorn.h>

namespace ps5::cpu {
class FexMemory;
class FexExecutor {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    explicit FexExecutor(FexMemory&, bool);
    ~FexExecutor();
    enum class Boundary { fallback, service, stop, budget, cancelled, deadline };
    struct Run {
        uint64_t pc, remaining, stop, service;
        uint8_t& cancelled;
        std::chrono::steady_clock::time_point deadline;
        bool gpu_pending;
    };
    Boundary dispatch(uc_engine*, Run&);
    bool entry(uint64_t pc);
    void fallback_time(uint64_t ns);
    void invalidate();
    void frame(uint64_t);
    bool prepare(uint8_t&, std::chrono::steady_clock::time_point);
    void begin();
    void end(uint64_t charged, bool budget);
};
}
