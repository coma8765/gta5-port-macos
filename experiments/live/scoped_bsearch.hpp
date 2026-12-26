#pragma once
#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <stdexcept>
#include <unordered_map>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8 libc/src/FileAndHeap.cpp:1706-1725. Guest comparators
// run as ordinary scheduled guest code. The live dispatcher qualifies the
// callback against the executable image before begin(). Like ScopedGrowth,
// resume at the service RET, preserving the outer link until completion.
class ScopedBsearch {
    static constexpr std::array<uint8_t, 21> code{
        0x48, 0x83, 0xec, 0x20,       // sub rsp,32
        0x48, 0x8b, 0x3c, 0x24,       // mov rdi,[rsp]
        0x48, 0x8b, 0x74, 0x24, 0x08, // mov rsi,[rsp+8]
        0xff, 0xd0,                   // call rax
        0x48, 0x83, 0xc4, 0x18,       // add rsp,24
        0xcc, 0xc3                    // int3, ret
    };
    struct Search {
        uint64_t sp, fs, caller, stub, compare, key, base, size, count, first{};
        uint64_t element() const { return base + (first + count / 2) * size; }
    };
    std::unordered_map<unsigned, Search> pending;
    using Word = std::array<uint8_t, 8>;
    static uint64_t read(cpu::GuestMemory& memory, uint64_t at) {
        Word word{};
        if (memory.read(at, word) != cpu::CopyResult::ok) throw std::runtime_error("invalid_bsearch_stack");
        return std::bit_cast<uint64_t>(word);
    }
    static bool valid_stack(uint64_t sp, uint64_t bottom, uint64_t top) {
        return sp % 16 == 8 && sp >= bottom && sp - bottom >= 32 && sp < top && top - sp >= 8;
    }
    static void invoke(cpu::Engine& engine, unsigned thread, const Search& s) {
        const std::array<uint64_t, 4> frame{s.key, s.element(), 0, s.stub};
        if (engine.memory().write(s.sp - 24, std::bit_cast<std::array<uint8_t, 32>>(frame)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_bsearch_stack");
        engine.set_rax(thread, s.compare);
    }

  public:
    static constexpr uint64_t stop(uint64_t stub) { return stub + code.size() - 2; }
    static void install(cpu::Engine& engine, uint64_t stub) {
        if (!stub || stub > UINT64_MAX - code.size() || engine.began_execution())
            throw std::runtime_error("invalid_bsearch_stub");
        engine.write(stub, code);
    }
    bool active() const { return !pending.empty(); }
    bool active(unsigned thread) const { return pending.contains(thread); }
    void begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t caller, uint64_t bottom,
               uint64_t top, uint64_t stub) {
        if (active(thread)) throw std::runtime_error("unsupported_nested_bsearch");
        if (!r.r8 || !r.rsi || !r.rdx || !r.rcx || r.rdx > UINT64_MAX / r.rcx ||
            r.rsi > UINT64_MAX - (r.rdx * r.rcx - 1))
            throw std::runtime_error("invalid_bsearch_range");
        if (!valid_stack(r.rsp, bottom, top) || !caller || read(engine.memory(), r.rsp) != caller)
            throw std::runtime_error("invalid_bsearch_entry");
        Search s{r.rsp, r.fs, caller, stub, r.r8, r.rdi, r.rsi, r.rcx, r.rdx};
        pending.emplace(thread, s);
        try {
            invoke(engine, thread, s);
        } catch (...) {
            pending.erase(thread);
            throw;
        }
    }
    bool resume(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t bottom, uint64_t top) {
        auto it = pending.find(thread);
        if (it == pending.end()) throw std::runtime_error("unsolicited_bsearch_return");
        auto& s = it->second;
        auto& memory = engine.memory();
        if (r.fs != s.fs || r.rsp != s.sp || r.rip != stop(s.stub) + 1 || !valid_stack(r.rsp, bottom, top) ||
            read(memory, s.sp) != s.stub || read(memory, s.sp - 32) != s.stub + 15)
            throw std::runtime_error("invalid_bsearch_return");
        const auto result = int32_t(r.rax);
        const auto found = result ? 0 : s.element();
        if (result) {
            const auto half = s.count / 2;
            if (result < 0)
                s.count = half;
            else {
                s.first += half + 1;
                s.count -= half + 1;
            }
            if (s.count) {
                invoke(engine, thread, s);
                return false;
            }
        }
        if (memory.write(s.sp, std::bit_cast<Word>(s.caller)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_bsearch_stack");
        engine.set_rax(thread, found);
        pending.erase(it);
        return true;
    }
};
} // namespace ps5::runtime::live_profile
