#pragma once
#include <array>
#include <cstdint>

namespace ps5::cpu {
// Immutable SysV pair callback installed by the scoped runtime. The native
// owner can enter at the first instruction, the CALL link, or the final RET.
inline constexpr std::array<uint8_t, 21> comparator_code{
    0x48, 0x83, 0xec, 0x20,       // sub rsp,32
    0x48, 0x8b, 0x3c, 0x24,       // mov rdi,[rsp]
    0x48, 0x8b, 0x74, 0x24, 0x08, // mov rsi,[rsp+8]
    0xff, 0xd0,                   // call rax
    0x48, 0x83, 0xc4, 0x18,       // add rsp,24
    0xcc, 0xc3                    // int3, ret
};
inline constexpr unsigned comparator_link = 15;
}
