#pragma once
#include "scoped_callback.hpp"
#include "scoped_workers.hpp"
#include "runtime/session.hpp"
#include "services/fallback_kernel.hpp"
#include <map>
#include <set>

namespace ps5::runtime::live_profile {
// ABI-specific worker metadata. Session owns dispatch and all pending calls.
class ScopedSchedule {
    struct Context {
        ScopedWorkers::Worker worker;
        ScopedCallbacks bridge;
        ScopedThreadExit exits;
        std::optional<uint64_t> result;
        std::optional<uint64_t> joining_fs;
        bool joined{};
        uint64_t error_slot{};
    };
    Session& session;
    services::FallbackKernel& kernel;
    std::map<unsigned, Context> contexts;
public:
    ScopedSchedule(Session& s, services::FallbackKernel& k, ScopedWorkers::Worker main,
                   const ScopedCallbacks& initial, uint64_t error_slot) : session(s), kernel(k) {
        auto& c = contexts[main.thread];
        c.worker = main;
        c.bridge.inherit_slots(initial);
        c.error_slot = error_slot;
    }
    bool callback_active() const {
        for (const auto& [id, c] : contexts)
            if (c.bridge.active() || c.exits.active()) return true;
        return false;
    }
    void observe(WorkerEvidence& evidence, bool restored) {
        for (const auto& [id, c] : contexts)
            if (!c.result) evidence.start(id, restored, !session.runnable_thread(id));
        session.worker_evidence = &evidence;
    }
    template<class A> void checkpoint(A& ar) {
        session.checkpoint_dispatch(ar);
        const auto main = contexts.begin()->first;
        const auto main_fs = contexts.begin()->second.worker.fs;
        size_t count = contexts.size();
        ar(count);
        if (!count || count > ScopedWorkers::max_workers + 1)
            throw std::runtime_error("checkpoint_context_count");

        // Contexts own non-copyable callback bridges. Rebind each one to
        // fresh guest memory before restoring its active callback frames.
        std::set<unsigned> active;
        auto context = [&](Context& c) {
            ar(c.worker, c.bridge, c.exits, c.result, c.joining_fs, c.joined, c.error_slot);
            c.bridge.validate_owner(c.worker.fs);
            if (!c.result) active.insert(c.worker.thread);
        };
        if (ar.loading()) {
            ScopedCallbacks initial;
            initial.inherit_slots(contexts.at(main).bridge);
            contexts.clear();
            for (size_t i = 0; i < count; ++i) {
                unsigned id{};
                ar(id);
                auto [it, added] = contexts.try_emplace(id);
                it->second.bridge.inherit_slots(initial);
                context(it->second);
                if (!added || it->second.worker.thread != id)
                    throw std::runtime_error("checkpoint_thread_id");
            }
            if (!contexts.contains(main) || contexts.at(main).worker.fs != main_fs)
                throw std::runtime_error("checkpoint_main_thread");
        } else {
            for (auto& [id, c] : contexts) {
                auto thread = id;
                ar(thread);
                context(c);
            }
        }

        session.waits.checkpoint(ar, active, [&](unsigned id) { return contexts.at(id).worker.fs; });
    }

    void validate_cpu_slots(std::span<const uint64_t> fs) const {
        if (fs.size() != contexts.size()) throw std::runtime_error("checkpoint_cpu_slots");
        for (const auto& [id, c] : contexts)
            if (id >= fs.size() || fs[id] != c.worker.fs)
                throw std::runtime_error("checkpoint_cpu_thread");
    }

    // The live launcher creates the main thread first and one CPU slot per
    // guarded stack. Recheck this relationship before relying on checkpoint
    // metadata to unmap any retired stack or TLS.
    void validate_slots(const ScopedWorkers& workers, unsigned main, uint64_t errno_base,
                        uint64_t started, uint64_t exited) const {
        auto require = [](bool ok) {
            if (!ok) throw std::runtime_error("checkpoint_worker_identity");
        };
        require(started == workers.created && exited <= started &&
                contexts.size() == 1 + std::min(workers.created, ScopedWorkers::max_workers));
        std::set<uint64_t> identities;
        uint64_t alive{};
        for (const auto& [id, c] : contexts) {
            c.exits.validate(workers.images.front());
            require(!c.result || !c.exits.size());
            const auto& w = c.worker;
            require(id >= main && id - main < contexts.size() &&
                    c.error_slot == errno_base + 4 * (id - main) && identities.insert(w.fs).second);
            if (id == main) {
                require(!c.result && !c.joined && !c.joining_fs);
                continue;
            }
            const auto base = workers.arena + (id - main - 1) * workers.stride;
            const bool original = w.fs == base + workers.stride - 2 * page;
            const auto first = workers.next_fs(workers.max_workers);
            const bool recycled = workers.created > workers.max_workers && w.fs >= first &&
                                  w.fs < workers.next_fs(workers.created) &&
                                  (w.fs - first) % workers.tls_stride == 0;
            require((original || recycled) && w.bottom == base + workers.guard_size &&
                    w.top > w.bottom && w.top - w.bottom <= workers.max_stack &&
                    w.top % workers.guard_size == 0);
            require(!c.joined || (c.result && !w.detached && !c.joining_fs));
            require(!c.result || !c.bridge.active());
            alive += !c.result;
        }
        require(alive == started - exited);
        if (workers.created > workers.max_workers)
            require(identities.contains(workers.next_fs(workers.created - 1)));
    }

    void start(ScopedWorkers::Worker worker, const ScopedCallbacks& initial, uint64_t base, uint64_t selected = 0) {
        kernel.register_thread(worker.fs, worker.policy, worker.priority, selected);
        auto [it, inserted] = contexts.try_emplace(worker.thread);
        if (!inserted) throw std::runtime_error("duplicate_scoped_worker");
        auto& c = it->second;
        c.worker = worker;
        c.bridge.inherit_slots(initial);
        c.error_slot = base + (contexts.size() - 1) * 4;
        session.enqueue(worker.thread);
        if (session.worker_evidence) session.worker_evidence->start(worker.thread);
    }
    // Retirement removes the thread from the runnable queue. Only detached
    // exits and consumed joins are eligible. A pending join owns its result
    // through wakeup, so even an exited joinable worker cannot be stolen.
    uint32_t create(ScopedWorkers& workers, const services::ScopedThreadAttrs& attrs,
                    const cpu::Registers& regs, bool named,
                    const ScopedCallbacks& initial, uint64_t errno_base, unsigned* created_slot = nullptr) {
        auto candidate = contexts.end();
        if (workers.created >= ScopedWorkers::max_workers) {
            candidate = std::find_if(contexts.begin(), contexts.end(), [](const auto& item) {
                const auto& c = item.second;
                return c.result && (c.joined || c.worker.detached) && !c.joining_fs && !c.bridge.active();
            });
        }
        ScopedWorkers::Worker child{};
        uint64_t selected{};
        auto error = workers.create_impl(attrs, regs, named, child, &selected,
                                          candidate == contexts.end() ? nullptr : &candidate->second.worker);
        if (error) return error;
        if (candidate == contexts.end()) {
            start(child, initial, errno_base, selected);
        } else {
            const auto slot = candidate->second.error_slot;
            contexts.erase(candidate);
            if (workers.engine.memory().write(slot, std::array<uint8_t, 4>{}) != cpu::CopyResult::ok)
                throw std::runtime_error("worker_errno_reset_failed");
            start(child, initial, errno_base, selected);
            contexts.at(child.thread).error_slot = slot;
        }
        if (created_slot) *created_slot = child.thread;
        return 0;
    }
    auto& select(const Event& event) {
        auto& c = contexts.at(event.thread);
        if (event.exit.state.fs != c.worker.fs) throw std::runtime_error("invalid_scoped_fs");
        kernel.select_thread(c.worker.fs);
        return c;
    }
    const ScopedWorkers::Worker* live_worker(uint64_t fs) const {
        for (const auto& [id, context] : contexts)
            if (!context.result && context.worker.fs == fs) return &context.worker;
        return nullptr;
    }
    const ScopedWorkers::Worker* live_stack(uint64_t address) const {
        for (const auto& [id, c] : contexts)
            if (!c.result && address >= c.worker.bottom && address < c.worker.top) return &c.worker;
        return nullptr;
    }
    void finish(unsigned thread, uint64_t value) {
        auto& c = contexts.at(thread);
        if (c.exits.active() || c.exits.size()) throw std::runtime_error("worker_destructors_pending");
        if (c.bridge.active()) throw std::runtime_error("worker_callback_active");
        kernel.retire_thread(c.worker.fs);
        session.retire(thread);
        c.result = value;
        if (session.worker_evidence) session.worker_evidence->retire(thread);
        if (c.joining_fs)
            session.waits.notify_sleepers([&](uint64_t fs) { return fs == *c.joining_fs; });
        session.waits.wake();
    }
    // A completed joinable worker retains its stack until joined or
    // detached. An in-flight join already owns that worker's result.
    uint32_t detach(uint64_t fs) {
        if (!fs) return 22;
        for (auto& [id, c] : contexts) {
            if (c.worker.fs != fs) continue;
            if (c.joined) return 3;
            if (c.worker.detached || c.joining_fs) return 22;
            c.worker.detached = true;
            return 0;
        }
        return 3;
    }
    uint32_t join(cpu::GuestMemory& memory, uint64_t self, uint64_t fs, uint64_t output) {
        // AnyPS5 7251c7a8 Pthread/src/Thread.cpp:1558-1622. A parked
        // joiner retains its claim through wakeup and result publication.
        if (!fs) return 22;
        if (fs == self) return 11;
        for (auto& [id, c] : contexts) {
            if (c.worker.fs != fs) continue;
            if (c.worker.detached) return 22;
            if (c.joined) return 3;
            if (c.joining_fs && *c.joining_fs != self) return 45;
            if (!c.result) {
                c.joining_fs = self;
                throw std::runtime_error("scoped_join_wait");
            }
            // The thread has already been joined even when copyout fails.
            c.joining_fs.reset();
            c.joined = true;
            if (output && memory.write(output, std::bit_cast<std::array<uint8_t, 8>>(*c.result)) !=
                          cpu::CopyResult::ok) return 14;
            return 0;
        }
        return 3;
    }
};
}
