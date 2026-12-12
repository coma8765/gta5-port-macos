#include "services/libc_binding.hpp"
#include "services/init_env.hpp"

#include <array>
#include <bit>

namespace ps5::services {
bool init_env_binding(const loader::Binding& b, uint64_t trap_pc) {
    return libc_function_binding(b, trap_pc, "bzQExy189ZI");
}

bool init_env(cpu::GuestMemory& memory, const cpu::Registers& regs, uint64_t slot,
              uint64_t return_pc) {
    auto equals = [&](uint64_t address, uint64_t expected) {
        std::array<uint8_t, 8> bytes{};
        return memory.read(address, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == expected;
    };
    std::array<uint8_t, 2> stub{};
    return (regs.rsp & 15) == 8 && equals(regs.rsp, return_pc) &&
           equals(slot, regs.rip - 1) &&
           memory.read(regs.rip - 1, stub) == cpu::CopyResult::ok &&
           stub == std::array<uint8_t, 2>{0xcc, 0xc3};
}
}
