#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::services {
// _Thrd_id returns the current guest pthread identity. The runtime
// installs a distinct self-pointer at FS for the main and worker contexts.
// https://github.com/boykopovar/AnyPS5/blob/main/docs/dev/debt/libc.md
inline constexpr auto thread_id_nid = "np6xXcXEnXE";
inline bool thread_id_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_id_nid);
}
inline uint64_t current_thread_id(cpu::GuestMemory& memory, uint64_t fs) {
    std::array<uint8_t, 8> bytes{};
    if (!fs || fs % sizeof(uint64_t) || memory.read(fs, bytes) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(bytes) != fs)
        throw std::runtime_error("invalid_thread_self");
    return fs;
}
}
