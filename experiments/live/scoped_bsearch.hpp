#pragma once
#include "scoped_comparator.hpp"
#include "scoped_thread_exit.hpp"
#include "cpu/native_session.hpp"
#include "services/compare.hpp"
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
        void advance(bool left) {
            const auto half = count / 2;
            if (left) count = half;
            else {
                first += half + 1;
                count -= half + 1;
            }
        }
    };
    std::unordered_map<unsigned, Search> pending;

    // Only the spill-free leaf has exactly these two reads, in this order,
    // and leaves no red-zone or register effects beyond the bridge itself.
    static bool try_unsigned(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
                             const loader::Mapping& image, Search s) {
        constexpr auto body = services::ascending_u32_key;
        const auto bytes = s.size * s.count; // checked by begin
        auto overlaps = [](uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
            return a < b ? b - a < n : a - b < m;
        };
        if (!s.key || s.key > UINT64_MAX - 4 || s.size < 4 || s.sp >= (1ull << 47) ||
            !s.stub || s.stub > UINT64_MAX - code.size() ||
            overlaps(s.key, 4, s.base, bytes) || overlaps(s.key, 4, s.sp - 32, 40) ||
            overlaps(s.base, bytes, s.sp - 32, 40)) return false;

        const auto offset = s.compare - image.bias;
        const auto seg = std::ranges::find_if(image.module.segments, [&](const auto& v) {
            return v.flags == 5 && v.filesz <= v.memsz && offset >= v.vaddr &&
                   v.filesz >= body.size() && offset - v.vaddr <= v.filesz - body.size();
        });
        if (seg == image.module.segments.end() || seg->filesz > UINT64_MAX - (image.bias + seg->vaddr))
            return false;
        using namespace cpu::arm_native;
        const auto proof = cpu::native_callback(engine, {image.bias + seg->vaddr, seg->filesz,
                                                         s.compare, Callback::Kind::bsearch});
        if (proof.status != CallbackProof::Status::proven || proof.unsigned_key != 4) return false;
        // Ordinary data and immutable executable ranges cannot alias. Decline
        // hooked, shared or pending memory before reading either operand.
        const auto flags = cpu::native_bsearch_flags(engine, thread, r, s.stub, code.size(), body.size());
        if (!flags) return false;
        auto& memory = engine.memory();
        auto matches = [&](uint64_t at, auto expected) {
            auto live = expected;
            return memory.read(at, live) == cpu::CopyResult::ok && live == expected;
        };
        if (!matches(s.compare, body) || !matches(s.stub, code)) return false;

        uint64_t found = 0, last;
        do {
            last = s.element();
            std::array<uint8_t, 4> key, record;
            if (memory.read(s.key, key) != cpu::CopyResult::ok ||
                memory.read(last, record) != cpu::CopyResult::ok) return false;
            const auto lhs = std::bit_cast<uint32_t>(key), rhs = std::bit_cast<uint32_t>(record);
            if (lhs == rhs) {
                found = last;
                break;
            }
            s.advance(lhs < rhs);
        } while (s.count);

        // No guest observer between probes. Publish exactly the bytes left
        // by the last CALL and restored caller. Never retry after this point.
        const std::array<uint64_t, 4> frame{link(s.stub), s.key, last, 0};
        if (memory.write(s.sp - 32, std::bit_cast<std::array<uint8_t, 32>>(frame)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_bsearch_stack");
        cpu::finish_native_bsearch(engine, thread, last, *flags);
        engine.set_rax(thread, found);
        return true;
    }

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
    bool begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t caller, uint64_t bottom,
               uint64_t top, uint64_t stub, std::span<const loader::Mapping> images, bool specialize = false) {
        const auto image = std::ranges::find_if(images, [&](const auto& image) {
                return ScopedThreadExit::executable(image, r.r8);
            });
        if (image == images.end()) throw std::runtime_error("invalid_bsearch_target");
        if (active(thread)) throw std::runtime_error("unsupported_nested_bsearch");
        if (!r.rsi || !r.rdx || !r.rcx || r.rdx > UINT64_MAX / r.rcx ||
            r.rsi > UINT64_MAX - (r.rdx * r.rcx - 1))
            throw std::runtime_error("invalid_bsearch_range");
        if (!valid_stack(r.rsp, bottom, top) || !caller || read(engine.memory(), r.rsp, "invalid_bsearch_stack") != caller)
            throw std::runtime_error("invalid_bsearch_entry");
        Search s{r.rsp, r.fs, caller, stub, r.r8, r.rdi, r.rsi, r.rcx, r.rdx};
        if (specialize && pending.empty() && try_unsigned(engine, thread, r, *image, s)) return true;
        pending.emplace(thread, s);
        try {
            invoke(engine, thread, s, s.key, s.element(), "invalid_bsearch_stack");
        } catch (...) {
            pending.erase(thread);
            throw;
        }
        return false;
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
            s.advance(result < 0);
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
