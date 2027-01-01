#pragma once
#include "scoped_comparator.hpp"
#include "callback_profile.hpp"
#include "cpu/native_session.hpp"
#include "services/scoped_sort.hpp"
#include "services/integer_comparator.hpp"
#include <unordered_map>

namespace ps5::runtime::live_profile {
class ScopedQsort : private ScopedComparator {
    struct Sort {
        cpu::Engine* owner;
        uint64_t sp, fs, caller, stub, compare, original_rax;
        services::ScopedSort state{};
    };
    services::ScopedSort::Limit limit;
    bool reuse_proof;
    std::unordered_map<unsigned, Sort> pending;
    static void compare(cpu::Engine& engine, unsigned thread, const Sort& s) {
        const auto [lhs, rhs] = s.state.operands();
        invoke(engine, thread, s, lhs, rhs, "invalid_qsort_stack");
    }

    using Checks = CallbackProfile::SortChecks;
    size_t verified_key(cpu::Engine& engine, const loader::Mapping& image,
                        const cpu::Registers& r, uint64_t bottom, Checks* checks) const {
        if (r.rcx < image.bias) return 0;
        const auto offset = r.rcx - image.bias;
        const auto size = r.rsi * r.rdx; // Extent checked by ScopedSort::begin.
        for (const auto& segment : image.module.segments) {
            if ((segment.flags != 1 && segment.flags != 5) || segment.filesz > segment.memsz ||
                offset < segment.vaddr || offset - segment.vaddr >= segment.filesz) continue;
            std::array<uint8_t, services::IntegerComparator::max_bytes> body{};
            const auto length = std::min<uint64_t>(body.size(), segment.filesz - (offset - segment.vaddr));
            if (length > UINT64_MAX-r.rcx ||
                (r.rcx < r.rdi ? r.rdi-r.rcx < length : r.rcx-r.rdi < size)) return 0;
            auto code = std::span(body).first(length);
            auto status = engine.memory().read(r.rcx, code);
            if (status == cpu::CopyResult::protected_access && segment.flags == 1)
                engine.read(r.rcx, code);
            else if (status != cpu::CopyResult::ok) return 0;

            // In addition to the bridge frame a leaf may spill into the
            // 128-byte SysV red zone. It must be writable and disjoint.
            constexpr uint64_t scratch = 32 + 128;
            if (r.rsp - bottom < scratch ||
                (r.rdi < r.rsp + 8 && r.rdi + size - 1 >= r.rsp - scratch)) return 0;
            const auto low = r.rsp - scratch;
            if (!cpu::native_checkpoint_view(engine, low, scratch+8, 6,
                    engine.gpu_readable(low, scratch+8), engine.gpu_writable(low, scratch+8))) return 0;
            // The live read above retains permission and fault behavior (including
            // execute-only text). Only the semantic decode can be elided.
            if (reuse_proof) {
                using namespace cpu::arm_native;
                const auto proof = cpu::native_callback(engine, {image.bias + segment.vaddr,
                    segment.filesz, r.rcx, Callback::Kind::qsort});
                if (proof.unsigned_key) {
                    if (proof.unsigned_key > r.rdx) return 0;
                    if (checks) ++checks->metadata;
                    return proof.unsigned_key;
                }
                if (checks) {
                    using Status = CallbackProof::Status;
                    switch (proof.status) {
                    case Status::no_owner: ++checks->no_owner; break;
                    case Status::stale: ++checks->stale; break;
                    case Status::wrong_image: ++checks->wrong_image; break;
                    case Status::absent: ++checks->absent; break;
                    case Status::wrong_abi: ++checks->wrong_abi; break;
                    case Status::unsupported: ++checks->unsupported; break;
                    case Status::proven: break;
                    }
                }
            } else if (checks) ++checks->disabled;
            if (checks) ++checks->decodes;
            const auto key = services::IntegerComparator::unsigned_key(code);
            if (checks && key && key <= r.rdx) ++checks->runtime;
            return key <= r.rdx ? key : 0;
        }
        return 0;
    }

  public:
    explicit ScopedQsort(services::ScopedSort::Limit limit = services::ScopedSort::Limit::standard,
                         bool reuse_proof = false)
        : limit(limit), reuse_proof(reuse_proof) {}
    using ScopedComparator::stop;
    static void install(cpu::Engine& engine, uint64_t stub) {
        ScopedComparator::install(engine, stub, "invalid_qsort_stub");
    }
    bool active() const { return !pending.empty(); }
    bool active(unsigned thread) const { return pending.contains(thread); }
    bool accepts(unsigned thread, const cpu::Registers& r, uint64_t caller) const {
        return accepts_tail(pending, thread, r, caller);
    }
    // Returns true for synchronous completion, false for guest callbacks.
    bool begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t caller, uint64_t bottom,
               uint64_t top, uint64_t stub, const loader::Mapping* image = nullptr,
               Checks* checks = nullptr) {
        if (active(thread)) throw std::runtime_error("unsupported_nested_qsort");
        if (!valid_stack(r.rsp, bottom, top) || !caller || !stub || stub > UINT64_MAX - code.size() ||
            read(engine.memory(), r.rsp, "invalid_qsort_stack") != caller)
            throw std::runtime_error("invalid_qsort_entry");
        Sort s{&engine, r.rsp, r.fs, caller, stub, r.rcx, r.rax};
        s.state.begin(engine.memory(), r, limit);
        // The guest array may be on the caller's stack, above our return address.
        if (r.rdi < r.rsp + 8 && r.rdi + (r.rsi * r.rdx - 1) >= r.rsp - 32)
            throw std::runtime_error("invalid_qsort_entry");
        if (limit != services::ScopedSort::Limit::standard && image && r.rdx >= 2) {
            using Clock = std::chrono::steady_clock;
            const auto start = checks ? Clock::now() : Clock::time_point{};
            const auto before = checks ? checks->decodes : 0;
            const auto key = verified_key(engine, *image, r, bottom, checks);
            if (checks) {
                checks->verify_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
                checks->guest += !key;
                checks->state += !key && checks->decodes == before;
            }
            if (key) {
                s.state.finish_unsigned_key(engine.memory(), key);
                return true;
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
            cpu::offer_comparison_resume(engine, thread, r);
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
