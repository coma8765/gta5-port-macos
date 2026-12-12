#pragma once
#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"
#include <array>
#include <vector>

namespace ps5::services {
// INT3, mov eax,r11d, RET. R11 is caller-saved.
inline constexpr std::array<uint8_t, 5> atexit_stub{0xcc, 0x44, 0x89, 0xd8, 0xc3};
bool atexit_binding(const loader::Binding&, uint64_t trap);
bool atexit_call(cpu::GuestMemory&, const cpu::Registers&, uint64_t slot,
                 uint64_t return_pc, uint64_t callback);

class ExitHandlers {
    std::vector<uint64_t> callbacks;
public:
    uint32_t add(uint64_t callback, size_t capacity);
    size_t size() const { return callbacks.size(); }
    uint64_t take_last();
};
}
