#pragma once
#include "ps5/cpu.hpp"

#include <bit>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8, libSceNpCppWebApi/Export.cpp: SessionManager::V1
// GameSessionForRead and PlayerSessionForRead, CopyMemberIntrusivePtr,
// CopyIntrusivePtr and ReferenceCount. These access existing guest models only.
enum class NativeWeb : uint8_t { get_representative, representative_is_set, leader_is_set, get_leader };
inline constexpr std::array<std::string_view, 4> native_web_nids{
    "gmr-M3dWfR0", "449uAhTZ1oc", "2iNYrcGDF6g", "JVV9P5rGzk8"
};

namespace web_detail {
inline uint64_t field(uint64_t self, uint64_t offset) {
    if (!self || self > UINT64_MAX - offset) throw std::runtime_error("native_web_invalid_model");
    return self + offset;
}

inline bool present(cpu::GuestMemory& memory, uint64_t self, uint64_t offset) {
    std::array<uint8_t, 1> flag{};
    if (memory.read(field(self, offset), flag) != cpu::CopyResult::ok)
        throw std::runtime_error("native_web_flag_unreadable");
    return flag[0] != 0;
}

// Called with guest threads paused. Handle words are guest addresses only,
// including the deleter and context. Neither is invoked or dereferenced.
inline uint64_t copy_member(cpu::GuestMemory& memory, uint64_t out, uint64_t self, uint64_t offset, bool trailing_flag = true) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 24> handle{};
    constexpr auto width = sizeof(handle);
    const auto member = field(self, offset);
    const auto flag = field(member, width - (trailing_flag ? 0 : 1));
    if (!out || out > UINT64_MAX - (width - 1) || (out <= flag && out + width - 1 >= self))
        throw std::runtime_error("native_web_invalid_output");
    if (memory.read(member, handle) != cpu::CopyResult::ok)
        throw std::runtime_error("native_web_member_unreadable");
    const auto object = std::bit_cast<std::array<uint64_t, 3>>(handle)[0];
    std::array<uint8_t, 4> previous{};
    if (object) {
        if (object % 4 || (object <= flag && object + 3 >= self) ||
            (object <= out + width - 1 && object + 3 >= out))
            throw std::runtime_error("native_web_invalid_object");
        if (memory.read(object, previous) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_count_unreadable");
        const auto count = std::bit_cast<int32_t>(previous);
        if (count <= 0 || count == INT32_MAX) throw std::runtime_error("native_web_invalid_count");
        if (memory.write(object, std::bit_cast<decltype(previous)>(count + 1)) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_retain_denied");
    }
    if (memory.write(out, handle) != cpu::CopyResult::ok) {
        if (object && memory.write(object, previous) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_rollback_failed");
        throw std::runtime_error("native_web_output_denied");
    }
    return out;
}
}

// Return RAX to the caller after it has validated the native binding.
// SysV hidden result pointer precedes this for the two nontrivial returns.
inline uint64_t native_web(cpu::Engine& engine, NativeWeb call, const cpu::Registers& regs) {
    switch (call) {
    case NativeWeb::get_representative:
        return web_detail::copy_member(engine.memory(), regs.rdi, regs.rsi, 0xb0);
    case NativeWeb::representative_is_set:
        return web_detail::present(engine.memory(), regs.rdi, 0xc8);
    case NativeWeb::leader_is_set:
        return web_detail::present(engine.memory(), regs.rdi, 0x110);
    case NativeWeb::get_leader:
        return web_detail::copy_member(engine.memory(), regs.rdi, regs.rsi, 0xf8);
    }
    throw std::runtime_error("native_web_unknown_call");
}
}
