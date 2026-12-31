#pragma once

#include "profile.hpp"
#include "scoped_thread_exit.hpp"
#include "runtime/native_tls.hpp"
#include "services/fallback_kernel.hpp"
#include "services/scoped_posix.hpp"
#include "services/scoped_thread_attrs.hpp"
#include "services/scoped_vm.hpp"

#include <algorithm>
#include <bit>
#include <span>

namespace ps5::runtime::live_profile {
// One per prepared plan, before any guest instruction. The images and engine
// outlive this object. Keep the original first 64 allocations. Once full,
// the scheduler can lend a retired CPU slot and its guarded stack range.
// A new TLS address gives every lifetime a distinct guest pthread handle.
class ScopedWorkers {
public:
    static constexpr unsigned max_workers = services::scoped_worker_limit;
    static constexpr uint64_t return_trap = ScopedThreadExit::return_trap;
    struct Worker {
        unsigned thread{};
        uint64_t fs{}, bottom{}, top{};
        bool detached{};
        int32_t policy{}, priority{}; // zero policy inherits from the creating thread
    };

private:
    using Word = std::array<uint8_t, 8>;
    static constexpr uint64_t arena = 0x200000000ull, stride = 16u << 20;
    static constexpr uint64_t guard_size = 16384, max_stack = 8u << 20;
    static_assert(arena + max_workers * stride <= services::ScopedVm::base);
    friend class ScopedSchedule;
    // Above the guest reservation arena and below all opaque host tokens.
    // Space the handles so even a maximum-size TLS template is disjoint.
    static constexpr uint64_t tls_base = 1ull << 40, tls_stride = 2ull << 20;
    static constexpr unsigned generations = 1u << 24;
    static_assert(tls_base >= services::ScopedVm::end &&
                  tls_base + generations * tls_stride < (1ull << 46));
    static constexpr uint64_t next_fs(unsigned index) {
        return tls_base + (index - max_workers + 1) * tls_stride - 2 * page;
    }
    cpu::Engine& engine;
    std::span<const loader::Mapping> images;
    NativeTlsTemplate tls;
    unsigned created{};

public:
    // The relocated TLS template is frozen before restoring mutable guest pages.
    template<class A> void checkpoint(A& ar) {
        ar(created);
        if (created > max_workers + generations) throw std::runtime_error("checkpoint_worker_limit");
    }

    ScopedWorkers(cpu::Engine& cpu, std::span<const loader::Mapping> modules)
        : engine(cpu), images(modules), tls(cpu, modules, arena + stride - 2 * page) {
        if (images.empty()) throw std::runtime_error("missing_entry");
        // prepare_scoped_entry owns the immutable RX callback page.
        ScopedThreadExit::install(engine);
    }

    ScopedWorkers(cpu::Engine& cpu, const loader::Mapping& main) : ScopedWorkers(cpu, {&main, 1}) {}

    const NativeTls& tls_layout() const { return tls.layout; }

    // AnyPS5 7251c7a8 Pthread/src/Thread.cpp:73,302-319,1424-1455.
    // Return POSIX errno. Only the named interfaces consume the fifth arg.
    uint32_t create(const services::ScopedThreadAttrs& attrs, const cpu::Registers& r,
                    bool named, Worker& out, uint64_t* selected = nullptr) {
        return create_impl(attrs, r, named, out, selected, nullptr);
    }

private:
    uint32_t create_impl(const services::ScopedThreadAttrs& attrs, const cpu::Registers& r,
                         bool named, Worker& out, uint64_t* selected, const Worker* retired) {
        auto& memory = engine.memory();
        if (!r.rdi || !std::ranges::any_of(images, [&](const auto& image) {
                return ScopedThreadExit::executable(image, r.rdx);
            })) return 22;
        if (r.rsi && (r.rsi < r.rdi ? r.rdi - r.rsi : r.rsi - r.rdi) < 8) return 22;
        services::ScopedThreadAttrs::Attributes a;
        if (auto error = attrs.for_create(memory, r.rsi, a)) return error;
        // AnyPS5 Pthread/src/Thread.cpp:681-699. This is guest state only.
        const auto mask = a.affinity_explicit ? services::FallbackKernel::clip_affinity(a.affinity) : 0;
        if (a.affinity_explicit && selected && !mask) return 22;
        if ((a.affinity_explicit && !selected) || a.solo || (!a.inherit && ((a.policy != 1 && a.policy != 3) ||
            a.priority < 256 || a.priority > 767)))
            return 45;
        if (a.stack_address || a.guard_size > guard_size) return 45;
        if (a.stack_size < guard_size || a.stack_size > max_stack) return 22;
        if (named && r.r8) {
            auto bad_name = [&](uint32_t error) {
                return memory.write(r.rdi, Word{}) == cpu::CopyResult::ok ? error : 14u;
            };
            for (unsigned i = 0; ; ++i) {
                if (i == 32) return bad_name(63);
                uint8_t c{};
                if (r.r8 > UINT64_MAX - i || memory.read(r.r8 + i, {&c, 1}) != cpu::CopyResult::ok)
                    return 14;
                if (!c) break;
            }
        }
        if (created >= max_workers && (!retired || created >= max_workers + generations))
            return 35; // EAGAIN: no eligible slot or fresh guest identity
        // Probe the whole output before allocating an irreversible context.
        Word previous{};
        if (r.rdi > UINT64_MAX - 7 || memory.read(r.rdi, previous) != cpu::CopyResult::ok ||
            memory.write(r.rdi, previous) != cpu::CopyResult::ok) return 14;
        const auto base = retired ? retired->bottom - guard_size : arena + created * stride;
        const auto bottom = base + guard_size;
        const auto size = (a.stack_size + guard_size - 1) & ~(guard_size - 1);
        const auto end = bottom + size;
        const auto fs = retired ? next_fs(created) : base + stride - page * 2;
        const auto pages = tls.layout.pages;
        for (const auto& image : images) {
            for (const auto& s : image.module.segments) {
                const auto start = image.bias + s.vaddr;
                auto overlaps = [&](uint64_t low, uint64_t high) {
                    return s.memsz && start < high && (start >= low || s.memsz > low - start);
                };
                if (overlaps(base, base + stride) || overlaps(fs - pages, fs + page)) return 35;
            }
        }
        // Engine mapping/context failures abort the session, never publish
        // a partial handle or retry with a partially mapped worker slot.
        if (retired) {
            // Never unmap a caller-provided output buffer or an unrelated
            // mapping, even when restoring a stale or malformed checkpoint.
            const auto old = retired->fs;
            const bool original = old == base + stride - 2 * page;
            const bool newer = old >= next_fs(max_workers) && old < fs &&
                               (old - next_fs(max_workers)) % tls_stride == 0;
            if (created < max_workers || base < arena || base >= arena + max_workers * stride ||
                (base - arena) % stride || retired->top <= bottom ||
                retired->top - bottom > max_stack || (retired->top - bottom) % guard_size ||
                (!original && !newer))
                throw std::runtime_error("invalid_retired_worker");
            if ((r.rdi < retired->top && r.rdi + 7 >= bottom) ||
                (r.rdi < old + page && r.rdi + 7 >= old - pages)) return 14;
            engine.unmap_data(bottom, retired->top - bottom);
            engine.unmap_data(old - pages, pages + page);
        } else engine.map(base, guard_size, 0);
        engine.map(bottom, size, 6);
        tls.install(engine, fs);
        const auto handle = std::bit_cast<Word>(fs);
        engine.write(end - 8, std::bit_cast<Word>(return_trap));
        const cpu::Registers entry{.rip = r.rdx, .rsp = end - 8, .fs = fs, .rdi = r.rcx};
        const auto thread = retired ? retired->thread : engine.create(entry);
        if (retired) engine.reset_thread(thread, entry);
        if (memory.write(r.rdi, handle) != cpu::CopyResult::ok)
            throw std::runtime_error("worker_handle_publication_failed");
        ++created;
        if (selected) *selected = mask;
        out = {thread, fs, bottom, end, a.detach != 0, a.inherit ? 0 : int32_t(a.policy), a.priority};
        return 0;
    }
};
}
