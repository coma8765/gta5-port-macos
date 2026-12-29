#pragma once

#include "runtime/native_tls.hpp"

namespace ps5::runtime {
// ps5rs 6122a08e, data/stubs/by_library/libkernel.txt, __tls_get_addr.
inline constexpr std::string_view tls_get_addr_nid = "vNe1w4diLCs";

// SysV AMD64 passes a pointer to two guest words in RDI. The scheduler
// owns the active thread identity. Neither the index nor the TCB selects it.
inline uint64_t tls_get_addr(cpu::GuestMemory& memory, const NativeTls& layout,
                             uint64_t expected_fs, const cpu::Registers& regs) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 8> self{};
    if (!regs.fs || regs.fs != expected_fs || memory.read(regs.fs, self) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(self) != expected_fs)
        throw std::runtime_error("native_tls_uninitialized");
    std::array<uint8_t, 16> index{};
    if (!regs.rdi || regs.rdi % 8 || regs.rdi > (1ull << 47) - index.size() ||
        memory.read(regs.rdi, index) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_tls_index");
    const auto [module, offset] = std::bit_cast<std::array<uint64_t, 2>>(index);
    const auto address = layout.resolve(expected_fs, module, offset);
    // A surviving TCB alone cannot establish that the block is still mapped.
    uint8_t byte{};
    if (memory.read(address, {&byte, 1}) != cpu::CopyResult::ok)
        throw std::runtime_error("native_tls_uninitialized");
    return address;
}
}
