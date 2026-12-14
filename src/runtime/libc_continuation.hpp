#pragma once
#include "runtime/native_startup.hpp"
#include "services/heap.hpp"
#include "services/memory.hpp"

namespace ps5::runtime {
// Select an existing handler while stopped at a live guest trap. The caller
// still verifies the direct PLT or pinned allocator load chain, slot, stub and RET.
inline std::optional<PlatformCall> next_libc_call(const LibcContinuation& ranges,
                                                const services::Heap& heap,
                                                const loader::Binding& binding,
                                                const cpu::Exit& exit, uint64_t ret) {
    const auto& r = exit.state;
    const auto pc = exit.trap_pc;
    if (exit.reason != cpu::Reason::service || !pc || r.rip != pc + 1 ||
        r.rsp < ranges.stack_begin || r.rsp >= ranges.stack_end || (r.rsp & 15) != 8)
        return std::nullopt;
    if (const auto& site = ranges.allocator; site && site->return_pc == ret) {
        if (site->service != Service::callback_allocate || site->trap_pc != pc ||
            !services::malloc_binding(binding, pc) || r.rax != pc || r.rsp != site->rsp ||
            r.rdi != site->length || !r.rdi || r.rdi > services::Heap::capacity)
            return std::nullopt;
        return site;
    }
    if (services::malloc_binding(binding, pc) && r.rdi && r.rdi <= services::Heap::capacity)
        return PlatformCall{Service::allocate, pc, ret, r.rsp, 0, 0, r.rdi};
    // The decoder requests fresh storage. No non-null resize is qualified here.
    if (services::realloc_binding(binding, pc) && !r.rdi && r.rsi && r.rsi <= services::Heap::capacity)
        return PlatformCall{Service::reallocate, pc, ret, r.rsp, 0, 0, r.rsi};
    // Heap::free checks the exact allocation base before releasing it.
    if (services::free_binding(binding, pc) &&
        (!r.rdi || (r.rdi >= ranges.temporary_begin && heap.contains(r.rdi, 1))))
        return PlatformCall{Service::deallocate, pc, ret, r.rsp, r.rdi};
    if (!r.rdx || r.rdx > 1024 * 1024) return std::nullopt;
    auto allowed = [&](uint64_t address) {
        auto within = [&](uint64_t begin, uint64_t end) {
            return address >= begin && address < end && r.rdx <= end - address;
        };
        return within(ranges.image_begin, ranges.image_end) ||
               within(r.rsp + 8, ranges.stack_end) ||
               (address >= ranges.temporary_begin && heap.contains(address, r.rdx));
    };
    if (!allowed(r.rdi)) return std::nullopt;
    if (services::memcpy_binding(binding, pc) && allowed(r.rsi))
        return PlatformCall{Service::copy, pc, ret, r.rsp, r.rdi, r.rsi, r.rdx};
    if (services::libc_function_binding(binding, pc, "8zTFvBIAIN8") && (!r.rsi || r.rsi == 255))
        return PlatformCall{Service::fill, pc, ret, r.rsp, r.rdi, r.rsi, r.rdx};
    return std::nullopt;
}
}
