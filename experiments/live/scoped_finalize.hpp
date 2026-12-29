#pragma once
#include "scoped_comparator.hpp"
#include "services/scoped_cxx.hpp"

#include <unordered_map>

namespace ps5::runtime::live_profile {
// Each nested call retains its own filter and caller. Guest destructors
// execute on the scheduled thread via the existing SysV callback frame.
class ScopedFinalize : private ScopedComparator {
    struct Frame {
        uint64_t sp, fs, caller, stub, dso, result, compare{};
    };
    std::unordered_map<unsigned, std::vector<Frame>> frames;

    static bool launch(services::ScopedCxx& cxx, cpu::Engine& engine, unsigned thread, Frame& frame) {
        return cxx.finalize_next(frame.dso, [&](const auto& record) {
            frame.compare = record.callback;
            invoke(engine, thread, frame, record.argument, 0, "invalid_finalize_stack");
        });
    }
    void pop(unsigned thread) {
        auto& stack = frames.at(thread);
        stack.pop_back();
        if (stack.empty()) frames.erase(thread);
    }
public:
    using ScopedComparator::stop;
    static void install(cpu::Engine& engine, uint64_t stub) {
        ScopedComparator::install(engine, stub, "invalid_finalize_stub");
    }
    bool active() const { return !frames.empty(); }
    bool active(unsigned thread) const { return frames.contains(thread); }
    bool accepts(unsigned thread, const cpu::Registers& r, uint64_t caller) const {
        auto it = frames.find(thread);
        if (it == frames.end()) return false;
        const auto& f = it->second.back();
        return r.fs == f.fs && r.rsp == f.sp - 32 && caller == link(f.stub);
    }
    bool begin(services::ScopedCxx& cxx, cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
               uint64_t caller, uint64_t bottom, uint64_t top, uint64_t stub) {
        if (!valid_stack(r.rsp, bottom, top) || !caller ||
            read(engine.memory(), r.rsp, "invalid_finalize_stack") != caller)
            throw std::runtime_error("invalid_finalize_entry");
        auto& stack = frames[thread];
        if (!stack.empty() && (stack.size() >= services::ScopedCxx::exit_limit ||
            stack.back().fs != r.fs || r.rsp > stack.back().sp - 32))
            throw std::runtime_error("invalid_nested_finalize");
        stack.push_back({r.rsp, r.fs, caller, stub, r.rdi, r.rax});
        try {
            if (launch(cxx, engine, thread, stack.back())) return true;
        } catch (...) {
            pop(thread);
            throw;
        }
        pop(thread);
        return false;
    }
    bool resume(services::ScopedCxx& cxx, cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
                uint64_t bottom, uint64_t top) {
        auto it = frames.find(thread);
        if (it == frames.end()) throw std::runtime_error("unsolicited_finalize_return");
        auto& f = it->second.back();
        auto& memory = engine.memory();
        if (r.fs != f.fs || r.rsp != f.sp || r.rip != stop(f.stub)+1 || !valid_stack(f.sp, bottom, top) ||
            read(memory, f.sp, "invalid_finalize_stack") != f.stub ||
            read(memory, f.sp - 32, "invalid_finalize_stack") != link(f.stub))
            throw std::runtime_error("invalid_finalize_return");
        if (launch(cxx, engine, thread, f)) return false;
        if (memory.write(f.sp, std::bit_cast<Word>(f.caller)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_finalize_stack");
        engine.set_rax(thread, f.result);
        pop(thread);
        return true;
    }
};
}
