#pragma once
#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// SysV guest callback frame shared by bsearch, qsort and libc initializers.
struct ScopedComparator {
    static constexpr std::array<uint8_t, 21> code{
        0x48, 0x83, 0xec, 0x20,       // sub rsp,32
        0x48, 0x8b, 0x3c, 0x24,       // mov rdi,[rsp]
        0x48, 0x8b, 0x74, 0x24, 0x08, // mov rsi,[rsp+8]
        0xff, 0xd0,                   // call rax
        0x48, 0x83, 0xc4, 0x18,       // add rsp,24
        0xcc, 0xc3                    // int3, ret
    };
    using Word = std::array<uint8_t, 8>;
    static uint64_t read(cpu::GuestMemory& memory, uint64_t at, const char* error) {
        Word word{};
        if (memory.read(at, word) != cpu::CopyResult::ok) throw std::runtime_error(error);
        return std::bit_cast<uint64_t>(word);
    }
    static bool valid_stack(uint64_t sp, uint64_t bottom, uint64_t top) {
        return sp % 16 == 8 && sp >= bottom && sp - bottom >= 32 && sp < top && top - sp >= 8;
    }
    static void invoke(cpu::Engine& engine, unsigned thread, const auto& s, uint64_t lhs, uint64_t rhs, const char* error) {
        const std::array<uint64_t, 4> frame{lhs, rhs, 0, s.stub};
        if (engine.memory().write(s.sp - 24, std::bit_cast<std::array<uint8_t, 32>>(frame)) != cpu::CopyResult::ok)
            throw std::runtime_error(error);
        engine.set_rax(thread, s.compare);
    }

    static constexpr uint64_t link(uint64_t stub) { return stub + 15; }
    // A comparator can tail-call an import with the trampoline's link still on its stack.
    static bool accepts_tail(const auto& pending, unsigned thread, const cpu::Registers& r, uint64_t caller) {
        const auto it = pending.find(thread);
        if (it == pending.end()) return false;
        const auto& s = it->second;
        return r.fs == s.fs && r.rsp == s.sp - 32 && caller == link(s.stub);
    }
    static constexpr uint64_t stop(uint64_t stub) { return stub + code.size() - 2; }
    enum class Arguments { pair, once };
    static void install(cpu::Engine& engine, uint64_t stub, const char* error, Arguments args = Arguments::pair) {
        if (!stub || stub > UINT64_MAX - code.size() || engine.began_execution())
            throw std::runtime_error(error);
        auto bytes = code;
        if (args == Arguments::once) {
            // callback(nullptr, argument, nullptr). Replace mov rdi,[rsp]
            // with xor edi,edi and xor edx,edx, retaining both link offsets.
            bytes[4] = 0x31; bytes[5] = 0xff;
            bytes[6] = 0x31; bytes[7] = 0xd2;
        }
        engine.write(stub, bytes);
    }
};
} // namespace ps5::runtime::live_profile
