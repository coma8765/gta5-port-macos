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
    bool execute(uc_engine*, uint64_t pc, uint64_t& remaining, uint64_t stop, uint64_t service);
    void frame(uint64_t);
    bool prepare(uint8_t&, std::chrono::steady_clock::time_point);
    void begin();
    void end(uint64_t charged, bool budget);
};
}
