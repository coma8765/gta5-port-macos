#pragma once
#include "runtime/native_startup.hpp"
#include "services/heap.hpp"
#include "services/compare.hpp"
#include "services/scalar_math.hpp"
#include "services/thread_pad.hpp"
#include "services/memory.hpp"
#include <algorithm>
#include <bit>
#include <set>

namespace ps5::runtime {
inline bool continuation_stack_contains(const LibcContinuation& range, uint64_t start, uint64_t bytes) {
    return start >= range.stack_begin && start < range.stack_end && bytes <= range.stack_end - start;
}

inline bool dynamic_scalar_frame(const LibcContinuation& ranges, uint64_t rsp, uint64_t ret) {
    return rsp >= ranges.stack_begin && rsp < ranges.stack_end && (rsp & 15) == 8 &&
           ret >= ranges.image_begin && ret < ranges.image_end &&
           (!ranges.buffer_copy || ret != ranges.buffer_copy->return_pc) &&
           (!ranges.allocator || ret != ranges.allocator->return_pc);
}

inline bool dynamic_scalar_frame(const LibcContinuation& ranges, const cpu::Exit& exit, uint64_t ret) {
    return exit.reason == cpu::Reason::service && exit.trap_pc && exit.state.rip == exit.trap_pc + 1 &&
           dynamic_scalar_frame(ranges, exit.state.rsp, ret);
}

// The interval from submit return to suspension and the ordered frame
// prelude belong to the graphics protocol. A CPU-only session has neither.
struct LiveHeapPhase {
    bool graphics, recording;
    unsigned returned, suspended;
    size_t parked, joined;

    bool available() const {
        return (!graphics || recording) && returned == suspended && parked == joined;
    }
};

inline std::optional<PlatformCall> scalar_heap_call(const LiveHeapPhase& phase, const LibcContinuation& ranges,
        const services::Heap& heap, const std::set<uint64_t>& objects, const loader::Binding& binding,
        const cpu::Exit& exit, uint64_t ret) {
    const auto& r = exit.state;
    const auto pc = exit.trap_pc;
    if (!phase.available() || !dynamic_scalar_frame(ranges, exit, ret) ||
        !continuation_stack_contains(ranges, r.rsp, sizeof(ret)))
        return std::nullopt;
    // The throwing allocator handles zero and exhaustion before returning to the guest.
    if (services::operator_new_binding(binding, pc))
        return PlatformCall{Service::operator_new, pc, ret, r.rsp, 0, 0, r.rdi};
    if (services::operator_delete_binding(binding, pc) &&
        (!r.rdi || (objects.contains(r.rdi) && heap.owns(r.rdi))))
        return PlatformCall{Service::operator_delete, pc, ret, r.rsp, r.rdi};
    return std::nullopt;
}

// The saved caller frame owns the formatter and stat buffers even when the
// same guest code is reached deeper in the stack.
inline std::optional<std::array<PlatformCall, 2>> rebase_save_lookup(
        std::array<PlatformCall, 2> calls, uint64_t template_mount, uint64_t mount,
        uint64_t caller_frame, const LibcContinuation& stack) {
    const auto caller_offset = calls[1].rsp + 0xe8 - template_mount;
    if (!continuation_stack_contains(stack, mount, caller_offset + 16) || caller_frame != mount + caller_offset)
        return std::nullopt;
    for (auto& call : calls) {
        call.rsp = mount + (call.rsp - template_mount);
        call.output = mount + (call.output - template_mount);
    }
    calls[1].source = calls[0].output;
    return calls;
}

inline constexpr std::array math_bindings{
    std::pair{services::MathOp::log, services::log_binding},
    std::pair{services::MathOp::exp, services::exp_binding},
    std::pair{services::MathOp::pow, services::pow_binding},
    std::pair{services::MathOp::cos, services::cos_binding},
    std::pair{services::MathOp::sin, services::sin_binding}
};

struct ScalarImport {
    Service service;
    uint64_t operation{};
};

// Keep cached live dispatch and per-call continuation on the same ABI table.
// Each caller must still establish the active frame, slot, call and return.
inline std::optional<ScalarImport> scalar_import(const loader::Binding& binding, uint64_t pc) {
    for (const auto& [op, matches] : math_bindings)
        if (matches(binding, pc)) return ScalarImport{Service::scalar_math, uint64_t(op)};
    for (size_t i = 0; i < services::float_math_imports.size(); ++i)
        if (services::float_math_imports[i].matches(binding, pc))
            return ScalarImport{Service::float_math, i};
    if (services::ldexp_binding(binding, pc)) return ScalarImport{Service::ldexp};
    if (services::powf_binding(binding, pc)) return ScalarImport{Service::powf};
    if (services::sinf_binding(binding, pc)) return ScalarImport{Service::sinf};
    if (services::cosf_binding(binding, pc)) return ScalarImport{Service::cosf};
    if (services::fmodf_binding(binding, pc)) return ScalarImport{Service::fmodf};
    if (services::remainderf_binding(binding, pc)) return ScalarImport{Service::remainderf};
    return std::nullopt;
}

// The profiled update copies cross between a live persistent allocation
// and a by-value stack record. Neither endpoint may come from temporary storage.
inline bool matches_update_copy(const PlatformCall& site, const cpu::Registers& r,
                                const LibcContinuation& ranges, const services::Heap& heap) {
    if (r.rsp != site.rsp || r.rdi != site.output || r.rsi != site.source || r.rdx != site.length ||
        r.rsp < ranges.stack_begin || r.rsp >= ranges.stack_end) return false;
    auto stack = [&](uint64_t addr) {
        return addr >= r.rsp && addr - r.rsp >= 8 && addr < ranges.stack_end && r.rdx <= ranges.stack_end - addr;
    };
    auto persistent = [&](uint64_t addr) {
        return addr < ranges.temporary_begin && r.rdx <= ranges.temporary_begin - addr && heap.contains(addr, r.rdx);
    };
    return (stack(r.rdi) && persistent(r.rsi)) || (persistent(r.rdi) && stack(r.rsi));
}

// Select an existing handler while stopped at a live guest trap. The caller
// still verifies the direct PLT or pinned allocator load chain, slot, stub and RET.
inline std::optional<PlatformCall> next_libc_call(const LibcContinuation& ranges,
                                                const services::Heap& heap,
                                                const loader::Binding& binding,
                                                const cpu::Exit& exit, uint64_t ret,
                                                std::span<const PlatformCall> updates) {
    const auto& r = exit.state;
    const auto pc = exit.trap_pc;
    if (exit.reason != cpu::Reason::service || !pc || r.rip != pc + 1 ||
        r.rsp < ranges.stack_begin || r.rsp >= ranges.stack_end || (r.rsp & 15) != 8)
        return std::nullopt;
    // Only MappedBuffers can authorize the buffer update, including while
    // the guest makes ordinary libc calls between driver queries.
    if (ranges.buffer_copy && ret == ranges.buffer_copy->return_pc) return std::nullopt;
    // The same decoder runs directly and under a nested caller. Only
    // permit the profiled stack depth and keep its table frame-relative.
    const auto depth = ranges.nested_decoder_depth;
    auto nested = [&](const PlatformCall& site) {
        return depth && site.rsp >= depth && site.rsp - depth == r.rsp;
    };
    if (const auto& site = ranges.allocator; site && site->return_pc == ret) {
        if (site->service != Service::callback_allocate || site->trap_pc != pc ||
            !services::malloc_binding(binding, pc) || r.rax != pc || r.rsp != site->rsp ||
            !r.rdi || r.rdi > site->length || r.rdi > services::Heap::capacity)
            return std::nullopt;
        // Only this wrapper has a variable request. Before allocation the
        // session checks RDI against the saved size at RBP-8 and the load chain.
        auto call = *site;
        call.length = r.rdi;
        return call;
    }
    if (services::thread_id_binding(binding, pc) && ret >= ranges.image_begin && ret < ranges.image_end)
        return PlatformCall{Service::thread_id, pc, ret, r.rsp, 0};
    // Pure scalar operation. The dispatcher verifies the direct call,
    // PLT binding, active frame and guest RET at every caller.
    if (ret >= ranges.image_begin && ret < ranges.image_end)
        if (const auto scalar = scalar_import(binding, pc))
            return PlatformCall{scalar->service, pc, ret, r.rsp, scalar->operation};
    if (services::malloc_binding(binding, pc) && r.rdi && r.rdi <= services::Heap::capacity)
        return PlatformCall{Service::allocate, pc, ret, r.rsp, 0, 0, r.rdi};
    if (services::realloc_binding(binding, pc) && r.rsi && r.rsi <= services::Heap::capacity) {
        if (r.rdi) {
            const auto& site = ranges.resize;
            // The decoder doubles its 8 KiB buffer. The site pins the
            // minimum growth request and the heap tracks unpadded lengths.
            if (!site || site->service != Service::reallocate || site->trap_pc != pc ||
                site->return_pc != ret || (site->rsp != r.rsp && !nested(*site)) ||
                r.rsi < site->length || !std::has_single_bit(r.rsi) ||
                r.rdi < ranges.temporary_begin || !heap.owns(r.rdi, r.rsi / 2)) return std::nullopt;
        }
        return PlatformCall{Service::reallocate, pc, ret, r.rsp, r.rdi, 0, r.rsi};
    }
    if (services::free_binding(binding, pc) &&
        (!r.rdi || (r.rdi >= ranges.temporary_begin && heap.owns(r.rdi))))
        return PlatformCall{Service::deallocate, pc, ret, r.rsp, r.rdi};
    if (services::strcmp_binding(binding, pc)) {
        const auto& site = ranges.section_name;
        if (!site || site->service != Service::compare || pc != site->trap_pc ||
            ret != site->return_pc || r.rsp != site->rsp ||
            r.rdi < ranges.image_begin || r.rdi >= ranges.image_end ||
            (r.rsi != site->output && r.rsi != site->source)) return {};
        return PlatformCall{Service::compare, pc, ret, r.rsp, r.rdi, r.rsi};
    }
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
    if (services::memcmp_binding(binding, pc) && r.rdx == 6 && allowed(r.rsi))
        return PlatformCall{Service::memcmp, pc, ret, r.rsp, r.rdi, r.rsi, r.rdx};
    if (services::memcpy_binding(binding, pc) && allowed(r.rsi)) {
        // The update dispatcher tries all scratch frames sharing this return PC.
        // A missed frame must never be retried as an ordinary stack copy.
        if (std::ranges::any_of(updates, [&](const auto& site) {
                return site.service == Service::scratch_copy && site.return_pc == ret;
            })) return std::nullopt;
        return PlatformCall{Service::copy, pc, ret, r.rsp, r.rdi, r.rsi, r.rdx};
    }
    if (!services::libc_function_binding(binding, pc, "8zTFvBIAIN8")) return std::nullopt;
    if (auto run = ranges.stack_fill_run; run && run->return_pc == ret) {
        if (nested(*run)) {
            if (run->output < depth) return std::nullopt;
            run->rsp -= depth;
            run->output -= depth;
        }
        // Do not fall back to an ordinary memset for a rejected table run.
        if (run->service != Service::fill_run || run->trap_pc != pc || run->rsp != r.rsp ||
            run->output < r.rsp + 8 || run->output >= ranges.stack_end ||
            run->length > ranges.stack_end - run->output || r.rsi > run->source ||
            !r.rdx || r.rdx > run->options || r.rdx > run->length ||
            r.rdi < run->output || r.rdi - run->output > run->length - r.rdx)
            return std::nullopt;
        return run;
    }
    if (!r.rsi || r.rsi == 255)
        return PlatformCall{Service::fill, pc, ret, r.rsp, r.rdi, r.rsi, r.rdx};
    return std::nullopt;
}

// The launch cursor advances only after a checked guest RET. The first
// counter read must have returned even if more ordered calls follow it.
inline bool matches_frame_call(const PlatformCall& site, uint64_t ret, uint64_t rsp,
                               auto begin, auto lookup) {
    return ret == site.return_pc && rsp == site.rsp &&
           std::ranges::find(begin, lookup, Service::counter_read, &PlatformCall::service) != lookup;
}

// Called after a checked RET outside the upload and sampler sequences.
// Fixed calls have no continuation. A fill run counts each serviced fill.
inline void finish_continuation(const std::optional<PlatformCall>& next, bool launch_step, auto& lookup,
                                unsigned& platform_calls, unsigned& libc_calls) {
    if (!next) return;
    if (launch_step) {
        ++lookup;
        ++platform_calls;
    } else if (next->service == Service::counter_read || next->service == Service::pad_read ||
               next->service == Service::pad_info || next->service == Service::dialog_update ||
               next->service == Service::sampler_pitch || next->service == Service::voice_control ||
               next->service == Service::sampler_gain || next->service == Service::mixer_gain ||
               next->service == Service::register_owner || next->service == Service::embedded_shader ||
               next->service == Service::cx_add || next->service == Service::sh_add || next->service == Service::uc_add ||
               next->service == Service::pixel_direct || next->service == Service::payload ||
               next->service == Service::prim || next->service == Service::interpolant || next->service == Service::sh_upload ||
               next->service == Service::compute_list || next->service == Service::compute_dispatch ||
               next->service == Service::acquire || next->service == Service::scratch_patch ||
               next->service == Service::event_write || next->service == Service::scratch ||
               next->service == Service::port_info || next->service == Service::pad_vibration) {
        ++platform_calls;
    } else if (next->service != Service::fill_run) ++libc_calls;
}
}
