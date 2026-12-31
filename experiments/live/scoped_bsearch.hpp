#pragma once
#include "scoped_comparator.hpp"
#include "scoped_thread_exit.hpp"
#include <span>
#include <unordered_map>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8 libc/src/FileAndHeap.cpp:1706-1725. Guest comparators
// run as ordinary scheduled guest code. Validate callbacks against file-backed
// executable text in the resident startup images. Like ScopedGrowth,
// resume at the service RET, preserving the outer link until completion.
class ScopedBsearch : private ScopedComparator {
    struct Search {
        uint64_t sp, fs, caller, stub, compare, key, base, size, count, first{};
        uint64_t element() const { return base + (first + count / 2) * size; }
    };
    std::unordered_map<unsigned, Search> pending;

  public:
    using ScopedComparator::stop;
    static void install(cpu::Engine& engine, uint64_t stub) {
        ScopedComparator::install(engine, stub, "invalid_bsearch_stub");
    }
    bool active() const { return !pending.empty(); }
    bool active(unsigned thread) const { return pending.contains(thread); }
    bool accepts(unsigned thread, const cpu::Registers& r, uint64_t caller) const {
        return accepts_tail(pending, thread, r, caller);
    }
    void begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t caller, uint64_t bottom,
               uint64_t top, uint64_t stub, std::span<const loader::Mapping> images) {
        if (!std::ranges::any_of(images, [&](const auto& image) {
                return ScopedThreadExit::executable(image, r.r8);
            })) throw std::runtime_error("invalid_bsearch_target");
        if (active(thread)) throw std::runtime_error("unsupported_nested_bsearch");
        if (!r.rsi || !r.rdx || !r.rcx || r.rdx > UINT64_MAX / r.rcx ||
            r.rsi > UINT64_MAX - (r.rdx * r.rcx - 1))
            throw std::runtime_error("invalid_bsearch_range");
        if (!valid_stack(r.rsp, bottom, top) || !caller || read(engine.memory(), r.rsp, "invalid_bsearch_stack") != caller)
            throw std::runtime_error("invalid_bsearch_entry");
        Search s{r.rsp, r.fs, caller, stub, r.r8, r.rdi, r.rsi, r.rcx, r.rdx};
        pending.emplace(thread, s);
        try {
            invoke(engine, thread, s, s.key, s.element(), "invalid_bsearch_stack");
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
            read(memory, s.sp, "invalid_bsearch_stack") != s.stub || read(memory, s.sp - 32, "invalid_bsearch_stack") != link(s.stub))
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
                invoke(engine, thread, s, s.key, s.element(), "invalid_bsearch_stack");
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
