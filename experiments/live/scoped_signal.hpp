#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <map>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Signal 30 at a parked SysV service, not asynchronous host interruption.
// The service RET enters the stub with an aligned stack. Reserve the red
// zone, a guest ucontext and the ordinary guest call link below it.
class ScopedSignal {
    static constexpr uint64_t depth = 0x590;
    static constexpr std::array<uint8_t, 26> code{
        0x48,0x81,0xec,0x90,5,0,0,    // sub rsp,0x590
        0xbf,30,0,0,0,                // mov edi,30
        0x48,0x89,0xe6,               // mov rsi,rsp
        0xff,0xd0,                    // call rax
        0x48,0x81,0xc4,0x88,5,0,0,    // add rsp,0x588
        0xcc,0xc3                     // int3,ret
    };
    using Word = std::array<uint8_t, 8>;
    using Context = std::array<uint8_t, 0x500>;
    struct Frame {
        uint64_t sp, fs, caller, stub;
        cpu::GuestMemory* owner;
        Context snapshot;
    };
    std::map<unsigned, Frame> frames;
    struct Pending { uint64_t fs, handler; };
    std::map<unsigned, Pending> pending;

    // AnyPS5 7251c7a8 System/include/UserContext.hpp. Supply the service
    // ABI state and preserved GPRs only. No FP image, no guest redirection.
    static Context snapshot(const cpu::Registers& r, const cpu::JumpState& j) {
        std::array<uint64_t, sizeof(Context) / 8> u{};
        auto* m = u.data() + 0x40 / 8;
        m[1] = r.rdi; m[2] = r.rsi; m[3] = r.rdx; m[4] = r.rcx;
        m[5] = r.r8; m[6] = r.r9; m[7] = r.rax; m[8] = j.rbx;
        m[9] = r.rbp; m[11] = r.r11; m[12] = j.r12; m[13] = j.r13;
        m[14] = j.r14; m[15] = j.r15;
        m[0xa0 / 8] = r.rip;
        m[0xb8 / 8] = r.rsp;
        m[0xc8 / 8] = 0x480;
        m[0xd0 / 8] = 0x10000; // FpFormatNodev
        m[0xd8 / 8] = 0x20000; // FpOwnedNone
        m[0x440 / 8] = r.fs;
        return std::bit_cast<Context>(u);
    }
    static uint64_t read(cpu::GuestMemory& memory, uint64_t address) {
        Word data{};
        if (memory.read(address, data) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_guest_signal_stack");
        return std::bit_cast<uint64_t>(data);
    }

public:
    static constexpr uint64_t stop(uint64_t stub) { return stub + code.size() - 2; }
    static constexpr uint64_t link(uint64_t stub) { return stop(stub) - 7; }
    static void install(cpu::Engine& engine, uint64_t stub) {
        if (engine.began_execution() || !stub || stub > UINT64_MAX - code.size())
            throw std::runtime_error("invalid_guest_signal_stub");
        engine.write(stub, code);
    }
    bool active() const { return !frames.empty() || !pending.empty(); }
    bool active(unsigned id) const { return frames.contains(id) || pending.contains(id); }

    // A runnable worker has no saved service frame. Coalesce signal 30 until
    // that worker parks, then use the same checked frame as a parked target.
    void request(unsigned id, uint64_t fs, uint64_t handler, bool runnable, auto&& deliver) {
        if (active(id)) return;
        if (runnable) pending.emplace(id, Pending{fs, handler});
        else deliver(handler);
    }
    void parked(unsigned id, uint64_t fs, auto&& deliver) {
        const auto it = pending.find(id);
        if (it == pending.end()) return;
        if (it->second.fs != fs) throw std::runtime_error("invalid_guest_signal_owner");
        deliver(it->second.handler);
        pending.erase(it);
    }
    bool accepts(unsigned id, const cpu::Registers& r, uint64_t caller) const {
        auto it = frames.find(id);
        return it != frames.end() && it->second.sp - depth == r.rsp &&
               it->second.fs == r.fs && caller == link(it->second.stub);
    }
    void enter(cpu::Engine& engine, unsigned id, const cpu::Registers& r, uint64_t caller,
               uint64_t bottom, uint64_t top, uint64_t stub, uint64_t target) {
        auto& memory = engine.memory();
        if (const auto it = pending.find(id); it != pending.end() &&
            (it->second.fs != r.fs || it->second.handler != target))
            throw std::runtime_error("invalid_guest_signal_owner");
        if (frames.contains(id) || !target || !caller || r.rsp % 16 != 8 || r.rsp < bottom ||
            r.rsp - bottom < depth || r.rsp >= top || top - r.rsp < 8 || read(memory, r.rsp) != caller)
            throw std::runtime_error("invalid_guest_signal_entry");
        Frame frame{r.rsp, r.fs, caller, stub, &memory, snapshot(r, engine.jump_state(id))};
        if (memory.write(r.rsp - depth + 8, frame.snapshot) != cpu::CopyResult::ok ||
            memory.write(r.rsp, std::bit_cast<Word>(stub)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_guest_signal_stack");
        engine.set_rax(id, target);
        frames.emplace(id, frame);
    }
    void finish(cpu::GuestMemory& memory, unsigned id, const cpu::Registers& r) {
        auto it = frames.find(id);
        if (it == frames.end()) throw std::runtime_error("unsolicited_guest_signal_return");
        const auto& f = it->second;
        if (&memory != f.owner || f.fs != r.fs || f.sp != r.rsp || r.rip != stop(f.stub) + 1 ||
            read(memory, f.sp) != f.stub || read(memory, f.sp - depth) != link(f.stub))
            throw std::runtime_error("invalid_guest_signal_return");
        Context after{};
        if (memory.read(f.sp - depth + 8, after) != cpu::CopyResult::ok || after != f.snapshot)
            throw std::runtime_error("unsupported_guest_signal_context_change");
        if (memory.write(f.sp, std::bit_cast<Word>(f.caller)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_guest_signal_stack");
        frames.erase(it);
    }
};
}
