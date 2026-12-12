#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace ps5::cpu {
struct Registers {
    uint64_t rip{}, rsp{}, fs{}, rax{}, rdi{}, r11{};
};
enum class Reason { service, fault, cancelled, budget, stopped };
struct Exit {
    Reason reason;
    Registers state;
    std::string detail;
};
struct Engine {
    virtual ~Engine() = default;
    // Page-aligned guest mappings. ELF PF_R=4, PF_W=2, PF_X=1.
    virtual void map(uint64_t address, uint64_t size, unsigned flags) = 0;
    virtual void write(uint64_t address, std::span<const uint8_t>) = 0;
    virtual void read(uint64_t address, std::span<uint8_t>) = 0;
    virtual unsigned create(Registers) = 0;
    virtual void set_r11(unsigned thread, uint64_t value) = 0;
    virtual Exit run(unsigned thread, uint64_t budget,
                     std::chrono::steady_clock::time_point deadline, uint64_t stop = 0) = 0;
    virtual void cancel() = 0;
};
std::unique_ptr<Engine> unicorn();
}
