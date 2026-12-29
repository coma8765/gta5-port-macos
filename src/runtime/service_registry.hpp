#pragma once
#include "runtime/audio_provider.hpp"
#include "services/allocation.hpp"
#include "services/thread_identity.hpp"
#include "runtime/kernel_wait.hpp"
#include "services/compare.hpp"
#include "services/guest_files.hpp"
#include "services/counter.hpp"
#include "services/format.hpp"
#include "services/progression.hpp"
#include "services/random.hpp"
#include "services/strings.hpp"
#include "services/system_status.hpp"
#include <algorithm>
#include <map>
#include <variant>

namespace ps5::runtime {
// Borrow the session's providers, including their checkpointed state.
// The loader and caller qualify the catalog and live slot respectively.
class ServiceRegistry {
    services::Random& random;
    services::Counter& counter;
    services::SystemStatus& system;
    services::GameIntent& intent;
    services::Heap& heap;

    services::GuestFiles* files;
    std::map<uint64_t, std::string_view> file_handlers;
    // A wait is an ordering boundary even when it completes immediately.
    std::map<uint64_t, KernelWait> wait_handlers;

    enum class Op { allocation, thread_id, seed, next, copy, compare, wide_copy, wide_format, ticks,
                    frequency, hide, status, initialize, size };
    struct Entry { std::string_view module, nid; Op op; };
    static constexpr Entry entries[]{
        {"libc.prx", services::thread_id_nid, Op::thread_id},
        {"libc.prx", services::srand_nid, Op::seed},
        {"libc.prx", services::rand_nid, Op::next},
        {"libc.prx", services::strlcpy_nid, Op::copy},
        {"libc.prx", services::strcmp_nid, Op::compare},
        {"libc.prx", services::wcscpy_nid, Op::wide_copy},
        {"libc.prx", services::swprintf_nid, Op::wide_format},
        {"libkernel.prx", services::counter_nid, Op::ticks},
        {"libkernel.prx", services::counter_frequency_nid, Op::frequency},
        {"libSceSystemService.prx", services::hide_splash_nid, Op::hide},
        {"libSceSystemService.prx", services::system_status_nid, Op::status},
        {"libSceNpGameIntent.prx", services::game_intent_nid, Op::initialize},
    };
    struct Handler { Op op; size_t index{}; };
    std::map<uint64_t, Handler> handlers;
    // Stateful audio calls must never participate in independent call reordering.
    std::map<uint64_t, const AudioCall*> audio_calls;
    std::variant<std::monostate, services::Allocation, services::Random, services::Counter,
                 services::SystemStatus, services::GameIntent> pending;
public:
    ServiceRegistry(services::Random& r, services::Counter& c, services::SystemStatus& s,
                    services::GameIntent& i, services::Heap& h,
                    const std::map<uint64_t, const loader::Binding*>& targets,
                    services::GuestFiles* content = nullptr)
        : random(r), counter(c), system(s), intent(i), heap(h), files(content) {
        for (const auto& [pc, binding] : targets) {
            if (!binding) continue;
            if (binding->required.module == "libSceNgs2.prx") {
                if (auto call = AudioCall::resolve(*binding, pc)) audio_calls.emplace(pc, call);
                continue;
            }
            if (pc && pc != UINT64_MAX && binding->required.module) {
                const auto nid = std::string_view(binding->symbol).substr(0, 11);
                const auto& module = *binding->required.module;
                if (module == "libkernel.prx") {
                    if (auto op = kernel_wait_operation(nid); op &&
                        services::resolved_function_binding(*binding, pc, module, nid))
                        wait_handlers.emplace(pc, *op);
                }
                if (files && services::file_import(module, nid) && services::resolved_function_binding(*binding, pc, module, nid))
                    file_handlers.emplace(pc, nid);
            }
            if (auto handler = resolve(*binding, pc)) handlers.emplace(pc, *handler);
        }
    }

    // Use the same session providers for the lifetime of a loaded guest PRX.
    ServiceRegistry for_targets(const std::map<uint64_t, const loader::Binding*>& targets) const {
        return {random, counter, system, intent, heap, targets, files};
    }

    static std::optional<Handler> resolve(const loader::Binding& b, uint64_t pc) {
        if (!pc || pc == UINT64_MAX || !b.required.module) return {};
        if (auto query = services::agc_size_query(b, pc)) return Handler{Op::size, *query};
        for (size_t i = 0; i < services::allocation_nids.size(); ++i) {
            const auto nid = services::allocation_nids[i];
            if (b.symbol.starts_with(nid) && services::resolved_function_binding(b, pc, "libc.prx", nid))
                return Handler{Op::allocation, i};
        }
        for (const auto& entry : entries)
            if (b.symbol.starts_with(entry.nid) &&
                services::resolved_function_binding(b, pc, entry.module, entry.nid))
                return Handler{entry.op};
        return {};
    }

    const AudioCall* audio(uint64_t pc) const {
        const auto it = audio_calls.find(pc);
        return it == audio_calls.end() ? nullptr : it->second;
    }

    // File operations are ordered, including across aliases and streams.
    // Run at the checked I/O boundary only. Like guest memory writes, I/O
    // is immediate and a rejected return terminates the session.
    bool has_file(uint64_t pc) const { return file_handlers.contains(pc); }
    uint64_t invoke_file(uint64_t pc, cpu::GuestMemory& memory, const cpu::Registers& r,
                         std::string_view temporary = {}) {
        const auto it = file_handlers.find(pc);
        if (it == file_handlers.end()) throw std::runtime_error("unknown_service_handler");
        return files->dispatch(it->second, memory, r, temporary);
    }

    std::optional<KernelWait> wait(uint64_t pc) const {
        const auto it = wait_handlers.find(pc);
        if (it == wait_handlers.end()) return {};
        return it->second;
    }

    bool contains(uint64_t pc) const { return handlers.contains(pc); }

    // Allocation lifetimes and thread switches are ordering barriers.
    bool independent(uint64_t pc) const {
        auto it = handlers.find(pc);
        return it != handlers.end() && it->second.op != Op::allocation && it->second.op != Op::thread_id;
    }

    // Preserve the boundary of each group of independent imports and the
    // order of repeated calls to one import. The caller still verifies the
    // selected site's live frame, slot, arguments and return.
    bool select(auto first, auto end, uint64_t pc) const {
        for (auto it = first; it != end && independent(it->trap_pc); ++it) {
            if (it->trap_pc != pc) continue;
            std::rotate(first, it, it + 1);
            return true;
        }
        return false;
    }

    // Only publish mutable provider state after the caller verifies the
    // return. A rejected return or exception leaves the provider untouched.
    void commit() {
        if (auto* value = std::get_if<services::Allocation>(&pending)) value->commit(heap);
        else if (auto* value = std::get_if<services::Random>(&pending)) random = *value;
        else if (auto* value = std::get_if<services::Counter>(&pending)) counter = *value;
        else if (auto* value = std::get_if<services::SystemStatus>(&pending)) system = *value;
        else if (auto* value = std::get_if<services::GameIntent>(&pending)) intent = *value;
        else return;
        pending.emplace<std::monostate>();
    }

    uint64_t invoke(uint64_t pc, cpu::GuestMemory& memory, const cpu::Registers& r) {
        pending.emplace<std::monostate>();
        const auto found = handlers.find(pc);
        if (found == handlers.end()) throw std::runtime_error("unknown_service_handler");
        const auto handler = found->second;
        switch (handler.op) {
        case Op::thread_id: return services::current_thread_id(memory, r.fs);
        case Op::allocation: {
            services::Allocation change;
            const auto result = change.prepare(services::allocation_nids.at(handler.index), heap, memory, r);
            pending = change;
            return result;
        }
        case Op::seed:
            pending.emplace<services::Random>(random).seed(uint32_t(r.rdi));
            return r.rax;
        case Op::next: return pending.emplace<services::Random>(random).next();
        case Op::copy: return services::guest_strlcpy(memory, r.rdi, r.rsi, r.rdx);
        case Op::compare: return services::guest_strcmp(memory, r.rdi, r.rsi);
        case Op::wide_copy: return services::fallback_libc(services::wcscpy_nid, memory, r);
        case Op::wide_format: return services::guest_swprintf(memory, r);
        case Op::ticks: return pending.emplace<services::Counter>(counter).read();
        case Op::frequency: return counter.frequency();
        case Op::hide: return pending.emplace<services::SystemStatus>(system).hide_splash();
        case Op::status: return system.get(memory, r.rdi);
        case Op::initialize: return pending.emplace<services::GameIntent>(intent).initialize(memory, r.rdi);
        case Op::size: return services::agc_size(handler.index, r);
        }
        throw std::runtime_error("unknown_service_handler");
    }
};
}
