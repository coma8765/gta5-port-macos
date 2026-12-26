#pragma once
#include "fex_memory.hpp"
#include <unordered_map>

namespace ps5::cpu::arm_native {
struct Machine;
using Block = void (*)(Machine&);
struct Entry { uint64_t pc; Block run; };

// No generated program can select a host pointer. A guest target must match
// an entry compiled into this binary and the immutable text generation.
class Dispatcher {
    uint64_t generation{};
    bool valid{};
    std::vector<Entry> table;
    FexMemory::Window windows[8];
    bool validate(FexMemory&);
    struct Residual { uint64_t calls{}, retired{}; };
    std::unordered_map<uint64_t, Residual> residuals;
public:
    uint64_t probes{}, entries{}, charges{}, blocks{}, validations{}, rejected{}, ticks{};
    Dispatcher();
    void fallback(uint64_t pc, uint64_t retired);
    void report_fallbacks(uint64_t frame);
    Block lookup(uint64_t pc) const;
    uint64_t execute(Block, FexMemory&, uint64_t* regs, void* xmm, void* high,
                     uint32_t& mxcsr, uint16_t& modified,
                     uint32_t& flags, uint64_t& pc, uint64_t limit, uint64_t stop,
                     uint64_t service, uint8_t& cancel);
};
}
