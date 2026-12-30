#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The paused service's RET enters this immutable SysV trampoline. Keep the
// original link on the host until the matching thread returns from the guest
// callback. AGC growth returns a success flag, NP notifications return void.
template<bool Growth> class ScopedCallbackFrame {
    static constexpr std::array<uint8_t, 26> code{
        0x48,0x83,0xec,0x20,       // sub rsp,32
        0x48,0x8b,0x3c,0x24,       // mov rdi,[rsp]
        0x48,0x8b,0x74,0x24,0x08,  // mov rsi,[rsp+8]
        0x48,0x8b,0x54,0x24,0x10,  // mov rdx,[rsp+16]
        0xff,0xd0,                 // call rax
        0x48,0x83,0xc4,0x18,       // add rsp,24
        0xcc,0xc3                  // int3, ret
    };
    uint64_t sp{}, fs{}, caller{}, stub{};
    cpu::GuestMemory* owner{};
    using Word = std::array<uint8_t, 8>;
    static uint64_t read(cpu::GuestMemory& memory, uint64_t at) {
        Word bytes{};
        if (memory.read(at, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error(Growth ? "invalid_agc_growth_stack" : "invalid_np_callback_stack");
        return std::bit_cast<uint64_t>(bytes);
    }
public:
    static constexpr uint64_t stop(uint64_t at) { return at + code.size() - 2; }
    static constexpr uint64_t callback_link(uint64_t at) { return stop(at) - 4; }
    static void install(cpu::Engine& engine, uint64_t at) {
        if (engine.began_execution() || !at || at > UINT64_MAX - code.size())
            throw std::runtime_error(Growth ? "invalid_agc_growth_stub" : "invalid_np_callback_stub");
        engine.write(at, code);
    }
    bool active() const { return owner != nullptr; }
    bool accepts(const cpu::Registers& regs, uint64_t link) const {
        return active() && regs.fs == fs && regs.rsp == sp - 32 && link == callback_link(stub);
    }
    void enter(cpu::Engine& engine, unsigned thread, const cpu::Registers& regs, uint64_t link,
               uint64_t bottom, uint64_t top, uint64_t at, uint64_t target,
               uint64_t first, uint64_t second, uint64_t user) {
        auto& memory = engine.memory();
        if (active() || !target || !link || (Growth && (!second || !first)) || regs.rsp % 16 != 8 ||
            regs.rsp < bottom || regs.rsp - bottom < 32 || regs.rsp >= top || top - regs.rsp < 8 ||
            read(memory, regs.rsp) != link)
            throw std::runtime_error(Growth ? "invalid_agc_growth_entry" : "invalid_np_callback_entry");
        const std::array<uint64_t, 4> args{first, second, user, at};
        engine.set_rax(thread, target);
        if (memory.write(regs.rsp - 24, std::bit_cast<std::array<uint8_t, 32>>(args)) != cpu::CopyResult::ok)
            throw std::runtime_error(Growth ? "invalid_agc_growth_stack" : "invalid_np_callback_stack");
        sp = regs.rsp;
        fs = regs.fs;
        caller = link;
        stub = at;
        owner = &memory;
    }
    void finish(cpu::GuestMemory& memory, const cpu::Registers& regs) {
        if (owner != &memory || regs.rip != stop(stub) + 1 || regs.fs != fs || regs.rsp != sp ||
            read(memory, sp) != stub || read(memory, sp - 32) != callback_link(stub))
            throw std::runtime_error(Growth ? "invalid_agc_growth_return" : "invalid_np_callback_return");
        if (memory.write(sp, std::bit_cast<Word>(caller)) != cpu::CopyResult::ok)
            throw std::runtime_error(Growth ? "invalid_agc_growth_stack" : "invalid_np_callback_stack");
        owner = nullptr;
        if (Growth && !uint8_t(regs.rax)) throw std::runtime_error("agc_growth_failed");
    }
};
using ScopedGrowth = ScopedCallbackFrame<true>;
using ScopedNotification = ScopedCallbackFrame<false>;
}
