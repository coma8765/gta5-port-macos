#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"
#include <stdexcept>

namespace ps5::services {
inline constexpr auto mprotect_nid = "vSMAm3cxYTY";
inline bool mprotect_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && runtime_function_binding(binding, trap, "libkernel.prx", mprotect_nid);
}

// Only data mappings already owned by this engine. Guest CPU write implies
// read, and both supported variants give the GPU read access.
// https://github.com/OpenAGC/OpenAGC/blob/3c7e8072f0d7684e930454794fd5c02056946d73/examples/cube/ps5_platform.c#L14-L17
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp#L1916-L1924
inline uint32_t protect_data(cpu::Engine& engine, uint64_t address, uint64_t length, uint64_t protection) {
    constexpr uint64_t mask = 0x3fff;
    if (!address || (address & mask) || !length || address > UINT64_MAX - length ||
        address + length > UINT64_MAX - mask || (protection != 0x11 && protection != 0x12))
        throw std::runtime_error("unsupported_data_protection");
    engine.protect_data(address, (length + mask) & ~mask, protection == 0x12 ? 6 : 4);
    return 0;
}
}
