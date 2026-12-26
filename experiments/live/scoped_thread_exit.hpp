#pragma once

#include "profile.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
// One list per guest thread lifetime. The executable image stays resident for
// the session. The object and DSO are opaque guest values, never host pointers.
class ScopedThreadExit {
    struct Record { uint64_t target, object, dso; };
    std::vector<Record> pending;
    cpu::Engine* owner{};
    unsigned id{};
    uint64_t sp{}, fs{}, result{};
    using Word = std::array<uint8_t, 8>;

    static uint64_t read(cpu::GuestMemory& memory, uint64_t at) {
        Word bytes{};
        if (memory.read(at, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_thread_exit_stack");
        return std::bit_cast<uint64_t>(bytes);
    }
    void launch(cpu::Engine& engine, unsigned thread, uint64_t stack) {
        const auto& next = pending.back();
        if (engine.memory().write(stack - 16, std::bit_cast<Word>(next.object)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_thread_exit_stack");
        engine.set_rax(thread, next.target);
        // Pop before calling. Registrations by a destructor run before older ones.
        pending.pop_back();
    }

public:
    static constexpr size_t limit = 256;
    static constexpr uint64_t return_trap = callbacks + 0x80;
    static constexpr uint64_t entry = return_trap + 1;
    static constexpr uint64_t link = entry + 14, stop = link + 4;

    static void install(cpu::Engine& engine) {
        if (engine.began_execution()) throw std::runtime_error("late_thread_exit_install");
        // The worker RET lands on INT3. The startup exit hook resumes at
        // callbacks+2. Explicit pthread_exit enters via its normal import RET.
        static_assert(entry - (callbacks + 4) <= 127);
        engine.write(callbacks + 2, std::array<uint8_t, 2>{0xeb, entry - (callbacks + 4)});
        engine.write(return_trap, std::to_array<uint8_t>({
            0xcc,
            0x48,0x83,0xe4,0xf0, // and rsp,-16
            0x48,0x83,0xec,0x10, // sub rsp,16
            0x48,0x8b,0x3c,0x24, // mov rdi,[rsp]
            0xff,0xd0,           // call rax
            0x48,0x83,0xc4,0x10, // add rsp,16
            0xcc,                // checked return
            0xeb,0xeb            // jmp entry
        }));
    }
    static bool executable(const loader::Mapping& image, uint64_t target) {
        if (!target || target < image.bias) return false;
        const auto offset = target - image.bias;
        return std::ranges::any_of(image.module.segments, [&](const auto& s) {
            return (s.flags & 3) == 1 && offset >= s.vaddr && offset - s.vaddr < s.filesz;
        });
    }
    size_t size() const { return pending.size(); }
    bool active() const { return owner != nullptr; }
    uint64_t add(const loader::Mapping& image, const cpu::Registers& r) {
        if (!executable(image, r.rdi)) throw std::runtime_error("invalid_thread_exit_target");
        if (pending.size() >= limit) throw std::runtime_error("thread_exit_limit");
        pending.push_back({r.rdi, r.rsi, r.rdx});
        return 0;
    }
    template<class A> void checkpoint(A& ar) {
        // As for live bsearch and AGC callbacks, never serialize host continuations.
        if (active()) throw std::runtime_error("checkpoint_pending_thread_exit");
        uint64_t count = pending.size();
        ar(count);
        if (count > limit) throw std::runtime_error("checkpoint_thread_exit_limit");
        if (ar.loading()) pending.resize(count);
        for (auto& r : pending) ar(r.target, r.object, r.dso);
    }
    void validate(const loader::Mapping& image) const {
        for (const auto& r : pending)
            if (!executable(image, r.target)) throw std::runtime_error("invalid_thread_exit_target");
    }
    bool accepts(const cpu::Registers& r, uint64_t caller) const {
        return active() && r.fs == fs && r.rsp == sp - 24 && caller == link;
    }
    bool begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
               uint64_t bottom, uint64_t top, uint64_t value, bool via_ret = false) {
        if (active()) throw std::runtime_error("recursive_thread_exit");
        if (pending.empty()) return false;
        const bool worker_return = r.rip == entry && r.rsp == top;
        const bool main_exit = r.rip == callbacks + 2;
        if (top >= (1ull << 47) || r.rsp > top || r.rsp < bottom ||
            (via_ret ? (r.rsp % 16 != 8 || top - r.rsp < 8) : (!worker_return && !main_exit)))
            throw std::runtime_error("invalid_thread_exit_entry");
        const uint64_t stack = via_ret ? r.rsp + 8 : r.rsp & ~uint64_t{15};
        if (stack < bottom || stack - bottom < 24)
            throw std::runtime_error("invalid_thread_exit_entry");
        if (via_ret) {
            std::array<uint8_t, 1> ret{};
            if (engine.memory().read(r.rip, ret) != cpu::CopyResult::ok || ret[0] != 0xc3 ||
                engine.memory().write(r.rsp, std::bit_cast<Word>(entry)) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_thread_exit_entry");
        }
        launch(engine, thread, stack);
        owner = &engine;
        id = thread;
        sp = stack;
        fs = r.fs;
        result = value;
        return true;
    }
    std::optional<uint64_t> resume(cpu::Engine& engine, unsigned thread, const cpu::Registers& r) {
        if (owner != &engine || thread != id || r.fs != fs || r.rsp != sp ||
            r.rip != stop + 1 || read(engine.memory(), sp - 24) != link)
            throw std::runtime_error("invalid_thread_exit_return");
        if (!pending.empty()) {
            launch(engine, thread, sp);
            return std::nullopt;
        }
        owner = nullptr;
        return result;
    }
};
}
