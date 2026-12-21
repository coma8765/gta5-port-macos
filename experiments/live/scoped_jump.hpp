#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
inline constexpr std::string_view scoped_setjmp_nid = "gNQ1V2vfXDE";

// AnyPS5 7251c7a8 libc/src/JumpBuffer.cpp: JumpBufferSaveMask and
// setjmp_nid_postfix. The paused guest still has its CALL return slot.
// The dispatcher sets RAX and the guest executes RET after this save.
inline uint64_t scoped_setjmp(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
                              uint64_t caller) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 96> buffer{};
    std::array<uint8_t, 8> slot{};
    auto& memory = engine.memory();
    if (!caller || !r.rsp || r.rsp > UINT64_MAX - slot.size() ||
        memory.read(r.rsp, slot) != cpu::CopyResult::ok || std::bit_cast<uint64_t>(slot) != caller)
        throw std::runtime_error("invalid_scoped_setjmp_return");
    const auto resumed_sp = r.rsp + slot.size();
    if (!r.rdi || r.rdi > UINT64_MAX - buffer.size() ||
        (r.rdi < resumed_sp && r.rsp < r.rdi + buffer.size()) ||
        memory.read(r.rdi, buffer) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_scoped_jump_buffer");

    const auto saved = engine.jump_state(thread);
    const std::array<uint64_t, 8> frame{
        caller, saved.rbx, resumed_sp, r.rbp, saved.r12, saved.r13, saved.r14, saved.r15};
    std::memcpy(buffer.data(), frame.data(), sizeof(frame));
    std::memcpy(buffer.data() + 64, &saved.fpcw, sizeof(saved.fpcw));
    std::memcpy(buffer.data() + 68, &saved.mxcsr, sizeof(saved.mxcsr));
    // No guest sigprocmask provider is registered in the scoped launcher.
    // Clear only the saved flag. Keep the mask at 72..87 and both padding spans.
    std::memset(buffer.data() + 88, 0, sizeof(int32_t));
    if (memory.write(r.rdi, buffer) != cpu::CopyResult::ok)
        throw std::runtime_error("unwritable_scoped_jump_buffer");
    return 0;
}
}
