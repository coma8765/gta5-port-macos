#pragma once

#include "runtime/callback_stack.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// One instance per thread. The launcher verifies immutable main text and
// reserves RX slots before creating a thread. Engine has no public query for
// executable ranges. Only the guest executes CALL, the callback and both RETs.
// AnyPS5 7251c7a8 core/libs/prx/libc/src/ApplicationHeap.cpp:28,203-204
// declares Initialize as void(). Do not synthesize a status in RAX.
class ScopedCallbacks {
    static constexpr uint64_t base = 0x70003000, page = 4096, stride = 16;
    static constexpr uint64_t limit = 1ull << 47;
    using Stub = std::array<uint8_t, stride>;
    cpu::GuestMemory* owner{};
    std::array<uint64_t, page / stride> targets{};
    std::array<bool, page / stride> guarded{};
    CallbackStack stack;

    uint64_t link(uint64_t pc) const { return pc + (checks_arguments(pc) ? 11 : 10); }

    static bool slot(uint64_t pc) {
        return pc >= base && pc < base + page && pc % stride == 0;
    }

    static uint64_t word(cpu::GuestMemory& memory, uint64_t address) {
        std::array<uint8_t, 8> data;
        if (memory.read(address, data) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_callback_stack_unreadable");
        return std::bit_cast<uint64_t>(data);
    }

public:
    ScopedCallbacks() = default;
    ScopedCallbacks(const ScopedCallbacks&) = delete;
    ScopedCallbacks& operator=(const ScopedCallbacks&) = delete;

    void inherit_slots(const ScopedCallbacks& initial) {
        if (owner || active()) throw std::runtime_error("callback_slots_already_set");
        owner = initial.owner;
        targets = initial.targets;
        guarded = initial.guarded;
    }
    // Owner and slot addresses are inherited from the freshly prepared launcher.
    template<class A> void checkpoint(A& ar) {
        stack.checkpoint(ar);
        for (const auto& frame : stack.frames()) {
            if (!owner || !installed(frame.pc) || frame.rsp < 16 || frame.rsp > limit - 8 ||
                frame.rsp % 16 != 8 || !frame.caller || frame.caller >= limit)
                throw std::runtime_error("checkpoint_callback_slot");
        }
    }

    void validate_owner(uint64_t fs) const {
        for (const auto& frame : stack.frames())
            if (frame.fs != fs) throw std::runtime_error("checkpoint_callback_owner");
    }

    bool active() const { return stack.active(); }

    bool installed(uint64_t pc) const {
        return slot(pc) && targets[(pc - base) / stride] != 0;
    }

    bool checks_arguments(uint64_t pc) const {
        return slot(pc) && guarded[(pc - base) / stride];
    }

    void install(cpu::Engine& engine, uint64_t pc, uint64_t target, bool check_arguments = false) {
        static_assert(std::endian::native == std::endian::little);
        auto& memory = engine.memory();
        if (!slot(pc) || installed(pc) || engine.began_execution() || active() || (owner && owner != &memory))
            throw std::runtime_error("invalid_scoped_callback_slot");
        if (!target || target >= (1ull << 31) || (target >= base && target < base + page))
            throw std::runtime_error("invalid_scoped_callback_target");
        const auto delta = int64_t(target) - int64_t(pc + (check_arguments ? 11 : 10));
        if (delta < INT32_MIN || delta > INT32_MAX)
            throw std::runtime_error("scoped_callback_out_of_range");
        Stub original{};
        if (memory.read(pc, original) != cpu::CopyResult::ok || original != Stub{0xcc, 0xc3})
            throw std::runtime_error("invalid_scoped_callback_stub");
        Stub stub{0xcc, 0x48, 0x83, 0xec, 8,  // INT3; sub rsp,8
                  0xe8, 0, 0, 0, 0,          // call rel32
                  0x48, 0x83, 0xc4, 8,        // add rsp,8
                  0xcc, 0xc3};                // INT3; ret
        // The validated wrapper sets EAX to -1 to enter the allocator.
        // A nonnegative failure returns directly, leaving no callback frame.
        if (check_arguments) stub = {
            0xcc, 0x85, 0xc0, 0x79, 0x0a, // INT3; test eax,eax; jns RET
            0x51, 0xe8, 0, 0, 0, 0,      // push rcx; call rel32
            0x59, 0x90, 0x90, 0xcc, 0xc3 // pop rcx; nop; nop; INT3; ret
        };
        const auto rel32 = static_cast<int32_t>(delta);
        std::memcpy(stub.data() + (check_arguments ? 7 : 6), &rel32, sizeof(rel32));
        engine.write(pc, stub);
        owner = &memory;
        targets[(pc - base) / stride] = target;
        guarded[(pc - base) / stride] = check_arguments;
    }

    bool accepts_nested_call(const cpu::Registers& regs) const {
        if (!active()) return true;
        const auto& frame = stack.frames().back();
        return regs.fs == frame.fs && regs.rsp < frame.rsp - 16;
    }

    // A tail JMP leaves the trampoline CALL's return address on top of
    // the stack. Only the innermost live frame can own this continuation.
    bool accepts_tail(const cpu::Registers& regs, uint64_t caller) const {
        if (!active()) return false;
        const auto& frame = stack.frames().back();
        if (regs.fs != frame.fs || regs.rsp != frame.rsp - 16 || caller != link(frame.pc))
            return false;
        std::array<uint8_t, 8> bytes;
        return owner->read(regs.rsp, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == caller &&
               owner->read(frame.rsp, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == frame.caller;
    }

    void enter(uint64_t pc, const cpu::Registers& regs, uint64_t caller) {
        if (!installed(pc) || regs.rip != pc + 1 || regs.rsp < 16 || regs.rsp > limit - 8 ||
            regs.rsp % 16 != 8 || !caller || caller >= limit || word(*owner, regs.rsp) != caller)
            throw std::runtime_error("invalid_scoped_callback_entry");
        const bool trampoline = caller >= base && caller < base + page;
        if (trampoline ? !accepts_tail(regs, caller)
                       : !accepts_nested_call(regs))
            throw std::runtime_error("invalid_scoped_callback_nesting");
        for (const auto& frame : stack.frames())
            if (targets[(frame.pc - base) / stride] == targets[(pc - base) / stride])
                throw std::runtime_error("recursive_scoped_callback");
        stack.push({pc, regs.rsp, regs.fs, caller});
    }

    bool return_slot(uint64_t pc) const { return pc >= 14 && installed(pc - 14); }

    bool finish(uint64_t pc, const cpu::Registers& regs, cpu::GuestMemory& memory) {
        if (!return_slot(pc)) return false;
        if (!active() || owner != &memory) throw std::runtime_error("unsolicited_scoped_callback_return");
        // After the callback's RET and the stack adjustment, the original
        // caller is again on top. The nested CALL left its link two words below.
        const bool returned = stack.finish(regs, [&](const auto& frame) {
            return pc == frame.pc + 14 && regs.rip == pc + 1 &&
                   word(memory, frame.rsp) == frame.caller && word(memory, frame.rsp - 16) == link(frame.pc);
        });
        if (!returned) throw std::runtime_error("invalid_scoped_callback_return");
        return true;
    }
};
}
