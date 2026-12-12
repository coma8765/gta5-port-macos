#pragma once
#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

namespace ps5::services {
// Only the verified single-RET variant of libc's _init_env. The guest CPU
// performs RET itself, preserving the caller's registers and flags.
bool init_env_binding(const loader::Binding&, uint64_t trap_pc);
bool init_env(cpu::GuestMemory&, const cpu::Registers&, uint64_t slot, uint64_t return_pc);
}
