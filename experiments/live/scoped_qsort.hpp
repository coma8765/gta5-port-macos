#pragma once
#include "scoped_comparator.hpp"
#include "services/scoped_sort.hpp"
#include "services/batch11.hpp"
#include <unordered_map>

namespace ps5::runtime::live_profile {
class ScopedQsort : private ScopedComparator {
    struct Sort {
        cpu::Engine* owner;
        uint64_t sp, fs, caller, stub, compare, original_rax;
        services::ScopedSort state{};
    };
    services::ScopedSort::Limit limit;
    std::unordered_map<unsigned, Sort> pending;
    static void compare(cpu::Engine& engine, unsigned thread, const Sort& s) {
        const auto [lhs, rhs] = s.state.operands();
        invoke(engine, thread, s, lhs, rhs, "invalid_qsort_stack");
    }

  public:
    explicit ScopedQsort(services::ScopedSort::Limit limit = services::ScopedSort::Limit::standard)
        : limit(limit) {}
    bool verified_u32(cpu::GuestMemory& memory, const cpu::Registers& r) const {
        return limit != services::ScopedSort::Limit::automatic && services::verified_sort_u32(memory, r);
    }
    using ScopedComparator::stop;
    static void install(cpu::Engine& engine, uint64_t stub) {
        ScopedComparator::install(engine, stub, "invalid_qsort_stub");
    }
    bool active() const { return !pending.empty(); }
    bool active(unsigned thread) const { return pending.contains(thread); }
    bool accepts(unsigned thread, const cpu::Registers& r, uint64_t caller) const {
        const auto it = pending.find(thread);
        if (it == pending.end()) return false;
        const auto& s = it->second;
        return r.fs == s.fs && r.rsp == s.sp - 32 && caller == link(s.stub);
    }
    // Returns true for synchronous completion, false for guest callbacks.
    bool begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t caller, uint64_t bottom,
               uint64_t top, uint64_t stub, const loader::Mapping* image = nullptr) {
        if (active(thread)) throw std::runtime_error("unsupported_nested_qsort");
        if (!valid_stack(r.rsp, bottom, top) || !caller || !stub || stub > UINT64_MAX - code.size() ||
            read(engine.memory(), r.rsp, "invalid_qsort_stack") != caller)
            throw std::runtime_error("invalid_qsort_entry");
        Sort s{&engine, r.rsp, r.fs, caller, stub, r.rcx, r.rax};
        s.state.begin(engine.memory(), r, limit);
        // The guest array may be on the caller's stack, above our return address.
        if (r.rdi < r.rsp + 8 && r.rdi + (r.rsi * r.rdx - 1) >= r.rsp - 32)
            throw std::runtime_error("invalid_qsort_entry");
        if (limit == services::ScopedSort::Limit::live && image && r.rdx >= 4 && r.rcx >= image->bias) {
            const auto offset = r.rcx - image->bias;
            constexpr auto length = services::ascending_u32_key.size();
            const auto segment_it = std::ranges::find_if(image->module.segments, [&](const auto& segment) {
                return (segment.flags == 1 || segment.flags == 5) && segment.filesz >= length &&
                       segment.filesz <= segment.memsz && offset >= segment.vaddr &&
                       offset - segment.vaddr <= segment.filesz - length;
            });
            if (segment_it != image->module.segments.end() &&
                services::disjoint_u32_comparator(r.rcx, r.rdi, r.rsi * r.rdx)) {
                // Inspect immutable instructions, including execute-only image text.
                // Record and stack accesses still use checked guest data permissions.
                std::array<uint8_t, length> body{};
                auto status = engine.memory().read(r.rcx, body);
                if (status == cpu::CopyResult::protected_access && segment_it->flags == 1) {
                    engine.read(r.rcx, body);
                    status = cpu::CopyResult::ok;
                }
                if (status == cpu::CopyResult::ok && body == services::ascending_u32_key) {
                    s.state.finish_u32_key(engine.memory());
                    return true;
                }
            }
        }
        auto it = pending.emplace(thread, std::move(s)).first;
        try {
            compare(engine, thread, it->second);
        } catch (...) {
            pending.erase(it);
            throw;
        }
        return false;
    }
    bool resume(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t bottom, uint64_t top) {
        auto it = pending.find(thread);
        if (it == pending.end()) throw std::runtime_error("unsolicited_qsort_return");
        auto& s = it->second;
        auto& memory = engine.memory();
        if (s.owner != &engine || r.fs != s.fs || r.rsp != s.sp || r.rip != stop(s.stub) + 1 ||
            !valid_stack(r.rsp, bottom, top) || read(memory, s.sp, "invalid_qsort_stack") != s.stub ||
            read(memory, s.sp - 32, "invalid_qsort_stack") != link(s.stub))
            throw std::runtime_error("invalid_qsort_return");
        if (!s.state.resume(memory, int32_t(r.rax))) {
            compare(engine, thread, s);
            return false;
        }
        if (memory.write(s.sp, std::bit_cast<Word>(s.caller)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_qsort_stack");
        engine.set_rax(thread, s.original_rax);
        pending.erase(it);
        return true;
    }
};
} // namespace ps5::runtime::live_profile
