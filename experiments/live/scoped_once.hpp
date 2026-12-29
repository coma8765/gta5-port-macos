#pragma once
#include "scoped_comparator.hpp"

#include <algorithm>
#include <vector>

namespace ps5::runtime::live_profile {
// AnyPS5 libc/src/CxxAbiSupport.cpp, _Execute_once. Only a successful
// callback publishes the 32-bit flag. Contenders park in the guest scheduler
// while their owner can call services or initialize a different flag.
class ScopedOnce : private ScopedComparator {
    using Flag = std::array<uint8_t, 4>;
    struct Frame {
        cpu::Engine* owner;
        unsigned thread;
        uint64_t sp, fs, caller, stub, compare, flag;
    };
    std::vector<Frame> frames;

    auto current(unsigned thread) const {
        return std::ranges::find(frames.rbegin(), frames.rend(), thread, &Frame::thread);
    }
public:
    using ScopedComparator::stop;
    static void install(cpu::Engine& engine, uint64_t stub) {
        ScopedComparator::install(engine, stub, "invalid_once_stub", Arguments::once);
    }
    bool active() const { return !frames.empty(); }
    bool active(unsigned thread) const { return current(thread) != frames.rend(); }
    bool accepts(unsigned thread, const cpu::Registers& r, uint64_t caller) const {
        auto f = current(thread);
        return f != frames.rend() && r.fs == f->fs && r.rsp == f->sp - 32 && caller == link(f->stub);
    }

    // False is the synchronous return path (1), including an inaccessible
    // flag per this CRT. Never call guest code or touch errno on that path.
    bool begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t caller,
               uint64_t bottom, uint64_t top, uint64_t stub, auto executable) {
        auto& memory = engine.memory();
        for (const auto& f : frames)
            if (f.flag == r.rdi)
                throw std::runtime_error(f.thread == thread ? "recursive_scoped_once" : "scoped_lock_wait");
        Flag flag{};
        if (!r.rdi || r.rdi > UINT64_MAX - 3 || memory.read(r.rdi, flag) != cpu::CopyResult::ok ||
            flag != Flag{} || memory.write(r.rdi, flag) != cpu::CopyResult::ok) return false;
        if (!r.rsi || !executable(r.rsi)) throw std::runtime_error("invalid_once_target");
        if (!valid_stack(r.rsp, bottom, top) || !caller ||
            (r.rdi <= r.rsp + 7 && r.rdi + 3 >= r.rsp - 32) ||
            read(memory, r.rsp, "invalid_once_stack") != caller)
            throw std::runtime_error("invalid_once_entry");
        auto outer = current(thread);
        if (frames.size() >= 64 || (outer != frames.rend() &&
            (outer->owner != &engine || outer->fs != r.fs || r.rsp > outer->sp - 32)))
            throw std::runtime_error("invalid_nested_once");
        frames.push_back({&engine, thread, r.rsp, r.fs, caller, stub, r.rsi, r.rdi});
        try { invoke(engine, thread, frames.back(), 0, r.rdx, "invalid_once_stack"); }
        catch (...) { frames.pop_back(); throw; }
        return true;
    }

    uint64_t resume(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t bottom, uint64_t top) {
        auto f = current(thread);
        if (f == frames.rend()) throw std::runtime_error("unsolicited_once_return");
        auto& memory = engine.memory();
        if (f->owner != &engine || f->fs != r.fs || r.rsp != f->sp || r.rip != stop(f->stub) + 1 ||
            !valid_stack(r.rsp, bottom, top) || read(memory, f->sp, "invalid_once_stack") != f->stub ||
            read(memory, f->sp - 32, "invalid_once_stack") != link(f->stub))
            throw std::runtime_error("invalid_once_return");
        Flag flag{};
        if (memory.read(f->flag, flag) != cpu::CopyResult::ok || flag != Flag{})
            throw std::runtime_error("invalid_once_flag");
        if (memory.write(f->sp, std::bit_cast<Word>(f->caller)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_once_stack");
        const bool success = uint32_t(r.rax) != 0;
        if (success && memory.write(f->flag, Flag{1}) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_once_flag");
        frames.erase(std::prev(f.base()));
        engine.set_rax(thread, success);
        return success;
    }
};
}
