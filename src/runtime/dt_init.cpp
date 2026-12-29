#include "runtime/service_index.hpp"
#ifdef PS5_ARM_NATIVE_SERVICES
#include "runtime/native_scalar_calls.hpp"
#include "cpu/native_session.hpp"
#endif
#ifdef PS5_ARM_OUTER_CLOCK
#include "runtime/outer_clock.hpp"
#endif
#ifdef PS5_ARM_SERVICE_PROBE
#include "runtime/arm_service_probe.hpp"
#include "runtime/arm_service_shadow.hpp"
#endif
#include "runtime/session.hpp"
#include "services/static_guard.hpp"
#include "runtime/service_registry.hpp"
#include "runtime/kernel_wait.hpp"
#include "runtime/agc_flip.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_compute.hpp"
#include "runtime/agc_compute_guard.hpp"
#include "runtime/agc_viewport.hpp"
#include "runtime/agc_vertex_copy.hpp"
#include "runtime/agc_pair.hpp"
#include "runtime/agc_uc_contract.hpp"
#include "runtime/agc_topology.hpp"
#include "runtime/agc_rebind.hpp"
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_static_sample_copy.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_scratch.hpp"
#include "runtime/agc_wait_safe.hpp"
#include "runtime/agc_submit.hpp"
#include "runtime/auxiliary_submit.hpp"
#include "runtime/agc_patch.hpp"
#include "runtime/agc_builder.hpp"
#include "runtime/agc_relocate.hpp"
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_prim.hpp"
#include "runtime/agc_pixel.hpp"
#include "runtime/agc_prim_tail.hpp"
#include "runtime/direct_service_calls.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_register_range.hpp"
#include "runtime/agc_update_guards.hpp"
#include "runtime/agc_payload.hpp"
#include "runtime/agc_interpolant.hpp"
#include "runtime/dynamic_import.hpp"
#include "runtime/service_profile.hpp"
#include "runtime/libc_continuation.hpp"
#include "runtime/texture_continuation.hpp"
#include "runtime/stream_copy.hpp"
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_surface_append.hpp"
#include "runtime/agc_post_pixel_sync.hpp"
#include "runtime/agc_post_surface_sampler.hpp"
#include "runtime/agc_post_sampler_copy.hpp"
#include "runtime/agc_post_sampler_uc_origin.hpp"
#include "runtime/agc_post_sampler_primitive.hpp"
#include "runtime/agc_post_sampler_writer.hpp"
#include "runtime/agc_post_sampler_tail.hpp"
#include "runtime/dt_init_checkpoint.hpp"
#include "runtime/agc_sampler_handoff.hpp"
#include "runtime/agc_stream_topology.hpp"
#include "runtime/agc_cycle_sync.hpp"
#include "runtime/shader_upload.hpp"
#include "services/strings.hpp"
#include "runtime/sample_decoder.hpp"
#include "runtime/decoded_upload.hpp"
#include "runtime/nested_gain.hpp"
#include "services/scalar_math.hpp"
#include "services/compare.hpp"
#include "services/format.hpp"
#include "runtime/additional_services.hpp"
#include "services/mount.hpp"
#include "services/save_stat.hpp"
#include "services/protection.hpp"
#include "services/defaults.hpp"
#include "services/registration.hpp"
#include "services/driver_state.hpp"
#include "services/label.hpp"
#include "services/video_attribute.hpp"
#include "services/memory.hpp"
#include "services/ngs2.hpp"
#include "runtime/generated_startup.hpp"

#include <algorithm>
#include <set>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <unordered_map>

namespace ps5::runtime {
namespace {
uint64_t stack_word(cpu::Engine& engine, uint64_t address) {
    return service_guard::stack_word(engine.memory(), address);
}

bool valid_arguments(cpu::Engine& engine, const PreparedStartup& startup, const cpu::Registers& regs) {
    const auto& expected = startup.argument_record;
    if (expected.size() < 3 || expected.size() > native_argument_limit + 2 || expected.front() != expected.size() - 2 ||
        expected.back() || regs.rdi != expected.front() || regs.rsi != startup.entry.rdi + 8 ||
        regs.rdx) return false;
    // Bound the read by the prepared record, never by mutable guest argc.
    std::array<uint8_t, (native_argument_limit + 2) * sizeof(uint64_t)> buffer{};
    auto record = std::span(buffer).first(expected.size() * sizeof(uint64_t));
    return engine.memory().read(startup.entry.rdi, record) == cpu::CopyResult::ok &&
           std::ranges::equal(std::as_bytes(record), std::as_bytes(std::span(expected)));
}

// The allocator wrapper calls through a registered function pointer.
// Check the immutable load chain and its live values, including the
// independently relocated GLOB_DAT slot. No other register call qualifies.
bool allocator_callback(cpu::Engine& engine, const PreparedStartup& startup,
                        const PlatformCall& site, const cpu::Registers& regs) {
    const auto& init = *startup.dt_init;
    const auto ret = site.return_pc;
    const auto eager = startup.function_slots.find(site.options);
    if (ret < init.text_begin || ret - init.text_begin < 20 || ret >= init.text_end ||
        eager == startup.function_slots.end() || eager->second != site.trap_pc ||
        regs.rax != site.trap_pc || regs.rsp > UINT64_MAX - 24 || regs.rbp != regs.rsp + 24 ||
        !site.source || !site.output || site.source > UINT64_MAX - 648) return false;
    std::array<uint8_t, 20> code{};
    engine.read(ret - code.size(), code);
    constexpr std::array<uint8_t, 3> load{0x48, 0x8b, 0x05};
    constexpr std::array<uint8_t, 13> tail{
        0x48, 0x8b, 0x80, 0x88, 0x02, 0, 0, // mov 648(%rax),%rax
        0x48, 0x8b, 0x7d, 0xf8,               // mov -8(%rbp),%rdi
        0xff, 0xd0};                         // call *%rax
    int32_t displacement{};
    std::memcpy(&displacement, code.data() + load.size(), sizeof(displacement));
    return std::ranges::equal(load, std::span(code).first(load.size())) &&
           std::ranges::equal(tail, std::span(code).last(tail.size())) &&
           ret - tail.size() + displacement == site.output &&
           stack_word(engine, site.output) == site.source &&
           stack_word(engine, site.source + 648) == site.trap_pc &&
           stack_word(engine, site.options) == site.trap_pc &&
           stack_word(engine, regs.rbp - 8) == regs.rdi;
}

int32_t displacement(const auto& bytes) {
    return std::bit_cast<int32_t>(std::array<uint8_t, 4>{
        bytes[bytes.size()-4], bytes[bytes.size()-3], bytes[bytes.size()-2], bytes.back()});
}

bool service_target(cpu::Engine& engine, const DtInit& init, uint64_t plt, uint64_t slot, uint64_t thunk,
                    bool shader_guard, const PlatformCall* queue) {
    std::array<uint8_t, 5> call{};
    if (queue && (queue->service == Service::sh_upload || queue->service == Service::compute_list ||
                  queue->service == Service::register_owner || queue->service == Service::set_flip || queue->service == Service::sh_direct ||
                  queue->service == Service::pixel_direct || queue->service == Service::event_write ||
                  queue->service == Service::acquire || queue->service == Service::scratch || queue->service == Service::scratch_patch ||
                  (queue->service >= Service::cx_indirect && queue->service <= Service::uc_add)))
        thunk = queue->options;
    if (queue && queue->service == Service::draw_auto) {
        // The wrapper tail-calls the PLT only for enabled draw modifiers.
        if (plt != queue->options || plt < init.text_begin || plt > init.text_end - 12) return false;
        std::array<uint8_t, 12> branch{};
        engine.read(plt, branch);
        constexpr std::array<uint8_t, 8> enabled{0xf7, 0xc2, 0, 0, 0, 0xe0, 0x0f, 0x85};
        if (!std::ranges::equal(enabled, std::span(branch).first<8>())) return false;
        plt += 12 + displacement(branch);
    } else if (queue && queue->service == Service::compute_dispatch) {
        // The guest wrapper dispatches only when the shader modifier enables it.
        if (plt != queue->options || plt < init.text_begin || plt > init.text_end - 10) return false;
        std::array<uint8_t, 10> branch{};
        engine.read(plt, branch);
        constexpr std::array<uint8_t, 6> enabled{0x41, 0xf6, 0xc0, 1, 0x0f, 0x85};
        if (!std::ranges::equal(enabled, std::span(branch).first<6>())) return false;
        plt += 10 + displacement(branch);
    } else if (queue && queue->service == Service::reset_queue) {
        // CALL -> set operation and jump -> load the session state and jump -> PLT.
        const auto load = queue->length;
        if (plt != queue->options || plt < init.text_begin || plt > init.text_end - 10 ||
            load < init.text_begin || load > init.text_end - 14) return false;
        std::array<uint8_t, 10> op{};
        engine.read(plt, op);
        constexpr std::array<uint8_t, 6> set_op{0xbe, 0xff, 3, 0, 0, 0xe9};
        if (!std::ranges::equal(set_op, std::span(op).first<6>()) ||
            plt + 10 + displacement(op) != load) return false;
        std::array<uint8_t, 14> state{};
        engine.read(load, state);
        int32_t rel{};
        std::memcpy(&rel, state.data() + 3, 4);
        if (state[0] != 0x48 || state[1] != 0x8d || state[2] != 5 ||
            load + 7 + rel != queue->source || state[7] != 0x8b || state[8] != 0x10 ||
            state[9] != 0xe9) return false;
        plt = load + 14 + displacement(state);
    } else if (queue && (queue->service == Service::prim || queue->service == Service::interpolant)) {
        // These checked shader wrappers use a conditional tail branch to the PLT.
        const bool prim = queue->service == Service::prim;
        if (prim && queue->length) {
            if (plt != queue->length || plt < init.text_begin || plt > init.text_end - 0x78 ||
                !valid_prim_tail(engine, plt, queue->options - 0x70, queue->options)) return false;
            plt = queue->options;
        }
        const auto branch = plt + (prim ? 30 : 39);
        if (plt != queue->options || plt < init.text_begin || branch < plt ||
            branch > init.text_end - (prim ? 7 : 22)) return false;
        std::array<uint8_t, 6> jump{};
        engine.read(branch, jump);
        if (jump[0] != 0x0f || jump[1] != 0x84) return false;
        plt = branch + 6 + displacement(jump);
        if (!prim) {
            engine.read(branch + 15, jump);
            if (jump[0] != 0x0f || jump[1] != 0x84 || branch + 21 + displacement(jump) != plt) return false;
        }
    } else if (queue && queue->service == Service::scratch_patch && queue->length == uint64_t(PatchOp::payload)) {
        if (plt != queue->options || plt < init.text_begin || plt > init.text_end - 7) return false;
        std::array<uint8_t, 7> type{};
        engine.read(plt, type);
        if (type[0] != 0x31 || type[1] != 0xd2 || type[2] != 0xe9) return false;
        plt += 7 + displacement(type);
    } else if (queue && queue->service == Service::payload) {
        if (plt != queue->options || plt < init.text_begin || plt > init.text_end - 10) return false;
        std::array<uint8_t, 10> type{};
        engine.read(plt, type);
        constexpr std::array<uint8_t, 6> set_type{0xba, 1, 0, 0, 0, 0xe9};
        if (!std::ranges::equal(set_type, std::span(type).first<6>())) return false;
        plt += 10 + displacement(type);
    } else if (shader_guard) {
        // This thunk rejects null arguments and misaligned code. Verify
        // each failure branch targets its own RET and the final JE leads
        // to the PLT for the requested provider.
        if (!thunk || plt != thunk || thunk < init.text_begin || thunk >= init.text_end ||
            init.text_end - thunk < 34) return false;
        std::array<uint8_t, 34> guard{};
        engine.read(thunk, guard);
        auto status = [&](size_t pos, uint32_t expected) {
            uint32_t immediate{};
            std::memcpy(&immediate, guard.data() + pos + 1, 4);
            return guard[pos] == 0xb8 && immediate == expected;
        };
        if (!status(0, 0x8a6c000a) || !status(20, 0x8a6c0002) || guard.back() != 0xc3) return false;
        size_t pos = 5;
        for (auto reg : {7, 6, 2}) {
            if (guard[pos] != 0x48 || guard[pos + 1] != 0x85 || guard[pos + 2] != 0xc0 + 9 * reg ||
                guard[pos + 3] != 0x74 || pos + 5 + guard[pos + 4] != 33) return false;
            pos += 5;
        }
        if (guard[25] != 0x84 || guard[26] != 0xd2 || guard[27] != 0x0f || guard[28] != 0x84)
            return false;
        int32_t rel{};
        std::memcpy(&rel, guard.data() + 29, 4);
        plt = thunk + 33 + rel;
    } else if (thunk) {
        // Only explicitly registered sites may use a tail jump.
        if (plt != thunk || thunk < init.text_begin || thunk > init.text_end - 5) return false;
        engine.read(thunk, call);
        if (call[0] != 0xe9) return false;
        plt = thunk + 5 + displacement(call);
    }
    if (plt < init.text_begin || plt > init.text_end - 6) return false;
    std::array<uint8_t, 6> jump{};
    engine.read(plt, jump);
    return jump[0] == 0xff && jump[1] == 0x25 && plt + 6 + displacement(jump) == slot;
}

// Qualify the direct CALL and RIP-relative PLT jump before dispatching
// a constructor service. Only immutable executable bytes may supply them.
bool service_call(cpu::Engine& engine, const DtInit& init, DirectServiceCalls& calls,
                  uint64_t ret, uint64_t slot, uint64_t thunk = 0,
                  bool shader_guard = false, const PlatformCall* queue = nullptr) {
    if (ret < init.text_begin + 5 || ret >= init.text_end) return false;
    const bool direct = !thunk && !shader_guard && !queue;
    if (direct && calls.known(ret, slot)) return true;
    std::array<uint8_t, 5> call{};
    engine.read(ret - 5, call);
    if (call[0] != 0xe8 ||
        !service_target(engine, init, ret + displacement(call), slot, thunk, shader_guard, queue)) return false;
    if (direct) calls.remember(ret, slot);
    return true;
}

} // namespace

DynamicImport dynamic_import(const loader::Binding& binding, uint64_t pc) {
    using Matcher = bool (*)(const loader::Binding&, uint64_t);
    struct AgcImport {
        std::string_view nid;
        Service service;
        Matcher match;
        uint64_t operation{};
    };
    static constexpr AgcImport agc[] = {
        {cx_indirect_nid, Service::cx_indirect, cx_indirect_binding},
        {cx_address_nid, Service::cx_address, cx_address_binding},
        {cx_add_nid, Service::cx_add, cx_add_binding},
        {sh_indirect_nid, Service::sh_indirect, sh_indirect_binding},
        {sh_address_nid, Service::sh_address, sh_address_binding},
        {sh_add_nid, Service::sh_add, sh_add_binding},
        {uc_indirect_nid, Service::uc_indirect, uc_indirect_binding},
        {uc_address_nid, Service::uc_address, uc_address_binding},
        {uc_add_nid, Service::uc_add, uc_add_binding},
        {services::shader_nid, Service::shader, services::shader_binding},
        {interpolant_nid, Service::interpolant, interpolant_binding},
        {prim_nid, Service::prim, prim_binding},
        {sh_direct_nid, Service::sh_direct, sh_direct_binding},
        {compute_list_nid, Service::compute_list, compute_list_binding},
        {compute_dispatch_nid, Service::compute_dispatch, compute_dispatch_binding},
        {event_write_nid, Service::event_write, event_write_binding},
        {scratch_nop_nid, Service::scratch, scratch_nop_binding, uint64_t(ScratchOp::nop)},
        {scratch_write_nid, Service::scratch, scratch_write_binding, uint64_t(ScratchOp::write)},
        {scratch_release_nid, Service::scratch, scratch_release_binding, uint64_t(ScratchOp::release)},
        {scratch_wait_nid, Service::scratch, scratch_wait_binding, uint64_t(ScratchOp::wait)},
        {wait_safe_nid, Service::wait_safe, wait_safe_binding},
        {patch_write_nid, Service::scratch_patch, patch_write_binding, uint64_t(PatchOp::write)},
        {patch_wait_nid, Service::scratch_patch, patch_wait_binding, uint64_t(PatchOp::wait)},
        {patch_release_nid, Service::scratch_patch, patch_release_binding, uint64_t(PatchOp::release)},
        {payload_nid, Service::payload, payload_binding, uint64_t(PatchOp::payload)},
        {acquire_nid, Service::acquire, acquire_binding},
        {draw_auto_nid, Service::draw_auto, draw_auto_binding},
    };
    for (const auto& entry : agc)
        if (binding.symbol.size() > entry.nid.size() && binding.symbol.starts_with(entry.nid) &&
            binding.symbol[entry.nid.size()] == '#')
            return {&binding, entry.service, entry.operation, entry.match(binding, pc)};
    struct Import {
        Service service;
        Matcher match;
    };
    static constexpr Import libc_and_platform[] = {
        {Service::random, services::rand_binding},
        {Service::seed_random, services::srand_binding},
        {Service::wide_format, services::swprintf_binding},
        {Service::wide_copy, services::wcscpy_binding},
        {Service::port_info, services::ngs2_voice_get_port_info_binding},
        {Service::sampler_gain, services::ngs2_voice_run_binding},
        {Service::fill, services::memset_binding},
        {Service::copy, services::memcpy_binding},
    };
    if (const auto scalar = scalar_import(binding, pc))
        return {&binding, scalar->service, scalar->operation, true, true};
    for (const auto& entry : libc_and_platform)
        if (entry.match(binding, pc)) return {&binding, entry.service, 0, true, false};
    if (const auto index = services::progression_index(binding, pc))
        return {&binding, Service::progression_fallback, *index, true, false};
    return {&binding, std::nullopt};
}

namespace {
bool dynamic_service_call(cpu::Engine& engine, const DtInit& init, DirectServiceCalls& calls,
                          Service service, uint64_t ret, uint64_t slot, uint64_t operation) {
    std::array<uint8_t, 5> call{};
    if (ret < call.size() || !agc_text_range(ret - call.size(), call.size(), init.text_begin, init.text_end) ||
        ret >= init.text_end) return false;
    if (calls.known(ret, slot)) return true;
    engine.read(ret - call.size(), call);
    const auto call_target = agc_relative_target(ret - call.size(), call);
    if (call[0] != 0xe8 || !call_target || !agc_text_range(*call_target, 2, init.text_begin, init.text_end))
        return false;

    const auto target = *call_target;
    std::array<uint8_t, 6> prefix{};
    bool full_plt = agc_text_range(target, prefix.size(), init.text_begin, init.text_end);
    if (full_plt) {
        try {
            engine.read(target, prefix);
        } catch (const std::runtime_error&) {
            // A five-byte thunk can end at a mapping boundary.
            full_plt = false;
        }
    }
    if (!full_plt) engine.read(target, std::span(prefix).first<2>());
    if (prefix[0] == 0xff && prefix[1] == 0x25) {
        if (!full_plt || target + prefix.size() + displacement(prefix) != slot) return false;
        calls.remember(ret, slot);
        return true;
    }
    if (prefix[0] == 0xe9) return service_target(engine, init, target, slot, target, false, nullptr);

    // Preserve the same checked wrapper forms as the profiled dispatch.
    switch (service) {
    case Service::scratch_patch:
    case Service::payload:
    case Service::compute_dispatch:
    case Service::compute_list:
    case Service::sh_direct:
    case Service::interpolant:
    case Service::prim:
    case Service::draw_auto: {
        PlatformCall site{service, 0, ret, 0, 0, 0, operation, target};
        if (service == Service::prim &&
            !conditional_prim_slot(engine, target, slot, init.text_begin, init.text_end)) {
            const auto helper = dynamic_prim_tail_helper(engine, target, slot, init.text_begin, init.text_end);
            if (!helper) return false;
            site.length = target;
            site.options = *helper;
        }
        return service_target(engine, init, target, slot, site.options, false, &site);
    }
    default:
        return false;
    }
}

template<class T>
std::optional<T> take_pending(std::optional<T>& pending) {
    if (!pending) return std::nullopt;
    auto state = std::move(*pending);
    pending.reset();
    return state;
}

// Pass an already dispatched boundary to the full checkpoint if the live
// service handler declines it. A serviced trap has completed its own RET.
bool drain_dynamic_services(Event& event, bool& pending_boundary, auto&& dispatch, auto&& service) {
    for (;;) {
        event = dispatch();
        const auto handled = service();
        if (!handled) {
            pending_boundary = true;
            return true;
        }
        if (!*handled) return false;
    }
}
}

// The serialized ABI holds one parent at its import until the child
// releases the pad or returns. Keep both CPU contexts until actual exit.
void Session::handoff(const Event& event, uint64_t caller, unsigned child) {
    suspend(event.thread);
    waits.waiting.push_back({event, caller});
    waits.handoff_child = child;
    enqueue(child);
}

Event Session::resume_parent(const Event& child, bool finished) {
    if (waits.handoff_child != child.thread) throw std::runtime_error("invalid_worker_handoff");
    waits.handoff_child.reset();
    if (finished) retire(child.thread);
    else suspend(child.thread);
    auto pending = waits.resume_front();
    const auto& parent = pending.event;
    last_state = parent.exit.state;
    if (finished) {
        engine.set_rax(parent.thread, 0);
        last_state.rax = 0;
    }
    const auto status = last_state.rax;
    auto result = dispatch({}, pending.caller);
    const auto& after = result.exit.state;
    if (result.exit.reason == cpu::Reason::stopped &&
        (result.thread != parent.thread || after.rip != pending.caller ||
         after.rsp != parent.exit.state.rsp + 8 || after.fs != parent.exit.state.fs || after.rax != status))
        throw std::runtime_error(finished ? "invalid_join_parent_return" : "invalid_worker_return");
    return result;
}

void Session::launch_worker(const Event& event, uint64_t entry, uint64_t tls, uint64_t sentinel) {
    const auto& args = event.exit.state;
    if (event.exit.reason != cpu::Reason::service || runnable.size() != 1 || runnable.front() != event.thread ||
        !waits.waiting.empty() || !entry || !sentinel || !tls || tls % 4096 ||
        tls > UINT64_MAX - worker_stack_top || tls == args.fs)
        throw std::runtime_error("invalid_worker_launch");
    if (parked_count == parked.size()) throw std::runtime_error("worker_capacity");
    const auto ret = stack_word(engine, args.rsp);
    const auto top = tls + worker_stack_top;
    // A distinct self pointer, unmapped guard and 256 KiB stack per worker.
    engine.map(tls, 4096, 6);
    engine.map(tls + worker_stack_offset, worker_stack_top - worker_stack_offset, 6);
    auto put = [&](uint64_t address, uint64_t value) {
        if (engine.memory().write(address, std::bit_cast<std::array<uint8_t, 8>>(value)) != cpu::CopyResult::ok)
            throw std::runtime_error("worker_stack_unwritable");
    };
    put(tls, tls);
    put(top - 8, sentinel);
    const auto child = engine.create({entry, top - 8, tls, 0, args.rdi});
    thread_pad.begin_launch(engine.memory(), args.rdi, args.rsi, tls, entry);
    parked[parked_count] = Worker{child, {.fs = tls}, sentinel};
    handoff(event, ret, child);
}

void Session::signal_worker(const Event& event) {
    const auto& args = event.exit.state;
    if (!launching() || event.exit.reason != cpu::Reason::service ||
        event.thread != parked[parked_count].thread || args.fs != parked[parked_count].state.fs)
        throw std::runtime_error("invalid_worker_release");
    thread_pad.child_release(engine.memory(), args.rdi, args.fs);
}

Event Session::resume_launch(const Event& event, uint64_t pad, uint64_t payload) {
    if (!launching() || event.exit.reason != cpu::Reason::stopped ||
        event.thread != parked[parked_count].thread || event.exit.state.fs != parked[parked_count].state.fs)
        throw std::runtime_error("invalid_worker_release");
    const auto& parent = waits.waiting.front();
    if (stack_word(engine, parent.event.exit.state.rsp) != parent.caller)
        throw std::runtime_error("invalid_worker_parent");
    thread_pad.finish_launch(engine.memory(), pad);
    auto& worker = parked[parked_count++];
    worker.state = event.exit.state;
    worker.payload = payload;
    return resume_parent(event, false);
}

uint64_t Session::worker_call(std::string_view nid, const Event& event) {
    const auto& args = event.exit.state;
    if (nid == services::worker_nids.front()) {
        constructor_services.destroy_mutex(engine.memory(), args.rdi);
        return args.rax; // void
    }
    if (nid != services::worker_nids.back()) throw std::runtime_error("invalid_worker_service");
    // AnyPS5 7251c7a8 Threads.cpp: _Thrd_detach takes one handle, returns _Thrd_error on failure.
    return schedule_worker(event) ? 0 : 4;
}

void Session::join_worker(const Event& event) {
    if (event.exit.state.rsi || !event.exit.state.rdi || event.exit.state.rdi == event.exit.state.fs)
        throw std::runtime_error("invalid_join");
    if (!schedule_worker(event)) throw std::runtime_error("unknown_join_worker");
}

// The serialized launcher can run a detached worker to retirement before
// scheduling its caller again. No result is copied out or left joinable.
bool Session::schedule_worker(const Event& event) {
    const auto& args = event.exit.state;
    if (event.exit.reason != cpu::Reason::service || runnable.size() != 1 || runnable.front() != event.thread ||
        !waits.waiting.empty() || !args.rdi || args.rdi == args.fs)
        return false;
    for (size_t i = 0; i < parked_count; ++i) {
        if (parked[i].state.fs != args.rdi) continue;
        services::current_thread_id(engine.memory(), args.rdi);
        handoff(event, stack_word(engine, args.rsp), parked[i].thread);
        joined_worker = &parked[i];
        last_state = joined_worker->state;
        return true;
    }
    return false;
}

Event Session::resume_join(const Event& event) {
    const auto& state = event.exit.state;
    if (!joined_worker || event.exit.reason != cpu::Reason::stopped || event.thread != joined_worker->thread ||
        state.fs != joined_worker->state.fs || state.rip != joined_worker->sentinel ||
        state.rsp != state.fs + worker_stack_top)
        throw std::runtime_error("invalid_join_return");
    const auto& parent = waits.waiting.front();
    if (stack_word(engine, parent.event.exit.state.rsp) != parent.caller)
        throw std::runtime_error("invalid_join_parent");
    auto result = resume_parent(event, true);
    joined_worker->state.fs = 0;
    joined_worker = nullptr;
    if (result.exit.reason == cpu::Reason::stopped) ++joined_workers;
    return result;
}

Event Session::run_dt_init(Event event, std::span<const Trap> traps,
                           const PreparedStartup& startup, std::stop_token cancel) try {
    const auto& init = *startup.dt_init;
    DirectServiceCalls direct_calls(engine, init.text_begin, init.text_end);
    const auto caller = event.exit.state;
    if (!init.address || init.return_pc != caller.rip + 5 || caller.rsp < 48 ||
        caller.rsp % 16 || !startup.constructors.empty() || !returned)
        throw std::runtime_error("invalid_dt_init_entry");
    uint64_t active_fs = caller.fs;
    const unsigned main_thread = event.thread;
    bool pending_boundary{};
    auto stopped = [&](uint64_t pc, uint64_t alternate = 0, uint64_t owned = 0) {
        if (cancel.stop_requested()) engine.cancel();
        return dt_init_checkpoint(event, pending_boundary, traps, pc, alternate, owned, main_thread, active_fs,
            [&](bool with_stop, std::span<const Trap> allowed, uint64_t stop) {
                return with_stop ? dispatch(allowed, stop) : dispatch();
            },
            [&] { return cancel.stop_requested(); }, [&] { return elapsed == max_ticks; },
            [&] { return deadline_expired(); });
    };
    if (startup.secondary_heap_mapped) heap.enable_secondary_arena();
    if (!stopped(init.address)) return event;
    if (event.exit.state.rsp != caller.rsp - 8 ||
        stack_word(engine, caller.rsp - 8) != init.return_pc)
        throw std::runtime_error("invalid_init_frame");
    entered_init = true;

    auto serve = [&](uint64_t ceiling, const MainZeroFill* fill = nullptr, uint64_t value = 0) {
        const auto pc = event.exit.trap_pc;
        if (event.exit.reason != cpu::Reason::service ||
            std::ranges::find(init.services, pc) == init.services.end()) return false;
        const auto& binding = *startup.targets.at(pc);
        if (fill && !binding.symbol.starts_with("8zTFvBIAIN8#")) return false;
        const auto regs = event.exit.state;
        auto ret = stack_word(engine, regs.rsp);
        if (regs.fs != active_fs || (regs.rsp & 15) != 8 || regs.rsp >= ceiling ||
            !service_call(engine, init, direct_calls, ret, binding.target) ||
            (binding.symbol.starts_with("tsvEmnenz48#") &&
             (regs.rdi < init.text_begin || regs.rdi >= init.text_end)))
            throw std::runtime_error("invalid_constructor_call");
        if (fill && (ret != fill->return_pc || regs.rdi != fill->destination ||
                     regs.rsi != value ||
                     regs.rdx != fill->length)) throw std::runtime_error("unexpected_main_memset");
        if (cancel.stop_requested() || elapsed == max_ticks ||
            deadline_expired()) {
            event = dispatch({}, ret);
            return false;
        }
        {
#ifdef PS5_ARM_OUTER_CLOCK
            OuterClock::Scope service(OuterClock::handler);
#endif
            constructor_services.invoke(engine, event.thread, binding, regs, pc);
        }
        event = dispatch({}, ret);
        if (event.exit.reason != cpu::Reason::stopped) return false;
        if (event.exit.state.rip != ret || event.exit.state.rsp != regs.rsp + 8 ||
            event.exit.state.fs != active_fs) throw std::runtime_error("invalid_service_return");
        return true;
    };
    for (auto target : init.targets) {
        if (!stopped(init.indirect_call)) return event;
        const auto sp = event.exit.state.rsp;
        if (event.exit.state.rax != target || sp != caller.rsp - 32)
            throw std::runtime_error("unexpected_constructor");
        if (!stopped(target)) return event;
        const auto resume = init.indirect_call + 2;
        if (event.exit.state.rsp != sp - 8 || stack_word(engine, sp - 8) != resume)
            throw std::runtime_error("invalid_constructor_frame");
        while (!stopped(resume)) {
            if (!serve(sp - 8)) return event;
            ++completed_services;
        }
        if (event.exit.state.rsp != sp) throw std::runtime_error("invalid_constructor_return");
        ++completed_ctors;
    }
    if (!stopped(init.return_pc)) return event;
    if (event.exit.state.rsp != caller.rsp) throw std::runtime_error("invalid_init_return");
    finished_init = true;
    if (!startup.main_call) {
        event.exit.detail = "dt_init_returned";
        return event;
    }

    const auto& main = *startup.main_call;
    if (!stopped(main.address)) return event;
    const auto regs = event.exit.state;
    if (regs.rsp != caller.rsp - 8 || stack_word(engine, regs.rsp) != main.return_pc ||
        !valid_arguments(engine, startup, regs))
        throw std::runtime_error("invalid_main_frame");
    entered_main = true;
    std::set<uint64_t> worker_allocations;
    // Only new expressions served by the ordinary main continuation may
    // release storage here. Worker callables have a separate lifetime.
    std::set<uint64_t> scalar_objects;
    auto platform_budget = [&](uint64_t ret) {
        if (!cancel.stop_requested() && elapsed != max_ticks &&
            !deadline_expired()) return true;
        event = dispatch({}, ret);
        return false;
    };
    ServiceProfile profile(engine, measured_engine_time && cpu::arm_native_service_timing(engine)
                                       ? measured_engine_time : nullptr);
#ifdef PS5_ARM_SERVICE_PROBE
    auto* const probe_source = measured_engine_time && service_option("PS5_EXPERIMENT_ARM_SERVICE_PROBE") &&
                               cpu::arm_native_service_timing(engine) ? cpu::native_service_text(engine) : nullptr;
    ArmServiceProbe service_probe(probe_source);
    ArmServiceShadow service_shadow(probe_source && service_option("PS5_EXPERIMENT_ARM_SERVICE_SHADOW")
                                    ? probe_source : nullptr);
    const auto shadow_progress = [&] {
        return ArmServiceShadow::Progress{elapsed, fast_service_returns, main_services, continued_calls};
    };
#endif
    services::Random random;
    std::optional<services::GuestFiles> guest_files;
    if (startup.content_tree) guest_files.emplace(*startup.content_tree, cancel);
    ServiceRegistry registry{random, counter, system_status, game_intent, heap, startup.targets,
                             guest_files ? &*guest_files : nullptr};
    auto invoke_registered = [&](const cpu::Registers& args) {
        return registry.invoke(event.exit.trap_pc, engine.memory(), args);
    };
    auto finish_platform_return = [&](uint64_t ret, const cpu::Registers& before, uint64_t status,
                                      const char* bad_return, const Event* checked_return) {
        {
            auto timer = profile.time_return();
            event = dispatch({}, ret, checked_return);
        }
        if (event.exit.reason != cpu::Reason::stopped) return false;
        const auto& after = event.exit.state;
        if (after.rip != ret || after.rsp != before.rsp + 8 ||
            after.fs != active_fs || after.rax != status)
            throw std::runtime_error(bad_return);
        registry.commit();
        ++main_services;
        return true;
    };
    auto finish_platform_call = [&](uint64_t ret, const cpu::Registers& before, uint64_t status,
                                    const char* bad_return) {
        // Launch suspends the caller at its trap. Only _Release can
        // enable that caller's RET after the worker owns its arguments.
        if (waits.owns_parent(event.thread)) return true;
        profile.set_rax(event.thread, status);
        last_state.rax = status;
        // Only a verified ordinary service may request this shortcut. The
        // separate submission path continues to execute its guest RET.
        return finish_platform_return(ret, before, status, bad_return, returned_dcbs ? &event : nullptr);
    };
    // Platform calls return through a verified guest RET. Check the
    // frame, immutable CALL/PLT and current slot before changing session state.
    auto platform_call = [&](const auto& site, auto binding_matches, auto invoke,
                             const char* bad_call, const char* bad_return, uint64_t thunk = 0,
                             bool shader_guard = false, const PlatformCall* callback = nullptr,
                             const PlatformCall* queue = nullptr) {
        if (stopped(main.return_pc)) throw std::runtime_error(bad_call);
        if (event.exit.reason != cpu::Reason::service || event.exit.trap_pc != site.trap_pc)
            return false;
        const auto& binding = *startup.targets.at(site.trap_pc);
        const auto before = event.exit.state;
        if (!binding_matches(binding, site.trap_pc) ||
            before.fs != active_fs || before.rsp != site.rsp || (before.rsp & 15) != 8 ||
            before.rsp >= regs.rsp || stack_word(engine, before.rsp) != site.return_pc ||
            !(callback ? allocator_callback(engine, startup, *callback, before)
                       : service_call(engine, init, direct_calls, site.return_pc, binding.target, thunk, shader_guard, queue)) ||
            !service_guard::slot_and_stub(engine.memory(), binding.target, site.trap_pc))
            throw std::runtime_error(bad_call);
        return platform_budget(site.return_pc) &&
#ifdef PS5_ARM_OUTER_CLOCK
               finish_platform_call(site.return_pc, before, OuterClock::payload(invoke, before), bad_return);
#else
               finish_platform_call(site.return_pc, before, invoke(before), bad_return);
#endif
    };
    auto run_scalar = [&](Service service, uint64_t operation, auto& scalar_io, auto run) -> std::optional<bool> {
        switch (service) {
        case Service::scalar_math: {
            const auto& [op, match] = math_bindings.at(operation);
            return run(match, [&](const auto& args) {
                const double b = op == services::MathOp::pow ? scalar_io.double_arg(event.thread, 1) : 0;
                scalar_io.set_double_result(event.thread, services::guest_math(op, scalar_io.double_arg(event.thread), b));
                return args.rax;
            });
        }
        case Service::float_math: {
            const auto& import = services::float_math_imports.at(operation);
            return run(import.matches, [&](const auto& args) {
                const auto [value, second] = scalar_io.scalar_args(event.thread);
                if (import.operation == services::FloatMathOp::sincos) {
                    services::guest_sincosf(engine.memory(), value, args.rdi, args.rsi);
                    return args.rax;
                }
                const auto result = import.operation == services::FloatMathOp::frexp
                    ? services::guest_frexpf(engine.memory(), value, args.rdi)
                    : services::guest_float_math(import.operation, value, second, args.rdi);
                scalar_io.set_scalar_result(event.thread, result);
                return args.rax;
            });
        }
        case Service::ldexp:
            return run(services::ldexp_binding, [&](const auto& args) {
                scalar_io.set_double_result(event.thread, services::guest_ldexp(scalar_io.double_arg(event.thread), args.rdi));
                return args.rax;
            });
        case Service::powf:
            return run(services::powf_binding, [&](const auto& args) {
                const auto [base, exponent] = scalar_io.scalar_args(event.thread);
                // Live gameplay uses libc powf semantics, including zero bases and
                // signed integer powers. Keep the bounded constructor checks separate.
                scalar_io.set_scalar_result(event.thread, dynamic_agc ? std::pow(base, exponent)
                                                                  : services::guest_powf(base, exponent));
                return args.rax;
            });
        case Service::sinf:
        case Service::cosf: {
            const bool sine = service == Service::sinf;
            return run(sine ? services::sinf_binding : services::cosf_binding, [&](const auto& args) {
                const auto value = scalar_io.scalar_args(event.thread)[0];
                if (scalar_trace && sine)
                    scalar_trace(returned_dcbs + 1, stack_word(engine, event.exit.state.rsp), true, value, 0);
                scalar_io.set_scalar_result(event.thread, sine ? services::guest_sinf(value) : services::guest_cosf(value));
                return args.rax;
            });
        }
        case Service::fmodf:
        case Service::remainderf: {
            const auto mod = service == Service::fmodf;
            return run(mod ? services::fmodf_binding : services::remainderf_binding, [&](const auto& args) {
                const auto [value, divisor] = scalar_io.scalar_args(event.thread);
                if (scalar_trace && mod)
                    scalar_trace(returned_dcbs + 1, stack_word(engine, event.exit.state.rsp), false, value, divisor);
                scalar_io.set_scalar_result(event.thread, mod ? services::guest_fmodf(value, divisor)
                                                           : services::guest_remainderf(value, divisor));
                return args.rax;
            });
        }
        default:
            return std::nullopt;
        }
    };
    // Opt-in ABI path. It derives the return site from the live guest frame
    // and uses only import identity plus guest arguments. The profiled path
    // below remains the default and retains all phase-specific checks.
    bool dynamic_agc_active = false;
    DynamicScratchState dynamic_scratch;
    // The prepared loader plan lives for the whole dispatch. Trap addresses
    // identify individual import records, including distinct importers of a NID.
    std::unordered_map<uint64_t, DynamicImport> dynamic_imports;
    if (dynamic_agc) {
        dynamic_imports.reserve(startup.targets.size());
        for (const auto& [pc, binding] : startup.targets) {
            if (!binding) continue;
            auto import = dynamic_import(*binding, pc);
            if (registry.has_file(pc) && services::kernel_stat_binding(*binding, pc))
                import = {binding, Service::save_stat, 0, true};
            // Dedicated frame, save, and audio handlers get the first look.
            import.ordinary = import.matches &&
                (!startup.graphics || pc != startup.graphics->trap_pc) &&
                (!startup.agc_suspend_point || pc != startup.agc_suspend_point->trap_pc) &&
                (!main.continuing_save_mount || pc != main.continuing_save_mount->trap_pc) &&
                binding->required.module != "libSceNgs2.prx" &&
                binding->required.module != "libScePad.prx" &&
                import.service != Service::save_stat && !services::save_unmount_binding(*binding, pc) &&
                std::ranges::none_of(main.update_upload, [pc](const auto& call) { return call.trap_pc == pc; });
            dynamic_imports.emplace(pc, import);
        }
    }
    std::vector<Trap> ordered_traps;
    if (dynamic_agc && fast_service_ret) {
        ordered_traps.assign(traps.begin(), traps.end());
        // The allowlist scanner stops on the first exact PC. Keep the same
        // entries and preserve the order of any duplicate PC.
        std::stable_partition(ordered_traps.begin(), ordered_traps.end(), [&](Trap trap) {
            const auto found = dynamic_imports.find(trap.pc);
            return found != dynamic_imports.end() && found->second.matches;
        });
        traps = ordered_traps;
    }
    auto service_index = configured_service_index(dynamic_agc, fast_service_ret, traps, dynamic_imports);
    bool trace_index = service_index && service_option("PS5_SERVICE_PROFILE");
#ifdef PS5_ARM_NATIVE_SERVICES
    std::optional<NativeScalarCalls> native_scalars;
    if (dynamic_agc && fast_service_ret && main.continuation && on_dcb && cpu::arm_session_active(engine) &&
        (service_option("PS5_EXPERIMENT_ARM_SERVICE_RESUME") ||
         (!cpu::arm_program_present() && service_option("PS5_EXPERIMENT_ARM_COLD"))) &&
        !scalar_trace && trace_counts.empty() &&
        !draw_timeline && !service_option("PS5_SERVICE_PROFILE") &&
        !service_option("PS5_EXPERIMENT_ARM_SERVICE_PROBE")) {
        if (auto* native = cpu::native_service_text(engine)) {
            native_scalars.emplace(*native, direct_calls, *main.continuation, regs, cancel, traps, dynamic_imports);
            if (native_scalars->empty()) native_scalars.reset();
        }
    }
#endif
    services::OfflineUdsEvents offline_events;
    AdditionalServices additional;
    services::ExtraSave extra_save;
    auto invoke_dynamic = [&](const DynamicImport& import) -> std::optional<bool> {
        if (!import.service) return std::nullopt;
        // Worker lifetime and process termination are independent of frame recording.
        if (!dynamic_agc_active) {
            if (*import.service != Service::progression_fallback) return std::nullopt;
            const auto group = services::progression_imports.at(import.operation).group;
            if (group != services::ProviderGroup::workers && group != services::ProviderGroup::terminal)
                return std::nullopt;
        }
        const auto pc = event.exit.trap_pc;
        const auto before = event.exit.state;
        const auto& binding = *import.binding;
        auto service = *import.service;
        if (import.scalar) {
            if (!suspended_dcbs || !main.continuation) return std::nullopt;
#ifdef PS5_ARM_SERVICE_PROBE
            const bool observe = service_shadow.enter(import, service_probe.draining, bool(scalar_trace),
                                                      event.thread, event.exit);
#endif
            const auto ret = service_guard::stack_word(direct_calls, before.rsp);
            if (!dynamic_scalar_frame(*main.continuation, event.exit, ret)) return std::nullopt;
            if (cancel.stop_requested()) engine.cancel();
            if (before.fs != active_fs || before.rsp >= regs.rsp ||
                !service_call(engine, init, direct_calls, ret, binding.target) ||
                !service_guard::slot_and_stub(direct_calls, binding.target, pc))
                throw std::runtime_error("invalid_live_scalar_call");
            if (!platform_budget(ret)) return false;
            profile.validated(service);
            const auto complete_scalar = [&](auto, auto invoke) {
#ifdef PS5_ARM_OUTER_CLOCK
                const auto ok = finish_platform_call(ret, before,
                    OuterClock::payload(invoke, before, OuterClock::Kind::scalar), "invalid_live_scalar_return");
#else
                const auto ok = finish_platform_call(ret, before, invoke(before), "invalid_live_scalar_return");
#endif
                if (ok) ++continued_calls;
                return ok;
            };
#ifdef PS5_ARM_SERVICE_PROBE
            if (observe) {
                std::optional<services::MathOp> math;
                if (service == Service::scalar_math) math = math_bindings.at(import.operation).first;
                service_shadow.guarded(service, math, event.thread, event.exit, binding.target, ret, shadow_progress());
                ArmServiceShadow::Access<ServiceProfile> io{profile, service_shadow};
                const auto result = run_scalar(service, import.operation, io, complete_scalar);
                service_shadow.finish(event.thread, event.exit, shadow_progress(), result.value_or(false));
                return result;
            }
#endif
            return run_scalar(service, import.operation, profile, complete_scalar);
        }
        if ((service == Service::random || service == Service::port_info ||
             service == Service::sampler_gain) && !suspended_dcbs) return std::nullopt;
        const auto ret = service_guard::stack_word(direct_calls, before.rsp);
        if (service == Service::sampler_gain && ret != main.topology_bias + 0x184be) return std::nullopt;
        if (service == Service::payload && dynamic_scratch.expects_patch()) service = Service::scratch_patch;

        // The enclosing checkpoint has already consumed this service trap.
        if (cancel.stop_requested()) engine.cancel();
        if (!import.matches || before.fs != active_fs ||
            (before.rsp & 15) != 8 || before.rsp >= regs.rsp ||
            !dynamic_service_call(engine, init, direct_calls, service, ret, binding.target, import.operation) ||
            !service_guard::slot_and_stub(direct_calls, binding.target, pc))
            throw std::runtime_error("invalid_dynamic_agc_call");
        profile.validated(service);
        auto run = [&](auto invoke) {
            return platform_budget(ret) &&
#ifdef PS5_ARM_OUTER_CLOCK
                   finish_platform_call(ret, before, OuterClock::payload(invoke, before, OuterClock::Kind::dynamic),
                                        "invalid_dynamic_agc_return");
#else
                   finish_platform_call(ret, before, invoke(before), "invalid_dynamic_agc_return");
#endif
        };
        switch (service) {
        case Service::cx_indirect:
        case Service::sh_indirect:
        case Service::uc_indirect: {
            const auto header = service == Service::cx_indirect ? indirect::cx :
                                service == Service::sh_indirect ? indirect::sh : indirect::uc;
            return run([&](const auto& args) {
                return dynamic_agc_state.indirect(engine, args, header).packet;
            });
        }
        case Service::cx_address:
        case Service::sh_address:
        case Service::uc_address: {
            const auto header = service == Service::cx_address ? indirect::cx :
                                service == Service::sh_address ? indirect::sh : indirect::uc;
            return run([&](const auto& args) {
                dynamic_agc_state.address(engine, args, header);
                return uint64_t{};
            });
        }
        case Service::cx_add:
        case Service::sh_add:
        case Service::uc_add: {
            const auto header = service == Service::cx_add ? indirect::cx :
                                service == Service::sh_add ? indirect::sh : indirect::uc;
            return run([&](const auto& args) {
                dynamic_agc_state.add(engine, args, header);
                return uint64_t{};
            });
        }
        case Service::copy:
            return run([&](const auto& args) {
                if (dynamic_scratch.copy(engine, args)) return args.rdi;
                if (!dynamic_agc_state.copy(engine, args))
                    return services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
                return args.rdi;
            });
        case Service::fill:
            return run([&](const auto& args) {
                if (on_dcb && returned_dcbs && returned_dcbs == suspended_dcbs &&
                    event.thread == main_thread && !joined_worker)
                    return services::guest_owned_memset(engine.memory(), heap, args.rdi, args.rsi, args.rdx);
                return services::guest_memset(engine.memory(), args.rdi, args.rsi, args.rdx);
            });
        case Service::scratch:
            return run([&](const auto& args) {
                return dynamic_scratch.scratch(engine, args, ScratchOp(import.operation));
            });
        case Service::scratch_patch:
            return run([&](const auto& args) {
                return dynamic_scratch.patch(engine, args, PatchOp(import.operation));
            });
        case Service::acquire: {
            return run([&](const auto& args) {
                return dynamic_scratch.acquire(engine, args);
            });
        }
        case Service::interpolant:
        case Service::prim: {
            return run([&](const auto& args) {
                const bool primitive = service == Service::prim;
                const auto geometry = primitive ? args.rcx : args.rsi;
                const auto* gs = shaders.verified(engine.memory(), geometry);
                if (!gs || gs->type != 2)
                    throw std::runtime_error("invalid_dynamic_geometry_shader");
                if (primitive) return agc_prim(engine, args);
                if (!args.rdx) return agc_interpolant_mapping(engine, args.rdi, geometry);
                const auto* ps = shaders.verified(engine.memory(), args.rdx);
                if (!ps || ps->type != 1)
                    throw std::runtime_error("invalid_dynamic_interpolant_shader");
                return agc_pixel_mapping(engine, args.rdi, geometry, args.rdx);
            });
        }
        case Service::shader:
            if (!startup.shader_half_call || !agc.initialized()) return std::nullopt;
            return run([&](const auto& args) { return startup.shader_half_call(engine, args); });
        case Service::save_stat:
            // Pending checked save lookups are consumed before dynamic dispatch.
            return run([&](const auto& args) { return registry.invoke_file(pc, engine.memory(), args); });
        case Service::progression_fallback:
            return run([&](const auto& args) -> uint64_t {
                const auto& entry = services::progression_imports.at(import.operation);
                if (entry.group == services::ProviderGroup::workers) {
                    const auto status = worker_call(entry.nid, event);
                    if (joined_worker && waits.owns_parent(event.thread)) {
                        active_fs = args.rdi;
                        if (main.decoder) engine.set_service_stop(joined_worker->thread, first_decoder_entry(*main.decoder));
                    }
                    return status;
                }
                if (entry.group == services::ProviderGroup::submit)
                    return submit_auxiliary(entry.nid, engine, direct_memory, counter, args, [&](uint32_t queue) {
                        if (startup.live_queues) startup.live_queues->trigger_graphics(queue, 0);
                    });
                if (entry.group == services::ProviderGroup::reuse) {
                    if (registry.has_file(pc)) return registry.invoke_file(pc, engine.memory(), args);
                    if (!startup.reuse_call || !main.continuation)
                        throw std::runtime_error("missing_live_provider");
                    if (auto operation = registry.wait(pc)) {
                        if (!startup.live_queues) throw std::runtime_error("missing_live_provider");
                        return waits.serialized_wait(event, ret, [&] {
                            return kernel_wait(waits, *startup.live_queues, engine.memory(), *operation, event, ret);
                        });
                    }
                    return startup.reuse_call(import.operation, engine, args, main.continuation->stack_begin,
                                              main.continuation->stack_end, video_out.lookup(uint32_t(args.rsi)) != nullptr);
                }
                if (entry.group != services::ProviderGroup::basic)
                    return additional.call(entry, engine, event.thread, args, video_out.lookup(uint32_t(args.rsi)),
                                           game_intent, extra_save, save_data_initialized(), save_dialog_initialized());
                if (entry.size_query) return invoke_registered(args);
                if (entry.event) return offline_events.call(uds, engine.memory(), *entry.event, args);
                return services::fallback_libc(entry.nid, engine.memory(), args);
            });
        case Service::wide_copy:
        case Service::wide_format:
        case Service::seed_random:
        case Service::random: {
            const auto ok = run(invoke_registered);
            if (ok) ++continued_calls;
            return ok;
        }
        case Service::port_info: {
            auto owner = std::ranges::find_if(main.update_calls, [&](const auto& candidate) {
                return candidate.service == service && candidate.trap_pc == pc &&
                       candidate.return_pc == ret && candidate.rsp == before.rsp;
            });
            if (owner == main.update_calls.end())
                throw std::runtime_error("unverified_live_platform_caller");
            const auto ok = run([&](const auto& args) {
                const auto index = stack_word(engine, args.rsp + 32);
                if (args.rbp != args.rsp + 72 || args.rdx != owner->output || args.rcx != 24 ||
                    index >= services::Ngs2::sampler_voices ||
                    stack_word(engine, args.rsp + 24) != owner->source + 8 * index ||
                    stack_word(engine, owner->source + 8 * index) != args.rdi)
                    throw std::runtime_error("invalid_sampler_port_caller");
                return ngs2.voice_get_port_info(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx);
            });
            if (ok) ++platform_calls;
            return ok;
        }
        case Service::sampler_gain: {
            // Same gain builder as startup, now called at ordinary update
            // depth. The stored command frame and NGS2's owned voice routing
            // authorize the update instead of the first-frame stack address.
            const auto ok = run([&](const auto& args) {
                if (args.rsp > UINT64_MAX - 56 || args.rbp != args.rsp + 56 ||
                    args.rsi != args.rsp + 32 || stack_word(engine, args.rsp + 24) != args.rdi ||
                    args.rdx != 1)
                    throw std::runtime_error("invalid_live_ngs2_gain_frame");
                if (ngs2.sampler_ready(args.rdi))
                    return ngs2.sampler_gain(engine.memory(), args.rdi, args.rsi, args.rdx);
                return ngs2.mixer_gain(engine.memory(), args.rdi, args.rsi, args.rdx);
            });
            if (ok) ++platform_calls;
            return ok;
        }
        case Service::draw_auto: {
            uint64_t dcb{}, draw_packet{}, production{};
            uint32_t draw_count{};
            const auto ok = run([&](const auto& args) {
                dcb = args.rdi;
                draw_count = static_cast<uint32_t>(args.rsi);
                if (draw_timeline) production = DrawTimeline::now();
                draw_packet = dynamic_agc_state.draw(engine, args);
                return draw_packet;
            });
            if (ok) {
                dynamic_agc_state.commit_draw(engine, dcb, draw_packet, draw_count);
                if (draw_timeline) draw_timeline->commit(*dynamic_agc_state.last_draw(), production);
            }
            return ok;
        }
        case Service::sh_direct:
            return run([&](const auto& args) { return agc_sh_register_range(engine, args); });
        case Service::compute_list:
            return run([&](const auto& args) { return agc_compute_list(engine, args); });
        case Service::compute_dispatch:
            return run([&](const auto& args) { return agc_compute_dispatch(engine, args); });
        case Service::payload:
            return run([&](const auto& args) { return agc_packet_payload_address(engine, args); });
        case Service::wait_safe:
            return run([&](const auto& args) { return agc_wait_safe(engine, args, video_out); });
        case Service::event_write:
            return run([&](const auto& args) { return agc_event_write(engine, args); });
        default: return std::nullopt;
        }
    };
    auto dynamic_agc_call = [&](const DynamicImport& import) {
#ifdef PS5_ARM_SERVICE_PROBE
        return service_probe.call(import, event.thread, bool(scalar_trace), fast_service_returns, [&] {
#endif
        return profile.call(event.exit.trap_pc, import, fast_service_returns,
                            [&] { return invoke_dynamic(import); });
#ifdef PS5_ARM_SERVICE_PROBE
        });
#endif
    };
    auto main_fill = [&](const MainZeroFill& fill, const PlatformCall* site = nullptr) {
        if (stopped(main.return_pc)) throw std::runtime_error("missing_main_memset");
        if (site && (event.exit.trap_pc != site->trap_pc || event.exit.state.rsp != site->rsp))
            throw std::runtime_error("invalid_platform_call");
        if (site && site->source != 0 && site->source != 255)
            throw std::runtime_error("unexpected_main_memset");
        if (!serve(regs.rsp, &fill, site ? site->source : 0)) return false;
        ++main_services;
        return true;
    };
    for (const auto& fill : main.zero_fills)
        if (!main_fill(fill)) return event;

    if (main.intent) {
        auto initialize = [&](const cpu::Registers& before) {
            if (before.rdi != main.intent->parameter) throw std::runtime_error("invalid_game_intent_call");
            return invoke_registered(before);
        };
        if (!platform_call(*main.intent, services::game_intent_binding, initialize,
                           "invalid_game_intent_call", "invalid_game_intent_return")) return event;
        returned_intent = true;
    }
    if (main.video) {
        if (!returned_intent || event.exit.state.rax)
            throw std::runtime_error("video_out_requires_game_intent");
        auto open = [&](const cpu::Registers& before) {
            return video_out.open(before.rdi, before.rsi, before.rdx, before.rcx);
        };
        if (!platform_call(*main.video, services::video_out_binding, open,
                           "invalid_video_out_call", "invalid_video_out_return")) return event;
        returned_video_handle = static_cast<uint32_t>(event.exit.state.rax);
        if (!main_fill(main.video->priority_fill)) return event;
    }
    if (main.user_service) {
        if (!returned_video_handle || !main.video || main.video->priority_fill.length != 4)
            throw std::runtime_error("invalid_user_service_setup");
        auto initialize = [&](const cpu::Registers& before) {
            if (before.rdi != main.video->priority_fill.destination)
                throw std::runtime_error("invalid_user_service_call");
            return user_service.initialize(engine.memory(), before.rdi);
        };
        if (!platform_call(*main.user_service, services::user_service_binding, initialize,
                           "invalid_user_service_call", "invalid_user_service_return")) return event;
        returned_user_service = true;
    }
    // Startup probes a missing save. Later the guest creates an empty
    // session directory and checks for its first file.
    services::SaveMount saves;
    std::optional<uint64_t> cpu_physical;
    // The prepared plan stays immutable across sessions. Keep consumption
    // order local so frame checks only see calls that actually returned.
    auto launch_calls = main.launch_calls;
    auto lookup = launch_calls.begin();
    auto frame_site = main.frame_calls.begin();
    auto continuing_device_call = [&](const loader::Binding& binding) -> std::optional<bool> {
        const bool audio = headless_audio && binding.required.module == "libSceNgs2.prx";
        const bool feedback = binding.required.module == "libScePad.prx";
        if (!suspended_dcbs || (!audio && !feedback)) return std::nullopt;
        constexpr std::array pad_services{
            std::pair{Service::pad_light_bar, services::pad_set_light_bar_binding},
            std::pair{Service::pad_reset_light_bar, services::pad_reset_light_bar_binding},
            std::pair{Service::pad_vibration, services::pad_set_vibration_binding},
        };
        const auto pc = event.exit.trap_pc;
        const auto* sound = registry.audio(pc);
        const auto pad_call = std::ranges::find_if(pad_services, [&](const auto& entry) {
            return entry.second(binding, pc);
        });
        if (audio ? !sound || !sound->continuation() : pad_call == pad_services.end())
            return std::nullopt;
        const auto operation = audio ? sound->service : pad_call->first;
        const auto matches = audio ? sound->matches : pad_call->second;
        if (!main.continuation || (audio && !ngs2_loaded()) || !on_dcb || returned_dcbs != suspended_dcbs ||
            event.thread != main_thread || joined_worker || joined_workers != parked.size() || lookup != launch_calls.end())
            throw std::runtime_error("invalid_continuing_device_state");
        const auto& range = *main.continuation;
        const auto sp = event.exit.state.rsp;
        if (!continuation_stack_contains(range, sp, 8))
            throw std::runtime_error("invalid_continuing_device_stack");
        const auto ret = stack_word(engine, sp);
        const auto target = direct_call_return_target(init, ret,
            [&](uint64_t at, auto& bytes) { engine.read(at, bytes); });
        if (!target) throw std::runtime_error("invalid_continuing_device_call");
        std::array<uint8_t, 1> opcode{};
        engine.read(*target, opcode);
        const PlatformCall call{operation, pc, ret, sp, 0};
        pending_boundary = true;
        const auto ok = platform_call(call, matches, [&](const auto& args) -> uint32_t {
            auto& memory = engine.memory();
            if (audio)
                return sound->invoke(ngs2, ngs2_loaded(), memory, args, direct_memory,
                    operation == Service::pan_init ? engine.scalar_args(event.thread)[0] : 0);
            if (!returned_pad || args.rdi != *returned_pad)
                throw std::runtime_error("invalid_continuing_pad_handle");
            if (operation == Service::pad_light_bar) return pad.set_light_bar(memory, args.rdi, args.rsi);
            if (operation == Service::pad_reset_light_bar) return pad.reset_light_bar(args.rdi);
            return pad.set_vibration(memory, args.rdi, args.rsi);
        }, "invalid_continuing_device_call", "invalid_continuing_device_return", opcode[0] == 0xe9 ? *target : 0);
        if (ok) {
            ++platform_calls;
            if (audio) {
                ++headless_audio_calls;
                playing = ngs2.any_voice_playing();
            } else {
                ++pad_feedback_calls;
            }
        }
        return ok;
    };
    services::ContinuingStaticGuards continuing_guards;
    auto continuing_guard_call = [&](const loader::Binding& binding) -> std::optional<bool> {
        if (!suspended_dcbs) return {};
        const auto pc = event.exit.trap_pc;
        const bool enter = services::guard_acquire_binding(binding, pc);
        const auto matches = enter ? services::guard_acquire_binding : services::guard_release_binding;
        if (!enter && !matches(binding, pc)) return {};
        if (!main.continuation || !on_dcb || returned_dcbs != suspended_dcbs ||
            event.thread != main_thread || joined_worker || joined_workers != parked.size() ||
            lookup != launch_calls.end())
            throw std::runtime_error("invalid_continuing_guard_state");
        const auto& range = *main.continuation;
        const auto sp = event.exit.state.rsp;
        if (!continuation_stack_contains(range, sp, 8))
            throw std::runtime_error("invalid_continuing_guard_stack");
        const auto ret = stack_word(engine, sp);
        if (std::ranges::any_of(main.update_calls, [&](const PlatformCall& site) {
                return site.trap_pc == pc && site.return_pc == ret;
            }))
            return {};
        const auto target = direct_call_return_target(init, ret,
            [&](uint64_t at, auto& bytes) { engine.read(at, bytes); });
        if (!target) throw std::runtime_error("invalid_continuing_guard_call");
        std::array<uint8_t, 1> opcode{};
        engine.read(*target, opcode);
        const PlatformCall call{enter ? Service::guard_acquire : Service::guard_release, pc, ret, sp, 0};
        pending_boundary = true;
        const auto ok = platform_call(call, matches, [&](const auto& args) {
            return continuing_guards.call(engine.memory(), args.rdi, enter,
                                          range.static_storage_begin, range.static_storage_end);
        }, "invalid_continuing_guard_call", "invalid_continuing_guard_return", opcode[0] == 0xe9 ? *target : 0);
        if (ok) ++continued_calls;
        return ok;
    };
    bool update_active = false;
    services::StaticGuard update_guard;
    uint64_t update_voice{}, update_gain_sp{};
    std::optional<VertexDescriptors> staged_vertices, drawn_vertices;
    uint64_t tail_cursor{}, views_cursor{}, stream_cursor{};
    std::optional<VertexDescriptors> streamed_vertices;
    std::optional<PlatformCall> installed_stream;
    uint64_t vertex_entry{}, vertex_cursor{};
    StreamUcSequence uc_pair;
    PendingContextPair cx_pair;
    RegisterList context{}, shader_list{}, config{};
    SyncBuilder sync_builder;
    PixelSyncOrder pixel_order;
    StreamStep stream_step = StreamStep::inactive;
    StreamHistory stream_history;
    std::optional<StreamTopology> stream_successor;
    CycleSync cycle_sync;
    OuterViewport stream_viewport{};
    SurfaceAppend stream_surface;
    std::optional<PostPixelSurfaceSync> post_pixel_sync;
    std::optional<PostPixelSurfaceSync::Completion> completed_post_pixel_sync;
    std::optional<PostSurfaceSamplerSync> post_surface_sampler;
    std::optional<IndexedSamplerBinding> post_surface_binding;
    std::optional<PostPixelSurfaceSync::Completion> post_surface_sampler_done;
    PostSamplerUc post_sampler_uc;
    std::optional<PostSamplerUcPin> post_sampler_uc_origin;
    std::optional<PostSamplerPrimitive> post_sampler_primitive;
    std::optional<PostSamplerWriter> post_sampler_writer;
    std::optional<PostSamplerTail> post_sampler_tail;
    uint64_t queue_generation{};
    size_t stream_sync_index{};
    SurfaceSyncCursor surface_cursor;
    uint64_t scratch_ready{}, relocated{}, acquire_label{};
    uint64_t acquire_builder{};
    bool global_pending = false;
    uint64_t restart_end{};
    AcquireBuffer acquire_buffer;
    PatchOp next_patch = PatchOp::payload;
    Service compute_next = Service::sh_upload;
    uint32_t compute_records{};
    DispatchedSurface dispatched_surface{};
    PixelCursor pixel_cursor{};
    PixelPublication next_payload{};
    InterpolantPage interpolants{};
    NestedPublication nested_payload{};
    PixelAllocation input_pixels{};
    ClearConfig clear_config{};
    RegisterSnapshot<256> generated_pairs{};
    RegisterSnapshot<48> prior_primitive{};
    ClearStatePair clear_pairs{};
    StaticStatePairs static_pairs{};
    size_t sampled_targets{};
    PixelPublication follow_payload{}, stream_payload{};
    SurfaceUpload pixel_surface{};
    enum class PixelStep { inactive, flush, upload, sampler, restore };
    auto pixel_step = PixelStep::inactive;
    SampleCopy sample_copy{};
    SamplerPayload<30> input_copy{};
    StaticSampleCopy static_copy{};
    bool outer_sample{}, outer_flush{};
    DispatchRestart outer_dispatch{};
    SurfaceUpload outer_surface{}, restored_surface{}, sampled_target{};
    bool sampling_restored{}, clearing_target{};
    SurfaceUpload clear_surface{}, post_clear_upload{};
    bool sampling_clear{}, installing_clear_target{}, binding_clear_state{};
    DispatchRestart clear_dispatch{};
    bool target_upload{};
    DispatchRestart target_dispatch{};
    OuterDrawSync draw_sync{};
    auto& static_sync = published_draws.fixed;
    auto& input_sync = published_draws.input;
    auto& restored_sync = published_draws.stream;
    auto& stream_dispatch = published_draws.compute;
    auto& published_context = published_draws.context;
    StaticDispatch static_dispatch{}, retained_dispatch{};
    auto target_site = main.outer_sync.begin();
    bool viewport_pending{}, outer_writer{}, viewport_restart{};
    uint32_t tile{};
    OuterViewport outer_viewport{};
    enum class SampleStep { inactive, sync, writer, copy };
    auto nested_sample = SampleStep::inactive;
    bool direct_flush{};
    const NestedSurface* restarting{};
    SurfaceUpload restarted_target{};
    const NestedSurface* nested_target = &main.nested_surface;
    uint64_t compute_parent{}, compute_cursor{};
    DirectTail direct_tail{};
    uint64_t direct_writer_sp{};
    uint64_t previous_primitive{}, primitive_destination{}, sync_end{};
    uint64_t direct_packet{}, direct_outer{}, direct_sp{};
    uint32_t direct_words{};
    uint32_t direct_offset{};
    const MainCall::SurfacePass* surface_pass{};
    const MainCall::SurfacePass* next_pass{};
    const MainCall::SurfacePass* pending_context{};
    bool following_primitive{}, restored_primitive{};
    auto active_context = [&]() -> const PostDrawContext* {
        return surface_pass && surface_pass->context.sp ? &surface_pass->context : nullptr;
    };
    const auto pixel_owner = [&](uint64_t sp) {
        if (nested_sample == SampleStep::writer && static_dispatch.packet)
            return direct_words == 20 && !surface_pass && !outer_sample &&
                   nested_target == &main.after_static && sp == nested_target->sp - 32 &&
                   main.samplers.matches(main.topology_bias, command_buffer, *nested_target,
                       [&](uint64_t a) { return stack_word(engine, a); }, static_dispatch.sampler, true) &&
                   static_dispatch.writer_matches(engine, command_buffer, command_base,
                                                  pixel_cursor.end, pixel_cursor.table, direct_packet);
        if (nested_sample == SampleStep::writer) {
            const bool inputs = nested_target == &main.after_inputs;
            return direct_words == (inputs ? 30 : 16) && !surface_pass &&
                   (inputs ? input_sync.packet && input_pixels.retained(engine) :
                    nested_target == (outer_sample ? &main.sampled_surface : &main.direct_surface)) &&
                   nested_sample_writer(sp, main.topology_bias, command_buffer, *nested_target,
                       [&](uint64_t a) { return stack_word(engine, a); }, outer_sample, inputs) &&
                   valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end,
                                        direct_packet != 0, pixel_cursor.table);
        }
        if (surface_pass == &main.after_stream) {
            return direct_words == main.inputs_writer.words && sp <= UINT64_MAX - 0x40 &&
                   main.after_stream.context.matches(sp + 0x40, main.context_return, main.nested_surface.storage,
                       command_buffer, [&](uint64_t a) { return stack_word(engine, a); }) &&
                   interpolants.layout == InterpolantPage::Layout::continuation &&
                   interpolants.matches(engine, context, command_buffer, command_base,
                                        pixel_cursor.end, direct_packet != 0, &shader_list);
        }
        if (interpolants.end) {
            using Layout = InterpolantPage::Layout;
            const bool continuation = interpolants.layout == Layout::continuation;
            const bool cleared = interpolants.layout == Layout::post_clear;
            const bool after_static = interpolants.layout == Layout::after_static;
            const bool sampled = interpolants.layout == Layout::sampled;
            if (sampled) {
                if (shader_list.packet + sizeof(indirect::Packet) != interpolants.end ||
                    shader_list.pending || shader_list.drawn || !shader_list.count) return false;
                indirect::verify_list(engine, shader_list.packet, indirect::sh, shader_list.table, shader_list.count);
            }
            const auto& state = continuation ? main.inputs_context : after_static ? main.static_context :
                                cleared ? main.post_clear_context : sampled ? main.sampled_context : main.direct_context;
            const auto* target = continuation ? &main.after_inputs : after_static ? &main.after_static :
                                 cleared ? &main.post_clear_surface : sampled ? &main.sampled_surface : &main.direct_surface;
            if (continuation && direct_words != main.inputs_writer.words) return false;
            if ((cleared || after_static) && (!main.topology_bias || main.topology_bias > UINT64_MAX - 0x1d434 ||
                !valid_pixel_frame(engine, sp, main.topology_bias, main.topology_bias + 0x1d434))) return false;
            return !surface_pass && interpolants.accepts_payload(direct_words) &&
                   sp <= UINT64_MAX - 0x40 &&
                   nested_target == target && pixel_cursor.table == interpolants.table &&
                   state.matches(sp + 0x40, *nested_target, command_buffer,
                       [&](uint64_t a) { return stack_word(engine, a); }) &&
                   interpolants.matches(engine, context, command_buffer, command_base,
                                        pixel_cursor.end, direct_packet != 0, &shader_list);
        }
        const auto* profile = direct_words == 28 ? &main.pixel_follow : &main.next_state;
        return surface_pass == profile && sp <= UINT64_MAX - 0x40 &&
               profile->context.matches(sp + 0x40, main.context_return, main.nested_surface.storage,
                                                command_buffer, [&](uint64_t a) { return stack_word(engine, a); });
    };
    auto line_list = [&] {
        return surface_pass == &main.stream_pass || surface_pass == &main.later_lines ||
               surface_pass == &main.repeated_lines || surface_pass == &main.compute_lines;
    };
    // A primitive bind spans four verified returns. Select its caller
    // once, since the second service runs at a different stack depth.
    const std::vector<PlatformCall>* prim_group{};
    size_t prim_index{};
    uint64_t prim_pair{};
    auto mapping_split = [&] {
        return nested_target == &main.after_static ? ListSplit::after_static : ListSplit::interpolants;
    };
    auto mapping_page = [&] {
        return command_base + 4 * 1024 * 1024 - SplitLayout::for_call(mapping_split()).new_page;
    };
    auto nested_profile = [&]() -> const NestedContext& {
        if (nested_target == &main.after_inputs) return main.inputs_context;
        if (nested_target == &main.after_static) return main.static_context;
        if (nested_target == &main.post_clear_surface) return main.post_clear_context;
        if (nested_target == &main.sampled_surface) return main.sampled_context;
        return nested_target == &main.direct_surface ? main.direct_context : main.nested_context;
    };
    auto topology_group = [&](uint64_t sp) -> const std::vector<PlatformCall>* {
        for (const auto* group : {&main.topology_update, &main.nested_topology, &main.target_topology, &main.direct_topology})
            if (!group->empty() && group->front().rsp == sp) return group;
        return nullptr;
    };
    auto topology_owner = [&](uint64_t sp, const auto* group) {
        if (group == &main.direct_topology)
            return surface_pass == &main.pixel_follow && sampled_targets == main.direct_samplers.size() &&
                   valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table) &&
                   valid_direct_topology(engine, sp, command_buffer, main.topology_bias, main.nested_surface.storage);
        if (group == &main.target_topology)
            return !surface_pass && valid_target_topology(engine, sp, command_buffer, main.topology_bias,
                                                           *nested_target, nested_profile().selector);
        if (group == &main.nested_topology)
            return !surface_pass && valid_topology(engine, sp, command_buffer, main.topology_bias,
                                                    &nested_profile(), nested_target);
        if (active_context())
            return valid_topology(engine, sp, command_buffer, main.topology_bias, nullptr, nullptr,
                                  active_context(), main.nested_surface.storage);
        return surface_pass && stack_word(engine, sp + 0x210) == surface_pass->state_return &&
               valid_topology(engine, sp, command_buffer, main.topology_bias);
    };
    PixelRebind rebind;
    ShaderBind primitive_bind{2}, pixel_bind{1};
    auto sample = main.sample_upload.begin();
    uint64_t sample_address{}, sample_size{};
    unsigned sample_index{};
    SampleStream stream;
    DecodedUpload decoded;
    auto sampler = main.sampler_setup.begin();
    unsigned sampler_index{};
    uint64_t sampler_depth{};
    uint64_t save_point{}, formatted_address{};
    std::array<uint8_t, 64> formatted{};
    size_t formatted_length{};
    std::optional<std::array<PlatformCall, 2>> pending_save_lookup;
    uint64_t continuing_sampler_block_frame{};
    auto format_save_path = [&](const PlatformCall& call, const auto& args) {
        if (!save_point || args.rdi != call.output || args.rsi != call.length ||
            args.rdx != call.source || args.rcx != call.options || args.rcx != save_point)
            throw std::runtime_error("invalid_platform_call");
        return services::guest_snprintf(engine.memory(), args.rdi, args.rsi, args.rdx,
                                        args.rcx, args.r8, args.rax);
    };
    auto retain_save_path = [&](const PlatformCall& call) {
        formatted_length = event.exit.state.rax;
        if (formatted_length >= call.length || formatted_length >= formatted.size() ||
            engine.memory().read(call.output, std::span(formatted).first(formatted_length + 1)) != cpu::CopyResult::ok ||
            formatted[formatted_length]) throw std::runtime_error("invalid_save_path");
        formatted_address = call.output;
    };
    auto stat_save_path = [&](const PlatformCall& call, const auto& args) {
        if (!save_point || !formatted_address || args.rdi != formatted_address ||
            args.rdi != call.source || args.rsi != call.output)
            throw std::runtime_error("invalid_platform_call");
        return services::save_stat(engine.memory(), args.rdi, args.rsi,
            {reinterpret_cast<const char*>(formatted.data()), formatted_length});
    };
    TextureUpload upload;
    MappedBuffers buffers;
    ShaderUpload shader_upload;
    auto embedded = main.embedded_shaders.begin();
    auto shader_service = [](Service op) { return op == Service::shader || op == Service::embedded_shader; };
    unsigned texture_releases{};
    const TextureSites* sites = main.texture ? &*main.texture : nullptr;
    auto calls = main.calls;
    auto site = calls.begin();
    bool copied_pad_history = false;
    bool uc_checkpoint_begun = false;
    for (;;) {
        if (cancel.stop_requested() && post_sampler_tail)
            post_sampler_tail.reset();
        // Consume before any early exit or continuation, even for non-graphics services.
        const auto previous_stream = stream_history.consume(cancel);
        if (!std::exchange(uc_checkpoint_begun, false)) uc_pair.begin(cancel);
        auto successor = take_pending(stream_successor);
        // Move retained command snapshots only when a predecessor was armed.
        auto sync_predecessor = take_pending(post_pixel_sync);
        auto sampler_sync = take_pending(post_surface_sampler);
        const bool continuing_restore = successor && successor->continuing();
        const bool post_pixel_color = successor && successor->color_append();
        auto cycle_compute = cycle_sync.take_compute();
        bool cycle_site = false, compute_site = false;
        bool topology_step = false;
        bool stream_primitive = false;
        std::optional<PlatformCall> next;
        bool post_pixel_sync_step{};
        bool post_surface_sampler_step{};
        bool post_sampler_uc_step{};
        bool post_sampler_writer_step{};
        bool post_sampler_tail_step{};
        bool post_sampler_tail_descriptor_step{};
        std::optional<PlatformCall> owned_post_sampler_uc;
        const auto& rebind_calls = surface_pass == &main.stream_restore ? main.stream_rebind : main.rebind_calls;
        size_t rebind_site{};
        bool compute_rebind = false;
        bool frame_step = false, gain_step = false, rebind_step = false, prim_step = false;
        bool decoded_step = false, texture = false, shader_step = false, launch_step = false, sampler_step = false, sample_step = false;
        if (site == calls.end()) {
            if (!main.continuation) break;
            if (post_pixel_color && (joined_worker || active_fs != caller.fs || !update_active ||
                                     joined_workers != parked.size() || lookup != launch_calls.end() ||
                                     successor->color_generation != queue_generation || cancel.stop_requested()))
                return event;
            const auto* decoder = joined_worker && main.decoder ? &main.decoder->at(stream.index()) : nullptr;
            const auto owned_post_sampler_stop = post_surface_sampler_done && main.post_sampler_uc &&
                main.post_pixel_surface_sync &&
                !post_sampler_uc_origin ? main.post_sampler_uc->profile.call_pc : 0;
            if (stopped(main.return_pc, decoder ? decoder->entry : 0, owned_post_sampler_stop)) {
                if (joined_worker) {
                    // The child must actually return through its entry sentinel.
                    // No parent RET on service boundaries, faults or cancellation.
                    if (stream.active() || sample != main.sample_upload.begin() || event.thread != joined_worker->thread ||
                        (main.worker_delete && joined_worker->payload) || event.exit.state.rsp != active_fs + worker_stack_top)
                        throw std::runtime_error("invalid_join_return");
                    if (decoder) engine.set_service_stop(event.thread, 0);
                    worker_allocations.clear();
                    active_fs = caller.fs;
                    event = resume_join(event);
                    if (event.exit.reason != cpu::Reason::stopped) return event;
                    slices.joined(joined_workers, elapsed, cancel, max_ticks, deadline);
                    ++main_services;
                    ++platform_calls;
                    if (slices.dispatches && joined_workers == parked.size())
                        post_join.begin(main_services, elapsed, slices.count);
                    continue;
                }
                pending_boundary = true;
                break;
            }
            if (post_surface_sampler_done && main.post_sampler_uc && main.post_pixel_surface_sync &&
                !post_sampler_uc_origin) {
                if (event.exit.reason != cpu::Reason::stopped || event.thread != main_thread ||
                    event.exit.state.fs != active_fs || event.exit.state.rip != main.post_sampler_uc->profile.call_pc)
                    return event;
                std::optional<PostSamplerUcPin> pin;
                try {
                    const auto allocation = CommandAllocation{command_buffer, command_base, queue_generation,
                                                              pixel_cursor.end, pixel_cursor.table};
                    pin = PostSamplerUcPin::capture(main.post_sampler_uc->profile, event.exit.state,
                        allocation, main.post_pixel_surface_sync->update_frame,
                        main.post_pixel_surface_sync->update_return,
                        stack_word(engine, main.post_sampler_uc->profile.published_root_slot), main.uc_template,
                        [&](uint64_t address) { return stack_word(engine, address); });
                } catch (...) {
                    // Keep the terminal observation and reject an unpinned producer.
                }
                if (pin) {
                    post_sampler_uc_origin = *pin;
                    engine.set_service_stop(event.thread, 0);
                    post_surface_sampler_done.reset();
                    event = dispatch(traps);
                    if (event.exit.reason != cpu::Reason::service) {
                        return event;
                    }
                }
            }
            if (post_surface_sampler_done && !post_sampler_uc_origin) {
                engine.set_service_stop(event.thread, 0);
                post_sampler_copy = compare_post_sampler_copy(post_surface_sampler_done, engine, main, event.exit,
                    {command_buffer, command_base, queue_generation, pixel_cursor.end, pixel_cursor.table},
                    context, published_context, config, published_draws.config, cancel,
                    [&](uint64_t a) { return stack_word(engine, a); },
                    [&] {
                        const auto binding = startup.targets.find(event.exit.trap_pc);
                        return binding != startup.targets.end() &&
                               services::memcpy_binding(*binding->second, event.exit.trap_pc);
                        },
                        [&](uint64_t ret) {
                            return direct_call_return_target(init, ret,
                                [&](uint64_t at, auto& bytes) { engine.read(at, bytes); });
                    });
                return event;
            }
            if (completed_post_pixel_sync && event.exit.reason != cpu::Reason::service)
                return event;
            if (decoder && event.exit.reason == cpu::Reason::stopped && event.exit.state.rip == decoder->entry) {
                const auto r = event.exit.state;
                if (event.thread != joined_worker->thread || sample != main.sample_upload.begin() ||
                    elapsed >= max_ticks) throw std::runtime_error("invalid_worker_decoder");
                const auto result = stream.invoke(engine, *decoder, r, active_fs, heap, sample_address,
                                                  sample_size, direct_memory, cancel, deadline);
                engine.service_ret(event.thread, decoder->entry, r.rsp, decoder->ret, result);
                event = dispatch({}, decoder->caller);
                if (event.exit.reason != cpu::Reason::stopped) return event;
                const auto& after = event.exit.state;
                if (event.thread != joined_worker->thread || after.rip != decoder->caller ||
                    after.rsp != r.rsp + 8 || after.fs != active_fs || after.rax != result)
                    throw std::runtime_error("invalid_decoder_return");
                if (stream.index() == 4) {
                    decoded.record(sample_address, r.rcx * 2, result);
                    ++decoded_streams;
                }
                if (!stream.index()) sample_address = sample_size = 0;
                stream.returned();
                engine.set_service_stop(event.thread, main.decoder->at(stream.index()).entry);
                continue;
            }
            auto diagnose_sampler = [&](std::optional<PostPixelSurfaceSync::Completion>& pending) {
                sampler_handoff = compare_sampler_handoff(pending, engine, main, init, event.exit,
                    {command_buffer, command_base, queue_generation, pixel_cursor.end, pixel_cursor.table},
                    context, published_context, cancel, [&](uint64_t a) { return stack_word(engine, a); },
                    [&](uint64_t address, auto& bytes) { engine.read(address, bytes); },
                    [&](uint64_t a) { return sampler_owner_index(engine, a); });
            };
            if (event.exit.reason != cpu::Reason::service || event.exit.state.fs != active_fs ||
                event.exit.state.rsp >= regs.rsp ||
                ((completed_post_pixel_sync || (sampler_sync && sampler_sync->pending())) &&
                 !startup.targets.contains(event.exit.trap_pc))) {
                if (completed_post_pixel_sync) diagnose_sampler(completed_post_pixel_sync);
                return event;
            }
            const auto import = dynamic_imports.find(event.exit.trap_pc);
            const auto& binding = import != dynamic_imports.end() ? *import->second.binding :
                                  *startup.targets.at(event.exit.trap_pc);
            if (on_dcb && startup.graphics && event.exit.trap_pc == startup.graphics->trap_pc) {
                const auto before = event.exit.state;
                const auto ret = stack_word(engine, before.rsp);
                std::array<uint8_t, 2> stub{};
                if (event.thread != main_thread || joined_worker || !dynamic_agc ||
                    !dynamic_agc_state.capture_active() || !submit_dcb_binding(binding, event.exit.trap_pc) ||
                    ret != startup.graphics->return_pc || (before.rsp & 15) != 8 ||
                    engine.memory().read(event.exit.trap_pc, stub) != cpu::CopyResult::ok ||
                    stub != std::array<uint8_t, 2>{0xcc, 0xc3} || returned_dcbs == UINT32_MAX)
                    throw std::runtime_error("invalid_live_submit_call");
                if (cancel.stop_requested() || elapsed == max_ticks ||
                    deadline_expired()) {
                    event = dispatch();
                    return event;
                }
                const auto started = std::chrono::steady_clock::now();
                if (draw_timeline) draw_timeline->submit();
                submitted_counter = counter.read(services::GuestClock::steady_at(started));
                profile.frame(returned_dcbs + 1);
#ifdef PS5_ARM_NATIVE_SERVICES
                if (native_scalars && measured_engine_time && cpu::arm_native_service_timing(engine)) {
                    std::fprintf(stderr, "ARM_COMPILED_SCALAR frame=%u calls=%u pending=%u\n",
                                 returned_dcbs + 1, native_scalars->completed, native_scalars->pending);
                    native_scalars->completed = native_scalars->pending = 0;
                }
#endif
#ifdef PS5_ARM_SERVICE_PROBE
                service_probe.frame(returned_dcbs + 1);
                service_shadow.frame(returned_dcbs + 1);
#endif
                if (!on_dcb(event, returned_dcbs + 1)) return event;
                const auto completed = std::chrono::steady_clock::now();
                submission_backend_us += std::chrono::duration_cast<std::chrono::microseconds>(completed - started).count();
                if (cancel.stop_requested()) {
                    engine.cancel();
                    event.exit.reason = cpu::Reason::cancelled;
                    event.exit.detail = "cancelled";
                    return event;
                }
                // A verified submission starts a new slice. Pending GPU writes stay fenced.
                // Keep the cumulative accounting, guest clock and context.
                renew_frame_budget(completed, returned_dcbs + 1);
                engine.set_rax(event.thread, 0);
                last_state.rax = 0;
                event = dispatch({}, ret);
                if (event.exit.reason != cpu::Reason::stopped) return event;
                const auto& after = event.exit.state;
                if (after.rip != ret || after.rsp != before.rsp + 8 ||
                    after.fs != before.fs || after.rax)
                    throw std::runtime_error("invalid_live_submit_return");
                ++returned_dcbs;
                if (stop_after_dcb_return && stop_after_dcb_return(returned_dcbs)) {
                    event.exit.detail = "live_frame_limit";
                    return event;
                }
                continue;
            }
            if (startup.agc_suspend_point && event.exit.trap_pc == startup.agc_suspend_point->trap_pc) {
                const auto [pc, ret, thunk] = *startup.agc_suspend_point;
                if (event.thread != main_thread || joined_worker || !on_dcb || continuing_sampler_block_frame ||
                    returned_dcbs != suspended_dcbs + 1)
                    throw std::runtime_error("invalid_agc_suspend_order");
                pending_boundary = true;
                const PlatformCall suspend{Service::reset_queue, pc, ret, event.exit.state.rsp, 0};
                // AnyPS5 enqueues an empty driver boundary to drain deferred
                // work and reset graphics before the next submission. The
                // engine drains fenced writes on access or before that submission.
                if (!platform_call(suspend, agc_suspend_point_binding, [&](const auto&) { return 0; },
                                   "invalid_agc_suspend_call", "invalid_agc_suspend_return", thunk)) return event;
                ++suspended_dcbs;
                copied_pad_history = false;
                pending_save_lookup.reset();
                ++platform_calls;
                dynamic_agc_state.reset();
                if (draw_timeline) draw_timeline->reset();
                dynamic_agc_active = false;
                dynamic_scratch.reset();
                frame_site = main.frame_calls.begin();
                continue;
            }
            if (const auto& mount = main.continuing_save_mount;
                suspended_dcbs && mount && event.exit.trap_pc == mount->trap_pc) {
                const auto& before = event.exit.state;
                const auto bias = main.topology_bias;
                if (event.thread != main_thread || joined_worker || !returned_user || *returned_user != 1 || !main.continuation ||
                    returned_dcbs != suspended_dcbs || lookup != launch_calls.end() ||
                    !continuation_stack_contains(*main.continuation, before.rsp, 0x168) ||
                    before.rbp != before.rsp + 0x158)
                    throw std::runtime_error("invalid_continuing_save_frame");
                const auto parent = stack_word(engine, before.rbp + 8);
                uint32_t mode;
                if (parent == bias + 0x1dd8c) mode = 1;
                else if (parent == bias + 0x1e155 || parent == bias + 0x1e278 ||
                         parent == bias + 0x1e367) mode = 32;
                else throw std::runtime_error("unrecognised_continuing_save_caller");
                if (direct_call_return_target(init, parent, [&](uint64_t at, auto& bytes) {
                        engine.read(at, bytes);
                    }) != bias + 0x1de30)
                    throw std::runtime_error("invalid_continuing_save_caller");
                std::optional<std::array<PlatformCall, 2>> following_lookup;
                if (main.continuing_save_lookup && parent == bias + 0x1e278) {
                    following_lookup = rebase_save_lookup(*main.continuing_save_lookup, mount->rsp,
                        before.rsp, stack_word(engine, before.rbp), *main.continuation);
                    if (!following_lookup) throw std::runtime_error("invalid_continuing_save_lookup_frame");
                }
                auto call = *mount;
                call.rsp = before.rsp;
                pending_boundary = true;
                if (!platform_call(call, services::save_mount_binding, [&](const auto& args) {
                        if (args.rdi != mount->source || args.rsi != mount->output ||
                            stack_word(engine, args.rdi + 8) != mount->source - 40)
                            throw std::runtime_error("invalid_continuing_save_arguments");
                        return saves.continue_mount(engine.memory(), args.rdi, args.rsi,
                                                    save_data_initialized(), mode);
                    }, "invalid_continuing_save_call", "invalid_continuing_save_return")) return event;
                last_continuing_save_mount = {mode, uint32_t(event.exit.state.rax)};
                if (event.exit.state.rax == 0) {
                    save_point = mount->output;
                    formatted_address = 0;
                }
                pending_save_lookup.reset();
                if (following_lookup && saves.active() && save_point == mount->output &&
                    (event.exit.state.rax == 0 || event.exit.state.rax == services::SaveMount::busy)) {
                    pending_save_lookup = following_lookup;
                    formatted_address = 0;
                }
                ++platform_calls;
                continue;
            }
            if (suspended_dcbs && services::save_unmount_binding(binding, event.exit.trap_pc)) {
                const auto sp = event.exit.state.rsp;
                if (event.thread != main_thread || joined_worker || !main.continuation ||
                    returned_dcbs != suspended_dcbs || lookup != launch_calls.end() ||
                    !continuation_stack_contains(*main.continuation, sp, 8))
                    throw std::runtime_error("invalid_continuing_save_unmount_state");
                const PlatformCall call{Service::save_unmount, event.exit.trap_pc, stack_word(engine, sp), sp, save_point};
                pending_boundary = true;
                if (!platform_call(call, services::save_unmount_binding, [&](const auto& args) {
                        if (!save_point || args.rsi != save_point)
                            throw std::runtime_error("invalid_continuing_save_unmount_point");
                        return saves.unmount(engine.memory(), args.rdi, args.rsi, save_data_initialized());
                    }, "invalid_continuing_save_unmount", "invalid_continuing_save_unmount_return")) return event;
                if (!saves.active()) {
                    save_point = formatted_address = 0;
                    pending_save_lookup.reset();
                }
                ++platform_calls;
                continue;
            }
            if (const auto& lookup_sites = pending_save_lookup; lookup_sites &&
                (event.exit.trap_pc == lookup_sites->front().trap_pc ||
                 event.exit.trap_pc == lookup_sites->back().trap_pc)) {
                const auto& [format, stat] = *lookup_sites;
                const auto& before = event.exit.state;
                const auto bias = main.topology_bias;
                const auto parent_frame = stat.rsp + 0xe8;
                if (event.thread != main_thread || joined_worker || !saves.active() ||
                    returned_dcbs != suspended_dcbs || lookup != launch_calls.end())
                    throw std::runtime_error("invalid_continuing_save_lookup");
                pending_boundary = true;
                if (event.exit.trap_pc == format.trap_pc) {
                    const auto parent = bias + 0x1e286;
                    if (formatted_address || before.rsp != format.rsp || before.rbp != format.rsp + 0x18 ||
                        stack_word(engine, before.rbp) != parent_frame ||
                        stack_word(engine, before.rbp + 8) != parent ||
                        direct_call_return_target(init, parent, [&](uint64_t at, auto& bytes) {
                            engine.read(at, bytes);
                        }) != bias + 0x1dc50 || before.r8 != bias + 0x21f332b ||
                        stack_word(engine, bias + 0x226eb88) != before.r8)
                        throw std::runtime_error("invalid_continuing_save_format_frame");
                    if (!platform_call(format, services::snprintf_binding, [&](const auto& args) {
                            return format_save_path(format, args);
                        }, "invalid_continuing_save_format", "invalid_continuing_save_format_return")) return event;
                    retain_save_path(format);
                } else {
                    if (before.rbp != parent_frame || formatted_address != format.output)
                        throw std::runtime_error("invalid_continuing_save_stat_frame");
                    if (!platform_call(stat, services::kernel_stat_binding, [&](const auto& args) {
                            return stat_save_path(stat, args);
                        }, "invalid_continuing_save_stat", "invalid_continuing_save_stat_return")) return event;
                    pending_save_lookup.reset();
                }
                ++platform_calls;
                continue;
            }
            if (const auto handled = continuing_guard_call(binding); handled) {
                if (*handled) continue;
                return event;
            }
            if (const auto handled = continuing_device_call(binding); handled) {
                if (*handled) continue;
                return event;
            }
            // Audio can queue while the next DCB is being recorded. Its
            // ownership follows the retired boundary and the audio call frame.
            if (suspended_dcbs && main.continuation && main.update_upload.size() == 2 &&
                (event.exit.trap_pc == main.update_upload.front().trap_pc ||
                 event.exit.trap_pc == main.update_upload.back().trap_pc)) {
                const auto& before = event.exit.state;
                const auto ret = stack_word(engine, before.rsp);
                const auto& sites = main.update_upload;
                if (ret == sites.front().return_pc || ret == sites.back().return_pc) {
                    if (event.thread != main_thread || joined_worker || returned_dcbs != suspended_dcbs ||
                        joined_workers != parked.size() || lookup != launch_calls.end())
                        throw std::runtime_error("invalid_continuing_sampler_state");
                    const auto& range = *main.continuation;
                    const auto word = [&](uint64_t address) { return stack_word(engine, address); };
                    const auto bias = main.topology_bias;
                    const auto sp = before.rsp;
                    // STOP shares the event wrapper with PLAY, with a distinct
                    // caller and a voice selected from the installed sampler table.
                    if (ret == sites.back().return_pc && sp >= range.stack_begin && sp < range.stack_end &&
                        range.stack_end - sp >= 112 && before.rbp == sp + 56 &&
                        word(before.rbp + 8) == bias + 0x178f3) {
                        const auto parent = word(before.rbp);
                        if (continuing_sampler_block_frame || parent != sp + 104 || (sp & 15) != 8 ||
                            direct_call_return_target(init, bias + 0x178f3,
                                [&](uint64_t at, auto& bytes) { engine.read(at, bytes); }) != bias + 0x173d0)
                            throw std::runtime_error("invalid_continuing_sampler_stop_frame");
                        const auto index = word(parent - 8);
                        if (index >= services::Ngs2::sampler_voices)
                            throw std::runtime_error("invalid_continuing_sampler_stop_voice");
                        const auto slot = bias + 0x2271ce8 + index * sizeof(uint64_t);
                        if (word(parent - 16) != slot || word(slot) != before.rdi || word(sp + 24) != before.rdi)
                            throw std::runtime_error("invalid_continuing_sampler_stop_voice");
                        const PlatformCall stop{Service::voice_run, sites.back().trap_pc, ret, sp, sp + 32,
                                                before.rdi, 1};
                        pending_boundary = true;
                        if (!platform_call(stop, services::ngs2_voice_run_binding, [&](const auto& args) {
                                if (args.rdi != stop.source || args.rsi != stop.output || args.rdx != stop.length)
                                    throw std::runtime_error("invalid_continuing_sampler_stop_arguments");
                                return ngs2.sampler_stop(engine.memory(), args.rdi, args.rsi, args.rdx);
                            }, "invalid_continuing_sampler_stop", "invalid_continuing_sampler_stop_return"))
                            return event;
                        ++platform_calls;
                        continue;
                    }
                    const char* rejection = "invalid_continuing_sampler_frame";
                    const auto call = decoded.select_continuing(sites, event.exit, ret, range.stack_begin,
                        range.stack_end, continuing_sampler_block_frame, ngs2, word, &rejection);
                    const auto wrapper_entry = main.topology_bias +
                        (ret == sites.front().return_pc ? 0x18760u : 0x173d0u);
                    if (!call) throw std::runtime_error(rejection);
                    if (direct_call_return_target(init, call->parent_return,
                            [&](uint64_t at, auto& bytes) { engine.read(at, bytes); }) != wrapper_entry)
                        throw std::runtime_error("invalid_continuing_sampler_frame");
                    pending_boundary = true;
                    if (call->service == Service::sampler_block) {
                        if (!platform_call(*call, services::ngs2_voice_control_binding, [&](const auto& args) {
                                return ngs2.sampler_block(engine.memory(), args.rdi, args.rsi,
                                                         call->options, direct_memory);
                            }, "invalid_continuing_sampler_block", "invalid_continuing_sampler_block_return"))
                            return event;
                        continuing_sampler_block_frame = call->rsp;
                        ++configured;
                    } else {
                        if (!platform_call(*call, services::ngs2_voice_run_binding, [&](const auto& args) {
                                return ngs2.sampler_play(engine.memory(), args.rdi, args.rsi, args.rdx);
                            }, "invalid_continuing_sampler_play", "invalid_continuing_sampler_play_return"))
                            return event;
                        continuing_sampler_block_frame = 0;
                        playing = ngs2.voice_playing(call->source);
                        ++play_count;
                    }
                    decoded.returned(*call);
                    ++platform_calls;
                    continue;
                }
            }
            if (suspended_dcbs && !dynamic_agc_active && frame_site != main.frame_calls.end()) {
                // The preceding DCB has returned. Start from the
                // regular frame-control callers, without first-frame pending
                // shader, copy or resource checks surviving the boundary.
                if (event.thread != main_thread || joined_worker || !returned_user_service)
                    throw std::runtime_error("invalid_post_suspend_thread");
                if (frame_site->service == Service::reset_queue) {
                    const auto ret = stack_word(engine, event.exit.state.rsp);
                    const auto local = next_libc_call(*main.continuation, heap, binding, event.exit, ret,
                                                      main.update_calls);
                    if (local && (local->service == Service::copy || local->service == Service::fill) &&
                        !reserved_register_copy(main, ret)) {
                        pending_boundary = true;
                        const bool clear = local->service == Service::fill;
                        if (!platform_call(*local, clear ? services::memset_binding : services::memcpy_binding,
                            [&](const auto& a) {
                                return clear ? services::guest_memset(engine.memory(), a.rdi, a.rsi, a.rdx)
                                             : services::guest_memcpy(engine.memory(), a.rdi, a.rsi, a.rdx);
                            }, "invalid_post_suspend_dcb_prelude", "invalid_post_suspend_dcb_prelude_return"))
                            return event;
                        ++continued_calls;
                        continue;
                    }
                    const auto next = std::next(frame_site);
                    if (next != main.frame_calls.end() && next->service == Service::set_flip &&
                        next->return_pc == ret && next->trap_pc == event.exit.trap_pc) {
                        std::array<uint8_t, 1> guest_reset_once{};
                        if (engine.memory().read(main.topology_bias + 0x226eb80, guest_reset_once) !=
                                cpu::CopyResult::ok || (guest_reset_once[0] & 1))
                            throw std::runtime_error("invalid_post_suspend_reset_skip");
                        // The guest's one-time RESET_QUEUE site can be
                        // skipped after suspend. Keep the original packets.
                        frame_site = next;
                        command_buffer = frame_site->output;
                    }
                }
                const bool copying_pad_history = frame_site->service == Service::pad_read &&
                                                 main.pad_history_copy && !copied_pad_history;
                const auto& call = copying_pad_history ? *main.pad_history_copy : *frame_site;
                if (event.thread != main_thread || joined_worker || !returned_user_service ||
                    event.exit.trap_pc != call.trap_pc ||
                    !matches_frame_call(call, stack_word(engine, event.exit.state.rsp),
                                        event.exit.state.rsp, launch_calls.begin(), lookup))
                    throw std::runtime_error("unexpected_post_suspend_service");
                pending_boundary = true;
                auto run = [&](auto matches, auto invoke, const PlatformCall* queue = nullptr) {
                    return platform_call(call, matches, invoke, "invalid_post_suspend_call",
                                         "invalid_post_suspend_return", 0, false, nullptr, queue);
                };
                switch (call.service) {
                case Service::counter_read:
                    if (!run(services::counter_binding, [&](const auto& args) {
                        const auto sample = invoke_registered(args);
                        next_frame_counter_delta = sample - submitted_counter;
                        return sample;
                    })) return event;
                    break;
                case Service::copy:
                    if (!run(services::memcpy_binding, [&](const auto& args) {
                        if (args.rdi != call.output || args.rsi != call.source || args.rdx != call.length)
                            throw std::runtime_error("invalid_post_suspend_pad_history");
                        return services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
                    })) return event;
                    copied_pad_history = true;
                    break;
                case Service::pad_read:
                    if (!run(services::pad_read_binding, [&](const auto& args) {
                        if (!returned_pad || args.rdi != *returned_pad || args.rsi != call.output ||
                            args.rdx != call.length) throw std::runtime_error("invalid_post_suspend_pad");
                        return pad.read(engine.memory(), args.rdi, args.rsi, args.rdx);
                    })) return event;
                    break;
                case Service::pad_info:
                    if (!run(services::pad_controller_information_binding, [&](const auto& args) {
                        if (args.rsi != call.output) throw std::runtime_error("invalid_post_suspend_pad_info");
                        return pad.controller_information(engine.memory(), args.rdi, args.rsi);
                    })) return event;
                    break;
                case Service::dialog_update:
                    if (!run(services::save_dialog_update_binding, [&](const auto&) {
                        return dialogs.update_save_dialog();
                    })) return event;
                    break;
                case Service::reset_queue:
                    if (!run(reset_queue_binding, [&](const auto& args) {
                        std::array<uint8_t, 4> state{};
                        if (!agc.initialized() || args.rdi != call.output || args.rsi != 0x3ff ||
                            args.rax != call.source || engine.memory().read(call.source, state) != cpu::CopyResult::ok ||
                            args.rdx != std::bit_cast<uint32_t>(state))
                            throw std::runtime_error("invalid_post_suspend_reset");
                        return agc_reset_queue(engine, args);
                    }, &call)) return event;
                    command_buffer = call.output;
                    command_base = event.exit.state.rax;
                    dynamic_agc_state.reset();
                    if (draw_timeline) draw_timeline->reset();
                    dynamic_scratch.reset();
                    break;
                case Service::set_flip:
                    if (!run(set_flip_binding, [&](const auto& args) {
                        const auto* registered = video_registration();
                        if (!agc.initialized() || args.rdi != command_buffer || !registered ||
                            args.rsi != registered->handle || !registered->contains(args.rdx) ||
                            args.rcx != 1 || args.r8) throw std::runtime_error("invalid_post_suspend_flip");
                        return agc_set_flip(engine, args);
                    }, &call)) return event;
                    // Fresh DCB ownership begins with the actual reset and
                    // flip packets. Every later list/draw is recorded from the
                    // ABI-level calls instead of reusing the first frame.
                    dynamic_agc_state.activate_capture(engine, command_buffer);
                    if (draw_timeline) draw_timeline->activate(*dynamic_agc_state.baseline());
                    dynamic_agc_active = true;
                    break;
                default:
                    throw std::runtime_error("unexpected_post_suspend_service");
                }
                ++platform_calls;
                if (!copying_pad_history) ++frame_site;
                continue;
            }
            if (import != dynamic_imports.end()) {
                if (const auto handled = dynamic_agc_call(import->second); handled) {
                    if (!*handled) return event;
                    if (fast_service_ret && runnable.size() == 1 && suspended_dcbs && returned_dcbs == suspended_dcbs &&
                        waits.waiting.empty() && !pending_save_lookup &&
                        !completed_post_pixel_sync && !post_surface_sampler_done && !post_sampler_tail) {
                        // This iteration already consumed the legacy predecessor
                        // snapshots. Dynamic services do not publish new ones.
                        const auto advance = [&] {
                            uc_pair.begin(cancel);
                            if (cancel.stop_requested()) engine.cancel();
                            NativeScalarCalls* scalar = nullptr;
#ifdef PS5_ARM_NATIVE_SERVICES
                            if (native_scalars && dynamic_agc_active && !joined_worker && active_fs == regs.fs &&
                                runnable.size() == 1 && runnable.front() == main_thread && waits.waiting.empty())
                                scalar = &*native_scalars;
#endif
                            if (service_index) return dispatch({}, main.return_pc, nullptr, &*service_index, scalar);
                            return dispatch(traps, main.return_pc, nullptr, nullptr, scalar);
                        };
                        const auto ordinary = [&]() -> std::optional<bool> {
#ifdef PS5_ARM_NATIVE_SERVICES
                            if (native_scalars && native_scalars->request.pending_ret) {
                                // The scalar result is already live at C3. Resume only
                                // the guest RET, with the ordinary checked stop.
                                const auto ret = std::exchange(native_scalars->request.pending_ret, 0);
                                if (event.exit.reason != cpu::Reason::stopped) return false;
                                const auto before = event.exit.state;
                                if (!finish_platform_return(ret, before, before.rax,
                                                            "invalid_live_scalar_return", nullptr)) return false;
                                ++continued_calls;
                                return true;
                            }
#endif
                            if (event.exit.reason != cpu::Reason::service || event.thread != main_thread ||
                                event.exit.state.fs != active_fs || event.exit.state.rsp >= regs.rsp)
                                return std::nullopt;
                            if (service_index) {
                                const auto* selected = service_index->ordinary();
                                if (!selected) return std::nullopt;
                                auto handled = dynamic_agc_call(*selected);
                                if (trace_index && handled && *handled) {
                                    std::fprintf(stderr, "SERVICE_INDEX_ACTIVE\n");
                                    trace_index = false;
                                }
                                return handled;
                            }
                            const auto next_import = dynamic_imports.find(event.exit.trap_pc);
                            if (next_import == dynamic_imports.end() || !next_import->second.ordinary)
                                return std::nullopt;
                            return dynamic_agc_call(next_import->second);
                        };
#ifdef PS5_ARM_SERVICE_PROBE
                        service_probe.draining = true;
#endif
                        if (!drain_dynamic_services(event, pending_boundary, advance, ordinary)) return event;
#ifdef PS5_ARM_SERVICE_PROBE
                        service_probe.draining = false;
#endif
                        uc_checkpoint_begun = true;
                    }
                    continue;
                }
            }
            const bool agc_import = binding.required.module && *binding.required.module == "libSceAgc.prx" &&
                                    binding.selected && binding.selected->identity.module &&
                                    *binding.selected->identity.module == "libSceAgc.prx";
            if (dynamic_agc && dynamic_agc_active && agc_import &&
                (!startup.graphics || event.exit.trap_pc != startup.graphics->trap_pc))
                throw std::runtime_error("unsupported_dynamic_agc_service");
            uint64_t ret{};
            try {
                ret = stack_word(engine, event.exit.state.rsp);
            } catch (...) {
                if (!completed_post_pixel_sync) throw;
                diagnose_sampler(completed_post_pixel_sync);
                return event;
            }
            // The ordered frame prelude has priority. During dynamic recording,
            // ordinary heap calls do not belong to the first-frame graphics sequence.
            if (dynamic_agc && waits.waiting.empty() && event.thread == main_thread &&
                lookup == launch_calls.end() && !pending_save_lookup) {
                const LiveHeapPhase phase{startup.graphics.has_value(), dynamic_agc_active, returned_dcbs,
                                          suspended_dcbs, parked_count, joined_workers};
                if (const auto object = scalar_heap_call(phase, *main.continuation, heap, scalar_objects,
                                                         binding, event.exit, ret)) {
                    if (reserved_register_copy(main, ret) ||
                        !service_call(engine, init, direct_calls, ret, binding.target)) return event;
                    const bool allocate = object->service == Service::operator_new;
                    pending_boundary = true;
                    const auto matches = allocate ? services::operator_new_binding : services::operator_delete_binding;
                    if (!platform_call(*object, matches, invoke_registered,
                                       "invalid_live_heap_call", "invalid_live_heap_return")) return event;
                    if (allocate) {
                        scalar_objects.insert(event.exit.state.rax);
                        last_allocation = event.exit.state.rax;
                        allocation_size = object->length;
                    } else {
                        scalar_objects.erase(object->output);
                        if (last_allocation == object->output) {
                            last_allocation.reset();
                            allocation_size = 0;
                        }
                    }
                    ++continued_calls;
                    if (post_join.joined.slices)
                        post_join.returned(PostJoinTiming::Class::libc, main_services, StatePhase::none, elapsed, slices.count);
                    continue;
                }
            }
            // Once the post-sampler successor is armed, its first return is an
            // exclusive handoff. Do not let an unrelated callback consume the
            // pinned producer before the owned group gets its chance.
            if (post_sampler_primitive && post_sampler_primitive->pending() &&
                (!post_sampler_primitive->selects(prim_index, event.exit.state, event.exit.trap_pc, ret,
                    command_buffer, command_base, queue_generation,
                    [&](uint64_t a) { return stack_word(engine, a); }) ||
                 (!prim_index && !post_sampler_primitive->origin_matches(event.exit.state,
                    [&](uint64_t a) { return stack_word(engine, a); })) || cancel.stop_requested() ||
                 event.thread != main_thread || event.exit.state.fs != active_fs ||
                 !startup.targets.contains(event.exit.trap_pc) ||
                 !startup.targets.at(event.exit.trap_pc)->selected ||
                 startup.targets.at(event.exit.trap_pc)->selected->address != event.exit.trap_pc))
                return event;
            if (post_sampler_writer && post_sampler_writer->pending()) {
                const auto& expected = *post_sampler_writer->current();
                if (!post_sampler_writer->selects(post_sampler_writer->index, event.exit.state,
                        event.exit.trap_pc, ret, command_buffer, command_base, queue_generation,
                        pixel_cursor.end, pixel_cursor.table, cancel.stop_requested(),
                        [&](uint64_t a) { return stack_word(engine, a); }) ||
                    !post_sampler_writer->owner_matches(post_sampler_writer->profile,
                        post_sampler_writer->calls.front().rsp, main.topology_bias,
                        [&](uint64_t a) { return stack_word(engine, a); }) ||
                    !binding.selected || binding.selected->address != expected.trap_pc ||
                    event.thread != main_thread || event.exit.state.fs != active_fs)
                    return event;
                next = expected;
                post_sampler_writer_step = true;
            }
            if (post_sampler_uc_origin && main.post_sampler_uc && main.post_pixel_surface_sync) {
                const auto& sites = *main.post_sampler_uc;
                const auto& expected = post_sampler_uc.pending() ? sites.add : sites.copy;
                const auto expected_wrapper_return = post_sampler_uc.pending()
                    ? sites.add_wrapper_return : sites.copy_wrapper_return;
                if (event.thread != main_thread || event.exit.state.fs != active_fs ||
                    event.exit.trap_pc != expected.trap_pc || !binding.selected ||
                    binding.selected->address != expected.trap_pc ||
                    ret != expected.return_pc || !expected.callers ||
                    !post_sampler_uc_origin->matches(sites.profile, event.exit.state,
                        expected_wrapper_return, main.post_pixel_surface_sync->update_return,
                        [&](uint64_t address) { return stack_word(engine, address); }))
                    return event;
                auto owned = expected;
                owned.rsp = event.exit.state.rsp;
                owned.callers = PlatformCall::Callers{
                    event.exit.state.rbp, post_sampler_uc_origin->producer_frame,
                    expected_wrapper_return, sites.profile.intermediary_return};
                owned_post_sampler_uc = owned;
            }
            shader_step = !post_pixel_color && !joined_worker && !upload.active() && shader_upload.accepts(main.shader_upload, event.exit, ret);
            texture = !post_pixel_color && !joined_worker && !shader_step && main.texture && (upload.active() || ret == main.texture->allocate.return_pc);
            if (joined_worker && (event.thread != joined_worker->thread || active_fs != joined_worker->state.fs))
                throw std::runtime_error("invalid_join_worker");
            const auto standalone_sync_ready = [&] {
                return !joined_worker && active_fs == caller.fs && update_active && joined_workers == parked.size() &&
                       lookup == launch_calls.end() && !shader_step && !texture && !successor &&
                       !cycle_sync.active() && !cycle_compute && stream_step == StreamStep::inactive &&
                       pixel_step == PixelStep::inactive && !target_dispatch.packet && !draw_sync.packet &&
                       !next_pass && !pending_context && surface_pass == &main.stream_restore &&
                       pixel_cursor.end == restart_end && surface_cursor.idle();
            };
            if (completed_post_pixel_sync) {
                const CommandAllocation allocation{command_buffer, command_base, queue_generation,
                                                   pixel_cursor.end, pixel_cursor.table};
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                auto read_index = [&](uint64_t a) { return sampler_owner_index(engine, a); };
                auto diagnostic = completed_post_pixel_sync;
                const auto* site = main.post_surface_sampler_sync ? &*main.post_surface_sampler_sync : nullptr;
                const auto* first = site && !site->calls.empty() ? &site->calls.front() : nullptr;
                const auto& args = event.exit.state;
                try {
                    if (first && standalone_sync_ready() && !scratch_ready && !relocated && !acquire_label &&
                        !acquire_builder && !global_pending && !cancel.stop_requested() &&
                        first->service == Service::event_write && first->trap_pc == event.exit.trap_pc &&
                        first->return_pc == ret && first->rsp == args.rsp && first->output == args.rdi &&
                        first->source == 16 && args.rsi == 16 && !args.rdx && first->callers &&
                        first->callers->matches(args, word))
                        post_surface_binding = indexed_sampler_binding(main, command_buffer, word, read_index);
                    if (site && post_surface_binding) {
                        if (!sampler_sync) sampler_sync.emplace();
                        if (sampler_sync->begin(engine, completed_post_pixel_sync, *site,
                                allocation, context, published_context, cancel, true))
                            diagnostic.reset();
                    }
                } catch (...) {
                    // Leave an unreadable candidate at the original terminal trap.
                }
                if (diagnostic) {
                    diagnose_sampler(diagnostic);
                    return event;
                }
            }
            if (post_sampler_writer_step) {
                if (!post_sampler_writer || !post_sampler_writer->current() ||
                    !post_sampler_writer->selects(post_sampler_writer->index, event.exit.state,
                        event.exit.trap_pc, ret, command_buffer, command_base, queue_generation,
                        pixel_cursor.end, pixel_cursor.table, cancel.stop_requested(),
                        [&](uint64_t a) { return stack_word(engine, a); }) ||
                    !post_sampler_writer->owner_matches(post_sampler_writer->profile,
                        post_sampler_writer->calls.front().rsp, main.topology_bias,
                        [&](uint64_t a) { return stack_word(engine, a); }) ||
                    !binding.selected || binding.selected->address != event.exit.trap_pc ||
                    event.thread != main_thread || event.exit.state.fs != active_fs)
                    return event;
                next = *post_sampler_writer->current();
                if (next->service == Service::copy) {
                    if (!update_active || joined_workers != parked.size() ||
                        lookup != launch_calls.end() || !previous_primitive || !primitive_destination ||
                        !post_sampler_writer->copy_matches(engine, event.exit.state, post_sampler_writer->profile,
                            main.topology_bias, command_buffer, previous_primitive, primitive_destination,
                            pixel_cursor.end, [&](uint64_t a) { return stack_word(engine, a); })) return event;
                    next->source = previous_primitive + 8;
                    next->output = primitive_destination + 8;
                }
                if (post_sampler_writer->index == 2 && !post_sampler_tail) {
                    // Arm only after the writer copy's complete owner/cursor/source
                    // proof has succeeded, while its old inner frame is still live.
                    post_sampler_tail = PostSamplerTail::seed(
                        *post_sampler_writer, restored_sync,
                        {command_buffer, command_base, queue_generation,
                         pixel_cursor.end, pixel_cursor.table}, pixel_cursor.end,
                        post_sampler_writer->calls.front().rsp, main.topology_bias,
                        [&](uint64_t a) { return stack_word(engine, a); });
                }
            } else if (owned_post_sampler_uc) {
                post_sampler_uc_step = true;
                next = *owned_post_sampler_uc;
            } else if (sampler_sync && sampler_sync->pending()) {
                const auto* op = sampler_sync->select(*main.post_surface_sampler_sync, event.exit.trap_pc,
                                                     ret, event.exit.state.rsp);
                if (!standalone_sync_ready() || !op || cancel.stop_requested()) return event;
                post_surface_sampler_step = true;
                next = *op;
            } else if (post_pixel_color) {
                auto word = [&](uint64_t at) { return stack_word(engine, at); };
                const auto registered = select_update_callback(main, ret, event.exit.state.rsp, word);
                if (registered == main.update_calls.end() || registered->trap_pc != event.exit.trap_pc ||
                    !successor->registered_color_call(main, *registered) ||
                    !registered->callers->matches(event.exit.state, word)) return event;
                next = *registered;
            } else if (sync_predecessor && sync_predecessor->pending()) {
                const auto* surface_sync = sync_predecessor->select(main, event.exit.trap_pc, ret, event.exit.state.rsp);
                if (!standalone_sync_ready() || !surface_sync ||
                    (sync_predecessor->first() && (scratch_ready || relocated || acquire_label || acquire_builder || global_pending)))
                    return event;
                post_pixel_sync_step = true;
                next = *surface_sync;
            } else if (!texture && !shader_step && sample != main.sample_upload.end() && ret == sample->return_pc) {
                const auto& r = event.exit.state;

                sample_step = true;
                next = *sample;
                if (joined_worker) {
                    // The worker uses the same allocator with its own stack.
                    // The lock pointer and label format remain image-relative.
                    const auto parent_lock = main.sample_upload.front().rsp;
                    const auto depth = main.worker_lock_depth;
                    if (!depth || depth > 0x40000 || sample->rsp > parent_lock ||
                        parent_lock - sample->rsp > 0x40000 - depth ||
                        sample->service == Service::sampler_block || sample->service == Service::sampler_play)
                        return event;
                    const auto worker_lock = active_fs + worker_stack_top - depth;
                    next->rsp = worker_lock - (parent_lock - sample->rsp);
                    if (sample->service != Service::mutex_lock && sample->service != Service::mutex_unlock)
                        next->output = next->rsp + (sample->output - sample->rsp);
                    if (sample->service == Service::cpu_map)
                        next->options = next->rsp + (sample->options - sample->rsp);
                }
                if (r.rsp != next->rsp) return event;
                if (sample->service == Service::direct_allocate) {
                    if (!sample->source || !r.rdi || r.rdi > services::DirectMemory::capacity ||
                        r.rdi % sample->source || r.rsi != sample->source) return event;
                    next->length = r.rdi;
                } else if (sample->service == Service::cpu_map) {
                    next->length = sample_size;
                } else if (sample->service == Service::sampler_block || sample->service == Service::sampler_play) {
                    next->source += sample_index;
                    if (r.rdi != next->source || !ngs2.sampler_ready(r.rdi)) return event;
                    if (sample->service == Service::sampler_block &&
                        stack_word(engine, sample->output + 8) != sample_address) return event;
                }
            } else if (joined_worker) {
                const auto& ranges = *main.continuation;
                LibcContinuation worker{ranges.image_begin, ranges.image_end,
                                        active_fs + worker_stack_offset, active_fs + worker_stack_top - 8, ranges.temporary_begin};
                next = next_libc_call(worker, heap, binding, event.exit, ret, main.update_calls);
                const auto& r = event.exit.state;
                if (main.worker_delete && ret == main.worker_delete->return_pc) {
                    next = *main.worker_delete;
                    next->rsp = active_fs + worker_stack_top - next->rsp;
                    next->output = joined_worker->payload;
                    if (stream.active() || !next->output || r.rdi != next->output || r.rsp != next->rsp ||
                        r.rbp != r.rsp + 40 || stack_word(engine, r.rbp - 24) != r.rdi ||
                        !heap.owns(r.rdi, 16)) return event;
                } else if (main.worker_sort && ret == main.worker_sort->return_pc) {
                    const auto after = worker_allocations.upper_bound(r.rdi);
                    if (after == worker_allocations.begin() || !r.rsi || r.rsi > 4096 || r.rdx != 4 ||
                        r.rcx != main.worker_sort->source || r.rsp < worker.stack_begin || r.rsp >= worker.stack_end ||
                        !heap.contains(r.rdi, r.rsi * 4) ||
                        !heap.contains(*std::prev(after), r.rdi - *std::prev(after) + r.rsi * 4)) return event;
                    next = *main.worker_sort;
                    next->rsp = r.rsp;
                } else if (main.stack_sort && ret == main.stack_sort->return_pc) {
                    if (r.rsp < worker.stack_begin || r.rsp >= worker.stack_end ||
                        r.rdi < r.rsp + 8 || r.rdi >= worker.stack_end || r.rbp != r.rdi + 0x3f0 ||
                        !r.rsi || r.rsi > (0x3f0 - 8) / 4 || r.rsi > (worker.stack_end - r.rdi) / 4 ||
                        r.rdx != 4 || r.rcx != main.stack_sort->source) return event;
                    next = *main.stack_sort;
                    next->rsp = r.rsp;
                }
                if (!next || (next->service != Service::copy && next->service != Service::fill &&
                              next->service != Service::memcmp && next->service != Service::sort_u32 &&
                              next->service != Service::scalar_math && next->service != Service::ldexp &&
                              next->service != Service::allocate && next->service != Service::thread_id &&
                              next->service != Service::operator_delete &&
                              !(next->service == Service::deallocate &&
                                (!next->output || worker_allocations.contains(next->output)))))
                    return event;
            } else if (embedded != main.embedded_shaders.end() && ret == embedded->return_pc) {
                if (!update_active || joined_workers != parked.size() || lookup != launch_calls.end() ||
                    embedded->rsp != event.exit.state.rsp || embedded->service != Service::embedded_shader)
                    return event;
                next = *embedded;
            } else if (shader_step) {
                if (!shader_upload.active()) {
                    if (!main.shader_image_slot || !shader_upload.begin(engine.memory(), *main.continuation,
                                                                        stack_word(engine, main.shader_image_slot)))
                        return event;
                }
                next = shader_upload.select(main.shader_upload, event.exit, ret);
            } else if (upload.awaiting_view() && ret != sites->registration->view_owner.return_pc) {
                // The guest prepares its view descriptor between registrations.
                // Keep the mapping pinned while normal libc validation runs.
                texture = false;
                next = next_libc_call(*main.continuation, heap, binding, event.exit, ret, main.update_calls);
                if (!next || (next->service != Service::fill && next->service != Service::copy)) return event;
            } else if (texture) {
                sites = &upload.layout(main, event.exit.state.rsp);
                if (sites->registration ? last_allocation.has_value() :
                    (!last_allocation || *last_allocation < main.continuation->temporary_begin)) return event;
                next = upload.dispatch(*sites, engine, heap, direct_memory,
                                       last_allocation.value_or(0), allocation_size, event.exit, ret, cancel, deadline);
            } else if (post_sampler_tail && post_sampler_tail->pending && post_sampler_tail->phase == 0 && main.tail_copy &&
                       ret == main.tail_copy->return_pc) {
                const auto& args = event.exit.state;
                const auto destination = post_sampler_tail->destination;
                VertexDescriptors live_descriptor{};
                if (!update_active || !surface_pass || !following_primitive ||
                    joined_workers != parked.size() || lookup != launch_calls.end() ||
                    !drawn_vertices || !restored_sync.retained(engine, command_base) ||
                    !valid_command_buffer(engine, command_buffer, command_base, tail_cursor, true, destination) ||
                    !post_sampler_tail->matches(args, command_buffer, queue_generation, tail_cursor,
                        destination, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    engine.memory().read(args.rsi, live_descriptor) != cpu::CopyResult::ok ||
                    live_descriptor != *drawn_vertices)
                    return event;
                next = *main.tail_copy;
                next->rsp = post_sampler_tail->writer + 64;
                next->source = post_sampler_tail->source;
                next->output = destination;
                post_sampler_tail_step = true;
            } else if (const auto& tail = main.tail_copy; tail && ret == tail->return_pc) {
                if (!update_active || surface_pass || joined_workers != parked.size() ||
                    lookup != launch_calls.end() || !drawn_vertices || tail->length != 512) return event;
                next = *tail;
                if (direct_tail.writer) {
                    if (!following_primitive || context.table != command_base + direct_tail.register_table() ||
                        !direct_tail.matches(engine, event.exit.state, main.topology_bias, command_buffer,
                                             command_base, tail_cursor, main.nested_surface.storage, *drawn_vertices))
                        return event;
                    next->rsp = direct_tail.writer + 64;
                    next->source = command_base + direct_tail.source_slot();
                    next->output = command_base + direct_tail.destination_slot();
                } else if (tail->rsp != event.exit.state.rsp ||
                           !valid_tail_copy(engine, event.exit.state, main.topology_bias, command_buffer,
                                            command_base, tail_cursor, *drawn_vertices, following_primitive,
                                            restored_primitive ? input_sync.tail : 0)) return event;
                else if (restored_primitive) {
                    next->source = input_sync.tail;
                    next->output = input_sync.tail - tail->length;
                } else if (following_primitive) {
                    next->source = tail->output;
                    next->output = tail->output - tail->length;
                }
            } else if (const auto& site = main.primitive_copy; site && ret == site->return_pc &&
                       nested_sample == SampleStep::copy) {
                const auto& args = event.exit.state;
                if (!update_active || surface_pass || joined_workers != parked.size() ||
                    lookup != launch_calls.end() || !nested_target) return event;
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                next = *site;
                next->rsp = args.rsp;
                if (static_dispatch.packet) {
                    if (outer_sample || nested_target != &main.after_static || args.rsp != nested_target->sp ||
                        !main.samplers.matches(main.topology_bias, command_buffer, *nested_target, word, static_dispatch.sampler, true) ||
                        !static_dispatch.writer_matches(engine, command_buffer, command_base, pixel_cursor.end,
                                                        pixel_cursor.table, static_copy.destination) ||
                        !static_copy.matches(engine, args, pixel_cursor.end, word)) return event;
                    next->source = static_copy.source + 8;
                    next->output = static_copy.destination + 8;
                    next->length = static_copy.data.size();
                } else if (nested_target == &main.after_inputs) {
                    if (!valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, true, pixel_cursor.table) ||
                        !input_copy.matches(engine, args, main.topology_bias, command_buffer, *nested_target,
                                            pixel_cursor.end, word, outer_sample)) return event;
                    next->source = input_copy.source + 8;
                    next->output = input_copy.destination + 8;
                    next->length = input_copy.data.size();
                } else {
                    if (!valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, true, pixel_cursor.table) ||
                        !sample_copy.matches(engine, args, main.topology_bias, command_buffer, *nested_target,
                                             pixel_cursor.end, word, outer_sample)) return event;
                    next->source = sample_copy.source + 8;
                    next->output = sample_copy.destination + 8;
                    next->length = sample_copy.data.size();
                }
            } else if (const auto& copy = main.primitive_copy; copy && ret == copy->return_pc) {
                if (!update_active || surface_pass || joined_workers != parked.size() ||
                    lookup != launch_calls.end() ||
                    (direct_writer_sp ? direct_writer_sp + 32 : copy->rsp) != event.exit.state.rsp ||
                    !valid_command_buffer(engine, command_buffer, command_base, primitive_destination + 56, true,
                                          restored_primitive ? input_sync.tail : 0) ||
                    ((nested_target == &main.sampled_surface || nested_target == &main.post_clear_surface ||
                      nested_target == &main.after_static || restored_primitive) &&
                     !prior_primitive.matches(engine, previous_primitive + 8)) ||
                    !valid_primitive_copy(engine, event.exit.state, main.topology_bias, main.nested_surface.storage,
                                          command_buffer, previous_primitive, primitive_destination, following_primitive,
                                          direct_writer_sp != 0, nested_target != &main.nested_surface
                                              ? nested_target : nullptr, nested_profile().selector, outer_writer, restored_primitive)) return event;
                next = *copy;
                if (direct_writer_sp) next->rsp = direct_writer_sp + 32;
                next->source = previous_primitive + 8;
                next->output = primitive_destination + 8;
            } else if (post_sampler_tail && post_sampler_tail->pending && post_sampler_tail->phase == 1 &&
                       post_sampler_tail->alternative == PostSamplerTail::Alternative::none &&
                       direct_tail.writer && !direct_tail.outer && views_cursor &&
                       main.vertex_copy && ret == main.vertex_copy->return_pc &&
                       event.exit.state.rsi == main.vertex_copy->source) {
                // The two registered operations share a return PC.  Select exactly
                // one by the complete ABI/source/authorized-destination tuple before
                // constructing `next`; never let the first branch shadow the other.
                const auto& args = event.exit.state;
                const auto& first = *main.vertex_copy;
                const bool common = update_active && !surface_pass &&
                    lookup == launch_calls.end() && drawn_vertices &&
                    restored_sync.retained(engine, command_base) && args.rdx == 32 &&
                    args.rdi == post_sampler_tail->destination;
                const auto selected = common ? post_sampler_tail->select_descriptor(
                    args, first, first, direct_tail.writer, main.topology_bias,
                    [&](uint64_t a) { return stack_word(engine, a); }) :
                    PostSamplerTail::Alternative::none;
                if (selected == PostSamplerTail::Alternative::none) return event;
                VertexDescriptors selected_descriptor{};
                const auto selected_source = first.source;
                if (engine.memory().read(selected_source, selected_descriptor) != cpu::CopyResult::ok ||
                    (selected == PostSamplerTail::Alternative::vertex_copy &&
                     !direct_memory.mapped(first.options, 65536)))
                    return event;
                post_sampler_tail->descriptor_vertices = selected_descriptor;
                post_sampler_tail->descriptor_valid = true;
                if (selected == PostSamplerTail::Alternative::vertex_copy) {
                    post_sampler_tail->descriptor_selected(PostSamplerTail::Alternative::vertex_copy,
                                                            args.rdi);
                    next = first;
                    next->rsp = args.rsp;
                    next->output = args.rdi;
                    next->callers = PlatformCall::Callers{args.rbp, args.rsp + 72,
                        main.topology_bias + 0x1c87c, post_sampler_tail->profile.call_return};
                }
                post_sampler_tail_descriptor_step = true;
            } else if (const auto& first = main.vertex_copy; first && direct_tail.writer && !direct_tail.outer && views_cursor &&
                       ret == first->return_pc) {
                const auto& args = event.exit.state;
                if (!update_active || surface_pass || joined_workers != parked.size() ||
                    lookup != launch_calls.end() || !drawn_vertices || staged_vertices ||
                    !direct_memory.mapped(first->options, 65536) || args.rbp != args.rsp + 40 ||
                    args.rsi != first->source || args.rdi != command_base + direct_tail.destination_slot() || args.rdx != 32 ||
                    stack_word(engine, args.rbp) != args.rsp + 72 ||
                    stack_word(engine, args.rbp + 8) != main.topology_bias + 0x1c87c ||
                    engine.memory().read(first->source, staged_vertices.emplace()) != cpu::CopyResult::ok ||
                    !direct_tail.views(engine, args.rsp, command_buffer, command_base, views_cursor,
                                       main.topology_bias, main.nested_surface.storage, *first, *staged_vertices,
                                       DirectReturn::views)) return event;
                next = *first;
                next->rsp = args.rsp;
                next->output = args.rdi;
                next->callers = PlatformCall::Callers{args.rbp, args.rsp + 72, main.topology_bias + 0x1c87c,
                                                      main.topology_bias + (direct_tail.nested ? 0x261d9f : 0x26273c)};
            } else if (const auto& views = main.stream_views; views && views_cursor && ret == views->return_pc) {
                next = *views;
                if (direct_tail.outer) {
                    next->rsp = direct_tail.writer + 0x70;
                    next->output = command_base + direct_tail.destination_slot();
                } else if (restored_primitive) {
                    next->output = pixel_cursor.table;
                } else if (following_primitive) {
                    if (!main.tail_copy || views->output != main.tail_copy->output ||
                        main.tail_copy->length != 512 || views->output < 512) return event;
                    next->output -= main.tail_copy->length;
                }
                if (!update_active || surface_pass || joined_workers != parked.size() ||
                    lookup != launch_calls.end() || !drawn_vertices || !main.stream_upload ||
                    !direct_memory.mapped(views->options, main.stream_upload->length) ||
                    !valid_stream_views(engine, event.exit.state, *next, *main.stream_upload, command_buffer,
                                        command_base, views_cursor, main.topology_bias, main.nested_surface.storage,
                                        *drawn_vertices, following_primitive, direct_tail.outer ? &direct_tail : nullptr,
                                        restored_primitive ? input_sync.tail : 0)) return event;
                installed_stream = *next;
                if (streamed_vertices || engine.memory().read(views->source, streamed_vertices.emplace()) != cpu::CopyResult::ok)
                    return event;
            } else if (const auto& vertex = main.vertex_copy; vertex && ret == vertex->return_pc) {
                if (!update_active || surface_pass || joined_workers != parked.size() ||
                    lookup != launch_calls.end() || !direct_memory.mapped(vertex->options, 65536) ||
                    !valid_vertex_copy(engine, event.exit.state, *vertex, main.nested_surface,
                                       command_buffer, command_base)) return event;
                if (staged_vertices || engine.memory().read(vertex->source, staged_vertices.emplace()) != cpu::CopyResult::ok)
                    return event;
                next = *vertex;
            } else if (const auto& stream_site = main.stream_upload; stream_site && ret == stream_site->return_pc) {
                if (!update_active || joined_workers != parked.size() || lookup != launch_calls.end()) return event;
                next = stream_copy(*stream_site, main.stream_layout, event.exit, direct_memory, engine);
            } else if (const auto& copy = main.continuation->buffer_copy; copy && ret == copy->return_pc) {
                if (update_active) {
                    if (joined_workers != parked.size() || lookup != launch_calls.end()) return event;
                    for (const auto& buffer : main.update_buffers) {
                        if (buffer.return_pc != ret || buffer.rsp != event.exit.state.rsp) continue;
                        next = buffers.copy(buffer, event.exit, heap, direct_memory, engine, true);
                        if (next) break;
                    }
                } else {
                    next = buffers.copy(*copy, event.exit, heap, direct_memory, engine);
                }
            } else if (sampler != main.sampler_setup.end() && ret == sampler->return_pc) {
                const auto& r = event.exit.state;
                if (sampler_index >= services::Ngs2::sampler_voices || r.rsp > sampler->rsp) return event;
                // Select the stack layout at voice lookup and retain it
                // through both command records and both control records.
                if (sampler == main.sampler_setup.begin()) sampler_depth = sampler->rsp - r.rsp;
                const auto& depths = update_active ? main.update_sampler_depths : main.sampler_depths;
                if (sampler->rsp - r.rsp != sampler_depth ||
                    std::ranges::find(depths, sampler_depth) == depths.end()) return event;
                sampler_step = true;
                next = *sampler;
                next->rsp = r.rsp;
                if (next->service == Service::voice_handle) {
                    next->output += sizeof(uint64_t) * sampler_index;
                    next->source = sampler_index;
                    if (r.rdi != next->length || r.rsi != next->source || r.rdx != next->output) return event;
                } else {
                    if (next->output < sampler_depth) return event;
                    next->output -= sampler_depth;
                    next->source += sampler_index;
                }
            } else if (joined_workers == parked.size() && decoded.accepts(main.decoded_upload, ret)) {
                const auto& sites = update_active ? main.update_upload : main.decoded_upload;
                next = decoded.select(sites, event.exit, ret, ngs2,
                                      [&](uint64_t address) { return stack_word(engine, address); });
                if (update_active && next) {
                    const auto& r = event.exit.state;
                    const auto sp = sites.front().rsp;
                    if (lookup != launch_calls.end() || update_gain_sp != sp + 96 ||
                        r.rdi != update_voice || r.rbp != sp + 88 ||
                        stack_word(engine, sp + 88) != sp + 200 ||
                        stack_word(engine, sp + 96) != next->parent_return)
                        return event;
                }
                decoded_step = true;
            } else if (main.join && ret == main.join->return_pc) {
                next = *main.join;
            } else if (main.pitch && joined_workers == parked.size() && ret == main.pitch->return_pc) {
                const auto& r = event.exit.state;
                next = *main.pitch;
                if (r.rsp != next->rsp || r.rsi != next->output || !ngs2.sampler_ready(r.rdi) ||
                    stack_word(engine, r.rsp + 24) != r.rdi) return event;
                next->source = r.rdi;
            } else if (main.master_gain && joined_workers == parked.size() && ret == main.master_gain->return_pc) {
                const auto& r = event.exit.state;
                next = *main.master_gain;
                if (r.rsp != next->rsp || r.rsi != next->output || r.rdi < next->source ||
                    r.rdi - next->source >= next->length || stack_word(engine, r.rsp + 24) != r.rdi ||
                    stack_word(engine, r.rsi) != 0x3000000400000010ull) return event;
                next->source = r.rdi;
            } else if (update_active && main.prim_update.size() == 4 && joined_workers == parked.size() &&
                       lookup == launch_calls.end() && (prim_index || ret == main.prim_update.front().return_pc ||
                       (post_sampler_primitive && post_sampler_primitive->pending() &&
                        ret == post_sampler_primitive->calls.front().return_pc))) {
                const bool owned_candidate = !prim_index && post_sampler_primitive &&
                    post_sampler_primitive->pending() &&
                    ret == post_sampler_primitive->calls.front().return_pc;
                if (owned_candidate) {
                    if (!post_sampler_primitive->selects(prim_index, event.exit.state, event.exit.trap_pc, ret, command_buffer,
                        command_base, queue_generation, [&](uint64_t a) { return stack_word(engine, a); }))
                        return event;
                    prim_group = &post_sampler_primitive->calls;
                } else if (!prim_index) prim_group = StreamTopology::entry(main, event.exit.state.rsp, successor);
                if (!prim_group) return event;
                stream_primitive = prim_group == &main.stream_topology_prim;
                auto op = (*prim_group)[prim_index];
                if (line_list() && prim_group == &main.topology_update && op.callers) {
                    auto& caller = *op.callers;
                    (op.service == Service::prim ? caller.resume : caller.parent_resume) =
                        main.topology_bias + 0x1c826;
                }
                const auto sp = prim_group->front().rsp;
                const bool owned_primitive = post_sampler_primitive &&
                    prim_group == &post_sampler_primitive->calls;
                if (owned_primitive && (post_sampler_primitive->index != prim_index ||
                    post_sampler_primitive->generation != queue_generation ||
                    cancel.stop_requested() ||
                    post_sampler_primitive->pin.origin.allocation.descriptor != command_buffer ||
                    post_sampler_primitive->pin.origin.allocation.base != command_base ||
                    post_sampler_primitive->pin.origin.allocation.end != pixel_cursor.end ||
                    post_sampler_primitive->pin.origin.allocation.tail != pixel_cursor.table)) return event;
                if (ret != op.return_pc || event.exit.state.rsp != op.rsp || !op.callers ||
                    !op.callers->matches(event.exit.state, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    command_buffer != prim_group->front().output) return event;
                if (stream_primitive) {
                    if (!successor || successor->phase != StreamTopology::Phase::primitive ||
                        cancel.stop_requested() || stream_step != StreamStep::inactive ||
                        surface_pass != &main.stream_restore || next_pass || pending_context ||
                        pixel_cursor.end != restart_end ||
                        !successor->matches(engine, main, op, nested_target, command_buffer, command_base,
                                            pixel_cursor, context, shader_list, config, published_draws,
                                            [&](uint64_t a) { return stack_word(engine, a); })) return event;
                    if (successor->pixel) pixel_bind.select(engine.memory(), shaders, main.stream_rebind.front().source);
                } else if (owned_primitive) {
                    const auto expected_service = std::array{Service::interpolant, Service::prim,
                        Service::cx_copy, Service::cx_add}[prim_index];
                    const auto expected_parent = prim_index == 1
                        ? post_sampler_primitive->pin.intermediary_frame
                        : post_sampler_primitive->pin.producer_frame;
                    if (!post_sampler_primitive->service_matches(prim_index, expected_service) ||
                        op.callers->parent != expected_parent ||
                        (prim_index >= 2 && op.source != op.rsp + 0x168)) return event;
                    if (command_buffer != prim_group->front().output ||
                        !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false,
                                              pixel_cursor.table) ||
                        context.pending != post_sampler_primitive->expects_context_pending() ||
                        shader_list.pending || config.pending ||
                        !published_draws.lists_retained(engine)) return event;
                } else if (prim_group == topology_group(sp)) {
                    if (!topology_owner(sp, prim_group)) return event;
                } else if (stack_word(engine, sp + 0x1a8) != sp + 0x1f8 ||
                           stack_word(engine, sp + 0x200) != main.context_return ||
                           stack_word(engine, sp + 0x1d0) != command_buffer)
                    return event;
                if (active_context() && (prim_group == &main.prim_update ||
                    (prim_group == &main.stream_prim && !continuing_restore)) &&
                    !active_context()->matches(sp + 0x140, main.context_return, main.nested_surface.storage,
                        command_buffer, [&](uint64_t a) { return stack_word(engine, a); })) return event;
                if (prim_group == &main.nested_prim &&
                    (surface_pass || sp > UINT64_MAX - 0x140 ||
                     !nested_profile().matches(sp + 0x140, *nested_target, command_buffer,
                        [&](uint64_t a) { return stack_word(engine, a); }))) return event;
                next = op;
                prim_step = true;
            } else if (auto bind = std::ranges::find_if(rebind_calls, [&](const auto& site) {
                           return site.return_pc == ret && site.rsp == event.exit.state.rsp && site.callers &&
                                  site.callers->matches(event.exit.state, [&](uint64_t a) { return stack_word(engine, a); });
                       }); bind != rebind_calls.end() && update_active && lookup == launch_calls.end() &&
                           joined_workers == parked.size()) {
                rebind_site = bind - rebind_calls.begin();
                if (!rebind.accepts(rebind_site, bind->service, bind->output)) return event;
                compute_rebind = successor && successor->compute_input && surface_pass == &main.stream_restore;
                if (compute_rebind) {
                    if (cancel.stop_requested() || next_pass || pending_context || stream_step != StreamStep::inactive ||
                        pixel_cursor.end != restart_end || !successor->select_rebind(main, rebind, rebind_site) ||
                        !successor->matches(engine, main, *bind, nested_target, command_buffer, command_base,
                                            pixel_cursor, context, shader_list, config, published_draws,
                                            [&](uint64_t a) { return stack_word(engine, a); })) return event;
                } else if (surface_pass == &main.stream_restore &&
                    (published_context.list.packet != context.packet || published_context.list.count != context.count ||
                     (!rebind_site && context.count != 73) || shader_list.drawn || config.drawn ||
                     !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table)))
                    return event;
                const auto group = PixelRebind::group_start(rebind_site);
                const auto sp = rebind_calls[group].rsp;
                const auto pixel = rebind_calls[group].source;
                if (!compute_rebind && active_context() &&
                    !active_context()->matches(sp + 0x110, main.context_return, main.nested_surface.storage,
                        command_buffer, [&](uint64_t a) { return stack_word(engine, a); })) return event;
                const auto& nested = nested_profile();
                if (group && (surface_pass || sp > UINT64_MAX - 0x110 ||
                    !nested.matches(sp + 0x110, *nested_target, command_buffer,
                        [&](uint64_t a) { return stack_word(engine, a); }))) return event;
                if (stack_word(engine, sp + 0x178) != sp + 0x1c8 ||
                    stack_word(engine, sp + 0x1a8) != stack_word(engine, pixel) ||
                    stack_word(engine, sp + 0x1d0) != main.context_return ||
                    (bind->service != Service::cx_copy && bind->service != Service::sh_copy &&
                     bind->output != command_buffer)) return event;
                if ((nested_target == &main.direct_surface || nested_target == &main.after_static) &&
                    group && rebind_site - group >= 5 &&
                    (context.drawn || context.count || context.capacity != 512 ||
                     context.table != mapping_page() ||
                     context.packet + sizeof(indirect::Packet) != restart_end ||
                     !valid_command_buffer(engine, command_buffer, command_base, restart_end, false,
                                           context.table))) return event;
                if (rebind.pending()) pixel_bind.select(engine.memory(), shaders, pixel);
                next = *bind;
                rebind_step = true;
            } else if (direct_tail.outer && stream_cursor) {
                const auto& site = direct_tail.tile && config.drawn ? main.outer_config_restart :
                                   main.outer_config[config.pending != 0];
                if (!update_active || site.return_pc != ret || site.rsp != event.exit.state.rsp)
                    return event;
                next = site;
            } else if (viewport_restart) {
                const auto& site = main.viewport_restart;
                if (!update_active || ret != site.return_pc || event.exit.state.rsp != site.rsp)
                    return event;
                next = site;
            } else if (cycle_compute && (next = cycle_compute->compute_site(main, compute_next, ret, event.exit.state.rsp))) {
                if (!update_active || joined_workers != parked.size() || lookup != launch_calls.end() ||
                    cancel.stop_requested()) return event;
                compute_site = true;
            } else if (cycle_sync.active() || cycle_sync.starts(main, successor, ret, event.exit.state.rsp)) {
                if (!update_active || joined_workers != parked.size() || lookup != launch_calls.end() ||
                    cancel.stop_requested()) return event;
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                if (!cycle_sync.active() && !cycle_sync.begin(main, init, successor, ret, event.exit.state,
                        word, [&](uint64_t a, auto& bytes) { engine.read(a, bytes); })) return event;
                next = cycle_sync.select(ret, event.exit.state.rsp, word);
                if (!next) return event;
                cycle_site = true;
            } else if (stream_step == StreamStep::acquire) {
                if (!update_active || stream_sync_index >= main.stream_surface_sync.size()) return event;
                const auto& site = main.stream_surface_sync[stream_sync_index];
                if (site.return_pc != ret || site.rsp != event.exit.state.rsp) return event;
                next = site;
            } else if (stream_step == StreamStep::viewport) {
                const auto& site = main.stream_viewport[context.pending != 0];
                if (!update_active || site.return_pc != ret || site.rsp != event.exit.state.rsp ||
                    context.count != 45 || context.drawn || !stream_dispatch.packet ||
                    !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table) ||
                    !stream_sync_frame(StreamStep::viewport, main.nested_surface.sp, main.topology_bias, command_buffer,
                        main.nested_surface.storage, [&](uint64_t a) { return stack_word(engine, a); })) return event;
                next = site;
            } else if (viewport_pending) {
                const auto& viewport = main.outer_viewport[context.pending != 0];
                if (!update_active || viewport.return_pc != ret || viewport.rsp != event.exit.state.rsp)
                    return event;
                next = viewport;
                if (tile == gpu::outer_stream_limit)
                    next->parent_return = main.topology_bias + 0x262965;
            } else if (target_dispatch.packet || draw_sync.packet) {
                if (!update_active || target_site == main.outer_sync.end() ||
                    target_site->return_pc != ret || target_site->rsp != event.exit.state.rsp)
                    return event;
                next = *target_site;
                if (draw_sync.packet && final_tile(draw_sync.tile) &&
                    !finish_sync_site(*next, main.topology_bias)) return event;
            } else if (post_sampler_tail && post_sampler_tail->pending &&
                       post_sampler_tail->alternative == PostSamplerTail::Alternative::vertex_copy &&
                       post_sampler_tail->phase == 2 && post_sampler_tail->descriptor_effect &&
                       main.vertex_copy && event.exit.state.rsp == post_sampler_tail->writer + 0x30 &&
                       (ret == main.topology_bias + 0x32612 || ret == main.topology_bias + 0x32622)) {
                if (!update_active || joined_workers != parked.size() || lookup != launch_calls.end() ||
                    event.thread != main_thread || event.exit.state.fs != active_fs || !binding.selected ||
                    binding.selected->address != event.exit.trap_pc)
                    return event;
                const auto service = ret == main.topology_bias + 0x32622 ? Service::uc_add : Service::uc_copy;
                const auto static_rsp = main.vertex_copy->rsp - 0x40 + 0x30;
                const auto rebased = post_sampler_tail->select_config(
                    main.update_calls, service, ret, event.exit.trap_pc, static_rsp,
                    event.exit.state.rsp, main.topology_bias + 0x1c887,
                    [&](uint64_t a) { return stack_word(engine, a); });
                if (!rebased || cancel.stop_requested() || !post_sampler_tail->permits_config(service))
                    return event;
                next = *rebased;
            } else if (post_sampler_tail && post_sampler_tail->pending &&
                       post_sampler_tail->alternative == PostSamplerTail::Alternative::vertex_copy &&
                       post_sampler_tail->phase == 3 && post_sampler_tail->config_add_effect &&
                       main.vertex_copy && event.exit.state.rsp == post_sampler_tail->writer + 0x80 &&
                       ret == main.topology_bias + 0x2677be) {
                if (!update_active || joined_workers != parked.size() || lookup != launch_calls.end() ||
                    event.thread != main_thread || event.exit.state.fs != active_fs || !binding.selected ||
                    binding.selected->address != event.exit.trap_pc)
                    return event;
                const auto static_rsp = main.vertex_copy->rsp + 0x10;
                const auto rebased = post_sampler_tail->select_draw(
                    main.update_calls, ret, event.exit.trap_pc, static_rsp,
                    event.exit.state.rsp, post_sampler_tail->profile.call_return,
                    [&](uint64_t a) { return stack_word(engine, a); });
                if (!rebased) return event;
                next = *rebased;
            } else if (post_sampler_tail && post_sampler_tail->pending &&
                       post_sampler_tail->alternative == PostSamplerTail::Alternative::vertex_copy &&
                       (post_sampler_tail->phase == 2 || post_sampler_tail->phase == 3)) {
                return event;
            } else if (auto callback = select_update_callback(main, ret, event.exit.state.rsp,
                           [&](uint64_t a) { return stack_word(engine, a); });
                       callback != main.update_calls.end() && joined_workers == parked.size() &&
                       update_active && lookup == launch_calls.end()) {
                if (callback->service == Service::copy &&
                    !matches_update_copy(*callback, event.exit.state, *main.continuation, heap))
                    return event;
                if (successor && (successor->phase == StreamTopology::Phase::copy ||
                                  successor->phase == StreamTopology::Phase::add) &&
                    (callback->service == Service::uc_copy || callback->service == Service::uc_add) &&
                    callback->rsp == main.stream_restore.context.sp - 0x120) {
                    const auto* op = successor->select(main, *callback);
                    if (!op || cancel.stop_requested()) return event;
                    next = *op;
                    topology_step = true;
                } else if (callback->surface_sync && callback->callers && !main.surface_passes.empty() &&
                    callback->callers->parent_resume == main.surface_passes.front().surface_return &&
                    (callback->service == Service::event_write ||
                     (callback->service == Service::acquire && !callback->source))) {
                    if (!surface_pass || !surface_pass->surface_return) return event;
                    next = *callback;
                    next->callers->parent_resume = surface_pass->surface_return;
                } else next = *callback;
                if (line_list() && next->callers &&
                    (next->service == Service::uc_copy || next->service == Service::uc_add) &&
                    topology_group(next->rsp) == &main.topology_update)
                    next->callers->parent_resume = main.topology_bias + 0x1c826;
            } else if (auto gain = std::ranges::find(main.update_gains, event.exit.state.rsp, &PlatformCall::rsp);
                       gain != main.update_gains.end() && joined_workers == parked.size() &&
                       update_active && lookup == launch_calls.end() &&
                       matches_nested_gain(*gain, event.exit, ret, engine.memory(),
                                           [&](uint64_t voice) {
                                               return gain->service == Service::mixer_gain
                                                   ? voice == gain->options : ngs2.sampler_ready(voice);
                                           })) {
                gain_step = gain->service == Service::sampler_gain;
                next = *gain;
            } else if (main.nested_gain && joined_workers == parked.size() &&
                       matches_nested_gain(*main.nested_gain, event.exit, ret, engine.memory(),
                                           [&](uint64_t voice) { return ngs2.sampler_ready(voice); })) {
                next = *main.nested_gain;
            } else if (main.nested_mixer && joined_workers == parked.size() &&
                       matches_nested_gain(*main.nested_mixer, event.exit, ret, engine.memory(),
                           [](uint64_t voice) {
                               return voice - services::Ngs2::submixer_id < services::Ngs2::submixer_voices;
                           })) {
                next = *main.nested_mixer;
            } else if (main.mixer_gain && joined_workers == parked.size() &&
                       ret == main.mixer_gain->return_pc && event.exit.state.rsp == main.mixer_gain->rsp &&
                       stack_word(engine, main.mixer_gain->rsp + 64) == main.mixer_gain->source) {
                next = *main.mixer_gain;
            } else if (main.post_join_gain && joined_workers == parked.size() &&
                       ret == main.post_join_gain->return_pc && event.exit.state.rsp == main.post_join_gain->rsp &&
                       stack_word(engine, main.post_join_gain->rsp + 64) == main.post_join_gain->source) {
                next = *main.post_join_gain;
            } else if (main.gain && ret == main.gain->return_pc && event.exit.state.rsp == main.gain->rsp &&
                       stack_word(engine, main.gain->rsp + 64) == main.gain->source) {
                next = *main.gain;
            } else if (frame_site != main.frame_calls.end() &&
                       matches_frame_call(*frame_site, ret, event.exit.state.rsp, launch_calls.begin(), lookup)) {
                if (frame_site->callers && !frame_site->callers->matches(event.exit.state,
                        [&](uint64_t address) { return stack_word(engine, address); })) return event;
                frame_step = true;
                next = *frame_site;
            } else if (frame_site != main.frame_calls.end() && frame_site->callers && ret == frame_site->return_pc) {
                // Don't retry a rejected frame as an ordinary memcpy or memset.
                return event;
            } else if (lookup != launch_calls.end() &&
                       (registry.independent(lookup->trap_pc)
                            ? registry.select(lookup, launch_calls.end(), event.exit.trap_pc)
                            : ret == lookup->return_pc)) {
                if (ret != lookup->return_pc) return event;
                // The ordered parent state copies follow this clear. No
                // worker may still be outstanding when that sequence starts.
                if (lookup->service == Service::bulk_zero && joined_workers != parked.size()) return event;
                launch_step = true;
                next = *lookup;
            } else if (reserved_register_copy(main, ret)) {
                return event;
            } else {
                next = next_libc_call(*main.continuation, heap, binding, event.exit, ret, main.update_calls);
            }
            if (!next) {
                if (successor && successor->writing_pixel()) rejected_pixel_writer = "invalid_stream_pixel_callback";
                return event;
            }
            if (next->service == Service::callback_allocate) {
                if (!allocator_callback(engine, startup, *next, event.exit.state)) return event;
            } else {
                const auto thunk = next->service == Service::default_owner ||
                                   next->service == Service::max_name_length || shader_service(next->service)
                                   ? next->options : 0;
                if (!service_call(engine, init, direct_calls, ret, binding.target, thunk, shader_service(next->service), &*next)) {
                    if (successor && successor->writing_pixel()) rejected_pixel_writer = "invalid_stream_pixel_service";
                    return event;
                }
            }
            pending_boundary = true;
        }
        if (!next && registry.independent(site->trap_pc)) {
            if (stopped(main.return_pc)) throw std::runtime_error("invalid_platform_call");
            if (event.exit.reason != cpu::Reason::service ||
                !registry.select(site, calls.end(), event.exit.trap_pc)) return event;
            pending_boundary = true;
        }
        const auto& expected = next ? *next : *site++;
        // Resolve the frame only for a preselected import on the original
        // thread. Neither the return PC nor guest arguments select a handler.
        // Let the ordinary handler consume this same service event and check
        // the CALL, PLT, live slot, stub, typed arguments and eventual RET.
        std::optional<PlatformCall> observed;
        if (expected.observe_frame) {
            if (next || expected.rsp || expected.return_pc || !main.stack_begin ||
                expected.service == Service::callback_allocate || stopped(main.return_pc))
                throw std::runtime_error("invalid_platform_call");
            const auto& before = event.exit.state;
            if (event.exit.reason != cpu::Reason::service || event.exit.trap_pc != expected.trap_pc)
                return event;
            if (event.thread != main_thread || before.fs != caller.fs ||
                before.rsp < main.stack_begin || before.rsp >= regs.rsp || (before.rsp & 15) != 8)
                throw std::runtime_error("invalid_platform_call");
            observed = expected;
            observed->rsp = before.rsp;
            observed->return_pc = stack_word(engine, before.rsp);
            if (observed->service == Service::fill &&
                !service_guard::slot_and_stub(engine.memory(), startup.targets.at(observed->trap_pc)->target,
                                              observed->trap_pc))
                throw std::runtime_error("invalid_platform_call");
            pending_boundary = true;
        }
        const auto& call = observed ? *observed : expected;
        if (successor && successor->phase == StreamTopology::Phase::rebind && !compute_rebind) return event;
        const bool cycle_fill = cycle_compute && call.service == Service::fill && compute_next == Service::sh_upload &&
                                cycle_compute->allow_fill(call);
        auto& cycle_dispatch = published_draws.cycle_compute;
        if (compute_site && call.service == Service::sh_upload) {
            if (cycle_dispatch) return event;
            cycle_dispatch.emplace();
        }
        if ((compute_site || cycle_fill) && (surface_pass != &main.stream_restore || next_pass || pending_context ||
            stream_step != StreamStep::inactive || pixel_step != PixelStep::inactive || pixel_cursor.end != restart_end ||
            !cycle_compute->retained(engine, main, nested_target, command_buffer, command_base, pixel_cursor,
                                     surface_cursor, context, shader_list, config, published_draws,
                                     [&](uint64_t a) { return stack_word(engine, a); }) ||
            (compute_site && (!cycle_dispatch || !cycle_dispatch->can_append(
                engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table)))))
            return event;
        if ((!compute_site && cycle_dispatch) || !published_draws.cycles_retained(engine, command_base))
            return event;
        if (cycle_sync.active() && (!cycle_site || surface_pass != &main.stream_restore ||
            next_pass || pending_context || stream_step != StreamStep::inactive || pixel_cursor.end != restart_end ||
            !pixel_order.accepts(call, call.surface_sync) ||
            !cycle_sync.retained(engine, main, nested_target, command_buffer, command_base, pixel_cursor,
                                 surface_cursor, context, shader_list, config, published_draws,
                                 [&](uint64_t a) { return stack_word(engine, a); }))) return event;
        // No surface sync service, including the global acquire that
        // enables the line state, may bypass relocation or the upload.
        if (call.surface_sync && surface_pass == &main.third_draw_passes.back() &&
            !context.surface_committed(engine, command_buffer, command_base, restart_end, surface_cursor))
            return event;
        if (call.surface_sync && surface_pass == &main.sampler_pass) {
            if (context.pending || !dispatched_surface.matches(engine, command_buffer, command_base,
                                                               context.table, context.count, true, surface_cursor)) return event;
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
        }
        if (call.surface_sync && surface_pass == &main.next_state &&
            (!next_payload.can_sample() || call.sync_profile != (pixel_surface.end ? 0x2621f6u : 0x1a371u))) return event;
        if (surface_pass == &main.next_state && call.service == Service::pixel_direct &&
            !next_payload.can_reserve()) return event;
        if (call.surface_sync && surface_pass == &main.next_state && !pixel_surface.end &&
            !surface_cursor.matches(engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table))
            return event;
        if (call.surface_sync && surface_pass == &main.next_state && pixel_surface.end) {
            if (context.pending || !pixel_surface.matches(engine, command_buffer, command_base,
                                                         context.table, context.count, true, surface_cursor)) return event;
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
        }
        if (surface_pass == &main.pixel_follow && !follow_payload.can_reserve() &&
            call.service == Service::pixel_direct) return event;
        if (surface_pass == &main.pixel_follow && call.surface_sync &&
            (!follow_payload.can_sample() || call.sync_profile != 0x1a371)) return event;
        if (surface_pass == &main.pixel_follow && call.surface_sync &&
            (sampled_targets >= main.direct_samplers.size() ||
             !pixel_order.accepts(call, true) ||
             !surface_cursor.matches(engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table)))
            return event;
        // A later callback can share the same trap and stack depth.
        // Match the exact sequence selected for this dispatch.
        if (viewport_restart && call.service != Service::cx_indirect) return event;
        if (viewport_pending) {
            if (tile && (!outer_viewport.next_tile(call.rsp,
                    [&](uint64_t a) { return stack_word(engine, a); }, tile) || context.count ||
                    context.packet + sizeof(indirect::Packet) != pixel_cursor.end)) return event;
            const auto& viewport = main.outer_viewport[context.pending != 0];
            if (call.return_pc != viewport.return_pc || call.rsp != viewport.rsp ||
                call.service != (context.pending ? Service::cx_add : Service::cx_copy) ||
                call.output != 10 || call.source != call.rsp + 72 ||
                !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table) ||
                !outer_viewport.frame(call.rsp, main.topology_bias, command_buffer, main.nested_surface.storage,
                                      [&](uint64_t a) { return stack_word(engine, a); },
                                      tile == gpu::outer_stream_limit)) return event;
        }
        const auto stream_sync = stream_sequence(stream_step);
        const bool restore_pair = call.rsp == main.stream_restore.context.sp && call.output == 1 &&
            (call.service == Service::cx_copy || call.service == Service::cx_add);
        const bool stream_pair_step = restore_pair && successor && successor->phase == StreamTopology::Phase::context;
        if (!published_draws.lists_retained(engine)) {
            if (stream_pair_step) throw std::runtime_error("invalid_stream_context_lists");
            if (successor && successor->writing_pixel()) rejected_pixel_writer = "invalid_stream_context_lists";
            return event;
        }
        const auto restore_sp = main.stream_restore.context.sp;
        const bool restore_primitive = prim_step && prim_group == &main.stream_prim;
        const bool cycle_primitive = continuing_restore && restore_primitive;
        if ((restore_primitive && !cycle_primitive) != (stream_step == StreamStep::primitive)) return event;
        if (restore_primitive && !cycle_primitive &&
            (surface_pass != &main.stream_restore || pixel_cursor.end != restart_end ||
             !published_draws.stream_primitive_lists(context, shader_list, config, call.service == Service::cx_add) ||
             !valid_command_buffer(engine, command_buffer, command_base, restart_end, false, pixel_cursor.table)))
            return event;
        const bool restore_writer = restore_sp >= 64 &&
            ((call.service == Service::pixel_direct && call.rsp == restore_sp - 64) ||
             (call.service == Service::payload && call.rsp == restore_sp - 32));
        const bool restore_config = restore_sp >= 0x140 && call.rsp == restore_sp - 0x140 &&
            (call.service == Service::uc_copy || call.service == Service::uc_add);
        const bool cycle_config = continuing_restore && restore_config;
        if (cycle_config || cycle_primitive) {
            if (frame_step || rebind_step || cancel.stop_requested() || stream_step != StreamStep::inactive ||
                surface_pass != &main.stream_restore || next_pass || pending_context ||
                pixel_cursor.end != restart_end ||
                (cycle_config && call.service == Service::uc_copy && successor->pixel && !successor->pin_pixel(engine)) ||
                !successor->matches(engine, main, call, nested_target, command_buffer, command_base,
                                    pixel_cursor, context, shader_list, config, published_draws,
                                    [&](uint64_t a) { return stack_word(engine, a); })) return event;
            // The active DCB slot must still name the verified rebind, even
            // if both the slot and shader source changed together.
            if (successor->pixel) pixel_bind.select(engine.memory(), shaders, main.stream_rebind.front().source);
        }
        if ((restore_config && !cycle_config) != (stream_step == StreamStep::config)) return event;
        if (restore_config && !cycle_config &&
            (surface_pass != &main.stream_restore || pixel_cursor.end != restart_end ||
             !stream_config_call(call, restore_sp, config, published_draws.config.list) ||
             !valid_command_buffer(engine, command_buffer, command_base, restart_end, false, pixel_cursor.table)))
            return event;
        if (topology_step && (frame_step || stream_step != StreamStep::inactive ||
            surface_pass != &main.stream_restore || next_pass || pending_context ||
            pixel_cursor.end != restart_end)) return event;
        const bool compute_writer = successor && successor->writing_pixel();
        if (compute_writer) {
            const bool lookup = successor->phase == StreamTopology::Phase::pixel_payload;
            auto reject_writer = [&](const char* category) {
                rejected_pixel_writer = category;
                return event;
            };
            if (!restore_writer || frame_step) return reject_writer("invalid_stream_pixel_site");
            if (cancel.stop_requested()) return event;
            if (stream_step != StreamStep::inactive || surface_pass != &main.stream_restore || next_pass ||
                pending_context || interpolants.end || nested_sample != SampleStep::inactive ||
                rebind.pending() || main.stream_rebind.empty())
                return reject_writer("invalid_stream_pixel_phase");
            if (restart_end != successor->cursor.end) return reject_writer("invalid_stream_pixel_cursor");
            if (direct_packet != (lookup ? restart_end : 0) ||
                (lookup && (direct_words != StreamTopology::pixel_words || direct_offset != 12)))
                return reject_writer("invalid_stream_pixel_pending");
            const char* reason = "invalid_stream_pixel_registration";
            if (!successor->matches(engine, main, call, nested_target, command_buffer, command_base,
                                    pixel_cursor, context, shader_list, config, published_draws,
                                    [&](uint64_t a) { return stack_word(engine, a); }, &reason))
                return reject_writer(reason);
            if (pixel_bind.select(engine.memory(), shaders, main.stream_rebind.front().source) !=
                stack_word(engine, command_buffer + 0xa8))
                return reject_writer("invalid_stream_pixel_bind");
        } else if (restore_writer != (stream_step == StreamStep::writer)) return event;
        if (restore_writer && !compute_writer &&
            (surface_pass != &main.stream_restore || context.count != 114 || shader_list.count != 12 ||
             call.service != (direct_packet ? Service::payload : Service::pixel_direct) ||
             !main.stream_restore.context.matches(restore_sp, main.context_return, main.nested_surface.storage,
                 command_buffer, [&](uint64_t a) { return stack_word(engine, a); }) ||
             stack_word(engine, restore_sp - 48) != 12 ||
             !valid_pixel_frame(engine, restore_sp - 64, main.topology_bias, main.topology_bias + 0x1d46d)))
            return event;
        if (stream_step == StreamStep::viewport) {
            const auto& site = main.stream_viewport[context.pending != 0];
            if (call.service != (context.pending ? Service::cx_add : Service::cx_copy) ||
                call.rsp != site.rsp || call.return_pc != site.return_pc ||
                call.source != site.source || call.output != 10) return event;
        }
        const bool stream_surface_site = (call.service == Service::cx_copy || call.service == Service::cx_add) &&
                                         call.output == 16 && call.rsp + 32 == main.nested_surface.sp;
        if (post_pixel_color) {
            if (!next || !stream_surface_site || cancel.stop_requested() || frame_step || prim_step || rebind_step ||
                next_pass || pending_context || surface_pass != &main.stream_restore ||
                stream_step != StreamStep::inactive || pixel_cursor.end != restart_end ||
                !successor->matches(engine, main, call, nested_target, command_buffer, command_base,
                                    pixel_cursor, context, shader_list, config, published_draws,
                                    [&](uint64_t a) { return stack_word(engine, a); })) return event;
            pixel_bind.select(engine.memory(), shaders, main.stream_rebind.front().source);
        } else if (stream_surface_site != (stream_step == StreamStep::surface)) return event;
        if (stream_surface_site && !post_pixel_color &&
            (call.service != (context.pending ? Service::cx_add : Service::cx_copy) || context.count != 55 ||
             (context.pending && context.pending != 16) || !published_context.list.packet ||
             !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table) ||
             !stream_sync_frame(stream_step, main.nested_surface.sp, main.topology_bias, command_buffer,
                 main.nested_surface.storage, [&](uint64_t a) { return stack_word(engine, a); }))) return event;
        if (!cycle_site && call.sync_profile == 0x2616ed && stream_step != StreamStep::sample) return event;
        if (!cycle_site && call.sync_profile == 0x2616d2 && stream_step != StreamStep::target) return event;
        if (stream_sync) {
            if (stream_step == StreamStep::acquire &&
                (stream_sync_index >= main.stream_surface_sync.size() ||
                 call.return_pc != main.stream_surface_sync[stream_sync_index].return_pc ||
                 context.pending || context.count != 71)) return event;
            if (!pixel_order.accepts_profile(call, stream_sync.profile, stream_sync.surface) ||
                !surface_cursor.matches(engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table) ||
                !stream_sync_frame(stream_step, main.nested_surface.sp, main.topology_bias, command_buffer,
                    main.nested_surface.storage, [&](uint64_t a) { return stack_word(engine, a); })) return event;
        } else if (stream_step == StreamStep::compute &&
                   ((call.service != compute_next && call.service != Service::fill) ||
                    !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table)))
            return event;
        if (stream_dispatch.packet && stream_step != StreamStep::compute &&
            !stream_dispatch.retained(engine, command_base)) return event;
        const bool target_sync = target_dispatch.packet || draw_sync.packet;
        if (target_sync) {
            if (draw_sync.packet)
                indirect::verify_list(engine, config.packet, indirect::uc, config.table, config.count);
            if (target_site == main.outer_sync.end() || call.return_pc != target_site->return_pc ||
                call.rsp != target_site->rsp || call.service != target_site->service ||
                call.output != target_site->output || call.source != target_site->source ||
                !pixel_order.accepts(call, false) ||
                (draw_sync.packet ? (target_dispatch.packet || draw_sync.tail != pixel_cursor.table ||
                    !draw_sync.intact(engine, command_base, pixel_cursor.end)) :
                    (target_dispatch.tail != pixel_cursor.table ||
                    !target_dispatch.intact(engine, command_base, pixel_cursor.end))) ||
                !surface_cursor.matches(engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table) ||
                !outer_sync_frame(main.outer_sync.front().rsp, main.topology_bias, command_buffer,
                                  main.nested_surface.storage, [&](uint64_t a) { return stack_word(engine, a); },
                                  draw_sync.packet != 0, draw_sync.tile))
                return event;
        }
        if (sampling_restored || pending_context == &main.after_sample) {
            if (context.pending || (sampling_restored && !pixel_order.accepts_profile(call, 0x35fa, true)) ||
                !restored_surface.matches(engine, command_buffer, command_base,
                                          context.table, context.count, true, surface_cursor)) return event;
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
        }
        auto* post_loop = surface_pass == &main.after_tiles ? &restored_surface :
                          surface_pass == &main.after_sample ? &sampled_target :
                          surface_pass == &main.after_clear ? &clear_surface :
                          installing_clear_target ? &post_clear_upload : nullptr;
        if (binding_clear_state) {
            if (!clear_pairs.intact(engine, context.table, context.count))
                return event;
            // Both pairs append to the existing list. Keep its four surface
            // ranges live until the guest publishes the byte pair.
            if (surface_pass || context.drawn || !main.post_clear_pair(call, context.count, context.pending) ||
                !valid_command_buffer(engine, command_buffer, command_base, post_clear_upload.end,
                                      false, pixel_cursor.table) ||
                stack_word(engine, nested_target->storage + 0x6d8) != nested_target->target) return event;
            for (const auto* upload : {&restored_surface, &sampled_target, &clear_surface, &post_clear_upload})
                if (!upload->retained(engine, context.table, pixel_cursor.table, context.count)) return event;
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
        }
        if (sampling_clear || installing_clear_target) {
            if (stack_word(engine, main.nested_surface.storage + 0x6d8) != main.post_clear_surface.target ||
                stack_word(engine, main.nested_surface.storage + 0x680) != main.after_clear.target ||
                !clear_surface.retained(engine, context.table, pixel_cursor.table, context.count)) return event;
            if (sampling_clear) {
                if (context.pending || context.count != 148 ||
                    !pixel_order.accepts_profile(call, 0x1a371, true) ||
                    !clear_surface.matches(engine, command_buffer, command_base, context.table,
                                           context.count, true, surface_cursor)) return event;
                indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
            }
        }
        if (clearing_target || post_loop == &clear_surface || sampling_clear || installing_clear_target) {
            if (!restored_surface.retained(engine, context.table, pixel_cursor.table, context.count) ||
                !sampled_target.retained(engine, context.table, pixel_cursor.table, context.count)) return event;
            if (post_loop == &clear_surface &&
                !clear_dispatch.intact(engine, command_base, clear_surface.end)) return event;
        }
        if (post_loop == &sampled_target &&
            !restored_surface.retained(engine, context.table, pixel_cursor.table, context.count))
            return event;
        if (post_loop) {
            if (post_loop->end && !post_loop->published) {
                const auto expected = context.pending ? Service::cx_add : Service::cx_copy;
                if (call.service != expected || call.output != 16) return event;
            } else if (post_loop->published || call.surface_sync) {
                // The target wrapper is reused by multiple callers. The saved
                // return above the builder identifies the active target even
                // during the inner scratch and patch callbacks.
                if (installing_clear_target ? call.sync_profile != 0x261d85 :
                    (!surface_pass || !pixel_order.accepts_target(call, surface_pass->surface_return,
                     stack_word(engine, main.nested_surface.sp + 0x130))))
                    return event;
                if (!pixel_order.accepts(call, true) || context.pending ||
                    !post_loop->matches(engine, command_buffer, command_base,
                                              context.table, context.count, true, surface_cursor)) return event;
                indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
            }
        }
        if (surface_pass == &main.after_six && outer_surface.end && !outer_surface.published) {
            const auto expected = context.pending ? Service::cx_add : Service::cx_copy;
            if (call.service != expected || call.output != 16) return event;
        }
        if (surface_pass == &main.after_six && outer_surface.published && !call.surface_sync)
            return event;
        if (surface_pass == &main.after_six && call.surface_sync) {
            if (call.sync_profile != (outer_surface.end ? 0x2621f6u : 0x35fau)) return event;
            if (!pixel_order.accepts(call, true) || context.pending) return event;
            if (!outer_surface.end) {
                if (!surface_cursor.matches(engine, command_buffer, command_base,
                                             pixel_cursor.end, pixel_cursor.table)) return event;
            } else if (!outer_surface.matches(engine, command_buffer, command_base,
                                              context.table, context.count, true, surface_cursor)) return event;
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
        }
        if (restored_sync.packet && !restored_sync.retained(engine, command_base)) return event;
        const auto restarting_draw = [&](const auto& draw) {
            return call.service == Service::cx_indirect && context.drawn && pixel_cursor.table == draw.tail &&
                   draw.accepts_restart(pixel_cursor.end, restart_end, context, shader_list, config, false) &&
                   valid_command_buffer(engine, command_buffer, command_base, restart_end, false, draw.tail);
        };
        if (next_pass == &main.after_stream && !restarting_draw(restored_sync))
            throw std::runtime_error("invalid_stream_context_restart");
        if (next_pass == &main.input_restore && !restarting_draw(input_sync))
            throw std::runtime_error("invalid_input_context_restart");
        if (next_pass == &main.after_six && (call.service != Service::cx_indirect ||
            outer_dispatch.tail != pixel_cursor.table || pixel_cursor.end != restart_end ||
            !outer_dispatch.matches(engine, command_buffer, command_base, restart_end)))
            return event;
        if (nested_sample == SampleStep::sync &&
            (call.sync_profile != (outer_sample ? 0x35fau : 0x1a371u) || !pixel_order.accepts(call, true) ||
             !surface_cursor.matches(engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table)))
            return event;
        if (nested_sample == SampleStep::copy && (call.service != Service::copy ||
            !main.primitive_copy || call.return_pc != main.primitive_copy->return_pc)) return event;
        if (nested_sample == SampleStep::writer &&
            call.service != (direct_packet ? Service::payload : Service::pixel_direct)) return event;
        if (input_sync.packet && !input_sync.retained(engine, command_base)) return event;
        if (!vertex_capture.pixels_retained(engine)) return event;
        if (input_pixels.packet.source && !input_pixels.retained(engine)) return event;
        if (retained_dispatch.packet && !retained_dispatch.retained(engine, command_base)) return event;
        if (static_dispatch.packet && pixel_step == PixelStep::sampler &&
            (nested_target != &main.after_static ||
             !main.samplers.matches(main.topology_bias, command_buffer, main.after_static,
                             [&](uint64_t a) { return stack_word(engine, a); }, static_dispatch.sampler))) return event;
        if (static_dispatch.packet && nested_sample == SampleStep::inactive &&
            !static_dispatch.matches(engine, command_buffer, command_base, pixel_cursor.end,
                                     pixel_cursor.table, surface_cursor)) return event;
        if (static_sync.draw_end) {
            if (!static_sync.retained(engine, command_base)) return event;
        } else if (static_sync.packet) {
            if (pixel_step != PixelStep::flush || nested_target != &main.after_static ||
                static_sync.tail != pixel_cursor.table ||
                !static_sync.intact(engine, command_base, pixel_cursor.end, context, shader_list, config) ||
                !valid_post_clear_selection(engine, main.topology_bias, *nested_target, 0x1f))
                return event;
            indirect::verify_list(engine, config.packet, indirect::uc, config.table, config.count);
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
            indirect::verify_list(engine, shader_list.packet, indirect::sh, shader_list.table, shader_list.count);
        }
        if (pixel_step != PixelStep::inactive) {
            if (!surface_cursor.matches(engine, command_buffer, command_base, pixel_cursor.end, pixel_cursor.table))
                return event;
            if (pixel_step == PixelStep::restore) {
                if (direct_flush) {
                    if (call.service != Service::cx_indirect) return event;
                    restart_end = pixel_cursor.end;
                    direct_flush = false;
                    restarting = &main.direct_surface;
                } else {
                    pending_context = main.after_pixel(&main.next_state);
                    if (!pending_context) return event;
                }
                pixel_step = PixelStep::inactive;
            } else if (pixel_step == PixelStep::upload) {
                if (call.service != compute_next && call.service != Service::fill) return event;
            } else if (!pixel_order.accepts_profile(call,
                           pixel_step == PixelStep::sampler ? (static_dispatch.packet ? main.samplers.sync_return :
                                                              direct_flush ? 0x1a371u : 0x35fau) : 0x1c8c4u,
                           pixel_step == PixelStep::sampler)) return event;
        }
        if (direct_writer_sp) {
            if (post_sampler_writer_step) {
                const auto topology_sp = direct_writer_sp - 0x110;
                if (direct_writer_sp < 0x110 || topology_sp > UINT64_MAX - 0x1c8 ||
                    stack_word(engine, topology_sp + 0x1a8) != topology_sp + 0x1c8 ||
                    stack_word(engine, direct_writer_sp + 0x68) != direct_writer_sp + 0x98 ||
                    stack_word(engine, direct_writer_sp + 0x70) != main.topology_bias + 0x24edd ||
                    !post_sampler_writer->owner_matches(post_sampler_writer->profile,
                        direct_writer_sp, main.topology_bias,
                        [&](uint64_t a) { return stack_word(engine, a); }) ||
                    !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false,
                                          pixel_cursor.table)) return event;
            } else if (outer_writer && tile &&
                !direct_tail.tile_owner(direct_writer_sp, [&](uint64_t a) { return stack_word(engine, a); }, tile))
                return event;
            const auto expected = post_sampler_writer_step ? call.service : primitive_destination ? Service::copy :
                                  direct_packet ? Service::payload : Service::sh_direct;
            if (call.service != expected || (!post_sampler_writer_step &&
                call.rsp != direct_writer_sp + (expected == Service::sh_direct ? 0 : 32)) ||
                !(post_sampler_writer_step || (outer_writer
                    ? valid_outer_writer(engine, direct_writer_sp, command_buffer, main.topology_bias,
                                         main.nested_surface.storage)
                    : nested_target != &main.nested_surface
                    ? valid_nested_writer(engine, direct_writer_sp, command_buffer, main.topology_bias,
                                          *nested_target, nested_profile().selector)
                    : valid_direct_writer(engine, direct_writer_sp, command_buffer, main.topology_bias,
                                          main.nested_surface.storage))) ||
                !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end,
                                      expected != Service::sh_direct, pixel_cursor.table)) return event;
        }
        if (clear_config.end &&
            (nested_target != &main.post_clear_surface || main.nested_prim.empty() ||
             !clear_config.accepts(call, main.nested_prim.front().rsp, config.pending))) return event;
        if (surface_pass == &main.after_stream && call.service == Service::pixel_direct &&
            (!interpolants.end || !stream_payload.can_reserve())) return event;
        if (interpolants.end && call.service != (direct_packet ? Service::payload : Service::pixel_direct))
            return event;
        // After global acquire the profiled state frame takes ownership.
        if (restarting == &main.after_inputs && nested_target != restarting) {
            const bool syncing = restarted_target.published.has_value();
            if (nested_target != &main.after_static || pixel_cursor.table != static_sync.tail ||
                !static_sync.accepts_restart(pixel_cursor.end, restart_end, context, shader_list, config, syncing) ||
                !surface_cursor.matches(engine, command_buffer, command_base, restart_end, static_sync.tail) ||
                !nested_restart_owner(*nested_target, *restarting, command_buffer, main.topology_bias, main.samplers,
                                      main.inputs_context.selector, [&](uint64_t a) { return stack_word(engine, a); }, syncing))
                return event;
        }
        if (restarting == &main.after_static && nested_target != restarting) {
            // Only the 34 remaining pairs on the current CX page are
            // available after the 210-pair draw. SH and UC stay frozen.
            const auto page = command_base + 4 * 1024 * 1024 - 0x5800;
            const bool syncing = restarted_target.published.has_value();
            if (!shader_list.drawn || !config.drawn || shader_list.pending || config.pending ||
                pixel_cursor.table != page - (gpu::outer_stream_limit + 3) * 512 ||
                (context.drawn ? (context.table != page + 268 * 8 || context.capacity != 244 ||
                                  context.count != 210 || pixel_cursor.end != restart_end) :
                                 (context.table != page + 478 * 8 || context.capacity != 34 ||
                                  context.count != (syncing ? 16u : 0u) ||
                                  restart_end != pixel_cursor.end + sizeof(indirect::Packet))) ||
                nested_target != &main.post_clear_surface ||
                !main.static_restart(syncing ? restarting->sp : call.rsp, command_buffer,
                                     [&](uint64_t a) { return stack_word(engine, a); }, syncing))
                return event;
        }
        if (restarting == &main.sampled_surface &&
            !main.sampled_owner(nested_target == restarting ? &main.direct_surface : nested_target, [&](uint64_t a) { return stack_word(engine, a); })) return event;
        if (restarting == &main.after_static && nested_target == restarting) {
            if (surface_pass || !restarted_target.published || restart_end != sync_end ||
                !static_pairs.accepts(engine, main, main.static_context, call, context,
                                      restarted_target, command_buffer, command_base, sync_end))
                return event;
        } else if (restarted_target.published) {
            if (nested_target == restarting) {
                // The guest runs between the global acquire and the state
                // copy. Keep the viewport snapshot until that pair commits.
                if (main.context_pairs.empty() || call.rsp != main.nested_context.sp ||
                    call.length != main.context_pairs.front().wrapper || call.output != 1 ||
                    call.service != (context.pending ? Service::cx_add : Service::cx_copy)) return event;
            } else if (call.sync_profile != 0x261d85 ||
                       !pixel_order.accepts(call, true) || context.pending) return event;
            if (context.drawn || !restarted_target.matches(engine, command_buffer, command_base, context.table,
                                          context.count, true, surface_cursor)) return event;
            indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
        }
        if (restarting && context.drawn && call.service != Service::cx_indirect) return event;
        if (restarting && !restarted_target.published && !context.drawn && (call.output != 16 ||
            call.service != (context.pending ? Service::cx_add : Service::cx_copy))) return event;
        if (surface_pass == &main.after_tiles && (call.service == Service::pixel_direct ||
            (call.service == Service::payload && direct_offset == 12))) {
            const auto writer = direct_packet ? direct_sp : call.rsp;
            auto word = [&](uint64_t a) { return stack_word(engine, a); };
            if (!main.after_tiles.context.selected(main.nested_surface.storage, word) ||
                writer > UINT64_MAX - 0x40 || !valid_pixel_frame(engine, writer, main.topology_bias,
                    main.topology_bias + 0x1d46d) || !main.after_tiles.context.after_tiles(writer + 0x40,
                    main.topology_bias, word) || word(writer + 0xe0) != main.after_tiles.context.state ||
                word(writer + 0x130) != main.after_tiles.context.resume ||
                !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end,
                                      direct_packet != 0, pixel_cursor.table)) return event;
        }
        if (stream_pair_step) {
            // The regular context path below still verifies both caller frames,
            // the wrapped state, template bytes and pending copy identity.
            if (cancel.stop_requested()) return event;
            if (frame_step || prim_step || rebind_step || surface_pass != &main.stream_restore ||
                pending_context || next_pass || stream_step != StreamStep::inactive)
                throw std::runtime_error("invalid_stream_context_phase");
            if (pixel_cursor.end != restart_end) throw std::runtime_error("invalid_stream_context_cursor");
            if (cx_pair.pending() != (call.service == Service::cx_add))
                throw std::runtime_error("invalid_stream_context_pending");
            const char* reason = "invalid_stream_context_registration";
            if (!successor->matches(engine, main, call, nested_target, command_buffer, command_base,
                                    pixel_cursor, context, shader_list, config, published_draws,
                                    [&](uint64_t a) { return stack_word(engine, a); }, &reason))
                throw std::runtime_error(reason);
        } else if (restore_pair) {
            if ((pending_context ? pending_context : surface_pass) != &main.stream_restore ||
                context.count < 71 || context.count > 72 || main.context_pairs.size() != 2 ||
                call.length != main.context_pairs[context.count - 71].wrapper ||
                !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table))
                return event;
        }
        if (pending_context == &main.after_tiles || (!prim_step && !rebind_step && surface_pass == &main.after_tiles &&
            (call.service == Service::cx_copy || call.service == Service::cx_add) && call.output == 1)) {
            if (context.count < 10 || !outer_viewport.closes(engine, context.table, 10, context.table + 80, tile) ||
                !valid_command_buffer(engine, command_buffer, command_base, pixel_cursor.end, false, pixel_cursor.table) ||
                !main.after_tiles.context.after_tiles(call.rsp, main.topology_bias,
                    [&](uint64_t address) { return stack_word(engine, address); })) return event;
        }
        if (pending_context && (call.service != Service::cx_copy || call.output != 1 ||
            main.context_pairs.empty() || call.length != main.context_pairs.front().wrapper))
            return event;
        if (stream_cursor && (!main.stream_views ||
            call.rsp + 64 != (direct_tail.writer ? direct_tail.writer + 0x70 : main.stream_views->rsp) ||
            call.service != (direct_tail.tile && config.drawn ? Service::uc_indirect :
                             config.pending ? Service::uc_add : Service::uc_copy))) return event;
        if (views_cursor && (!main.stream_views || call.service != Service::copy ||
            call.return_pc != main.stream_views->return_pc ||
            call.rsp != (direct_tail.writer ? direct_tail.writer + 0x70 : main.stream_views->rsp))) return event;
        if (tail_cursor && (!main.tail_copy || call.service != Service::copy ||
            call.return_pc != main.tail_copy->return_pc)) return event;
        if (primitive_destination && (!main.primitive_copy || call.service != Service::copy ||
            call.return_pc != main.primitive_copy->return_pc)) return event;
        if (vertex_entry && call.service != Service::draw_auto) return event;
        if (compute_next != Service::sh_upload && compute_next != call.service) return event;
        const bool restart_shader = !frame_step && call.service == Service::sh_indirect;
        if (restart_shader && !rebind.shader_restart(call, rebind_calls, event.exit.state, command_buffer,
                [&](uint64_t a) { return stack_word(engine, a); })) return event;
        const bool static_mapping = nested_target == &main.after_static;
        const bool mapped_split = (nested_target == &main.direct_surface || static_mapping) &&
            (call.service == Service::cx_indirect || call.service == Service::cx_address) &&
            rebind.accepts(12, Service::cx_copy, 32);
        if (rebind.pending() && !rebind_step && !restart_shader && !mapped_split) return event;
        if (prim_index && !prim_step) return event;
        if (update_active && config.pending && call.service != Service::uc_add) return event;
        if (acquire_builder && call.service != Service::acquire) return event;
        if (cx_pair.pending() && (frame_step || rebind_step || prim_step ||
            call.service != Service::cx_add || call.output != 1)) return event;
        if (direct_outer && (frame_step || call.service != Service::payload)) return event;

        if (!returned_user_service) throw std::runtime_error("invalid_platform_setup");
        const bool standalone_sync_step = post_pixel_sync_step || post_surface_sampler_step;
        auto run = [&](auto matches, auto invoke) {
            return platform_call(call, matches, [&](const auto& args) {
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                const CommandAllocation allocation{command_buffer, command_base, queue_generation,
                                                   pixel_cursor.end, pixel_cursor.table};
                if (post_pixel_sync_step)
                    sync_predecessor->authorize(engine, *main.post_pixel_surface_sync, call, args, agc.initialized(),
                        allocation, context, published_context, cancel, rejected_event_caller, word);
                if (post_surface_sampler_step)
                    sampler_sync->authorize(engine, *main.post_surface_sampler_sync, call, args, agc.initialized(),
                        allocation, context, published_context, cancel, rejected_event_caller, word,
                        [&](uint64_t parent) {
                            const auto& frame = *main.post_surface_sampler_sync->calls.front().callers;
                            return parent == frame.rbp && frame.rbp <= UINT64_MAX - 15 &&
                                   frame.parent <= UINT64_MAX - 15 && word(frame.rbp) == frame.parent &&
                                   word(frame.rbp + 8) == frame.resume && word(frame.parent + 8) == frame.parent_resume &&
                                   post_surface_binding &&
                                   indexed_sampler_binding(main, command_buffer, word,
                                       [&](uint64_t a) { return sampler_owner_index(engine, a); }) == post_surface_binding;
                        });
                return invoke(args);
            }, "invalid_platform_call", "invalid_platform_return",
                                 (call.service == Service::registration_query || call.service == Service::default_owner ||
                                  call.service == Service::max_name_length || shader_service(call.service))
                                     ? call.options : 0, shader_service(call.service),
                                 call.service == Service::callback_allocate ? &call : nullptr, &call);
        };
        if (!sync_builder.accepts(call)) return event;
        if (post_sampler_uc_step) {
            if (!post_sampler_uc_origin || !main.post_sampler_uc || !main.post_pixel_surface_sync)
                throw std::runtime_error("invalid_post_sampler_uc_owned_state");
            const auto expected_service = post_sampler_uc.pending() ? Service::uc_add : Service::uc_copy;
            if (call.service != expected_service)
                throw std::runtime_error("invalid_post_sampler_uc_owned_service");
        }
        if (post_sampler_writer_step) {
            if (!post_sampler_writer || !post_sampler_writer->current() ||
                call.service != post_sampler_writer->current()->service ||
                call.trap_pc != post_sampler_writer->current()->trap_pc ||
                call.return_pc != post_sampler_writer->current()->return_pc ||
                call.rsp != post_sampler_writer->current()->rsp ||
                ((!post_sampler_writer_step || post_sampler_writer->current()->service != Service::copy) &&
                 (call.output != post_sampler_writer->current()->output ||
                  call.source != post_sampler_writer->current()->source)) ||
                call.length != post_sampler_writer->current()->length ||
                call.options != post_sampler_writer->current()->options)
                throw std::runtime_error("invalid_post_sampler_writer_owned_call");
        }
        switch (call.service) {
        case Service::pad_init:
            if (!run(services::pad_init_binding, [&](const auto&) { return pad.initialize(); }))
                return event;
            returned_pad_init = true;
            break;
        case Service::initial_user:
            if (!run(services::initial_user_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return user_service.get_initial_user(engine.memory(), args.rdi);
            })) return event;
            returned_user = user_service.initial_user();
            break;
        case Service::pad_open:
            if (!returned_user) throw std::runtime_error("invalid_platform_setup");
            if (!run(services::pad_open_binding, [&](const auto& args) {
                if (args.rdi != *returned_user) throw std::runtime_error("unsupported_pad_configuration");
                return pad.open(args.rdi, args.rsi, args.rdx, args.rcx);
            })) return event;
            returned_pad = static_cast<uint32_t>(event.exit.state.rax);
            break;
        case Service::pad_read:
            if (!run(services::pad_read_binding, [&](const auto& args) {
                if (!returned_pad || args.rdi != *returned_pad || args.rsi != call.output || args.rdx != call.length)
                    throw std::runtime_error("invalid_platform_call");
                // No keyboard sample yet. The session pad starts neutral.
                return pad.read(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            break;
        case Service::pad_light_bar:
            if (!run(services::pad_set_light_bar_binding, [&](const auto& args) {
                if (!launch_step || !returned_pad || args.rdi != *returned_pad || args.rsi != call.output)
                    throw std::runtime_error("invalid_platform_call");
                return pad.set_light_bar(engine.memory(), args.rdi, args.rsi);
            })) return event;
            break;
        case Service::pad_info:
            if (!run(services::pad_controller_information_binding, [&](const auto& args) {
                if (args.rsi != call.output) throw std::runtime_error("invalid_platform_call");
                return pad.controller_information(engine.memory(), args.rdi, args.rsi);
            })) return event;
            returned_pad_info = true;
            break;
        case Service::bulk_zero:
            if (!run([](const auto& b, uint64_t pc) {
                return services::libc_function_binding(b, pc, "8zTFvBIAIN8");
            }, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi || args.rdx != call.length ||
                    !heap.contains(args.rdi, args.rdx))
                    throw std::runtime_error("invalid_bulk_zero");
                return services::guest_bulk_zero(engine.memory(), args.rdi, args.rdx);
            })) return event;
            break;
        case Service::bulk_copy:
        case Service::copy: {
            bool owned_tail_completed = false;
            if (!run(services::memcpy_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.source || args.rdx != call.length)
                    throw std::runtime_error("invalid_platform_call");
                if (launch_step && !heap.contains(args.rdi, args.rdx))
                    throw std::runtime_error("invalid_application_destination");
                if (call.service == Service::bulk_copy) {
                    if (!last_allocation || !*last_allocation || args.rsi < *last_allocation ||
                        args.rdx > allocation_size || args.rsi - *last_allocation > allocation_size - args.rdx)
                        throw std::runtime_error("invalid_bulk_source");
                    return services::guest_bulk_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
                }
                return services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            if (nested_sample == SampleStep::copy) {
                nested_sample = SampleStep::inactive;
                if (static_dispatch.packet) {
                    if (!static_dispatch.resume_after_copy(engine, pixel_cursor.end, static_copy)) return event;
                    restart_end = pixel_cursor.end;
                    pixel_step = PixelStep::sampler;
                } else if (nested_target == &main.after_inputs) {
                    if (!outer_sample || !input_sync.draw_end || next_pass || surface_pass ||
                        !input_pixels.packet.matches(engine, input_copy.source, input_copy.destination))
                        throw std::runtime_error("invalid_input_sampler_copy");
                    restart_end = pixel_cursor.end;
                    nested_target = &main.nested_surface;
                    next_pass = &main.input_restore;
                } else if (outer_sample) {
                    outer_flush = true;
                    pixel_step = PixelStep::flush;
                } else restarting = &main.sampled_surface;
                outer_sample = false;
            }
            if (post_sampler_tail && post_sampler_tail->pending && post_sampler_tail_step) {
                if (!drawn_vertices) return event;
                post_sampler_tail->complete_tail_copy(queue_generation, post_sampler_tail->cursor,
                    post_sampler_tail->destination, *drawn_vertices);
                surface_pass = nullptr;
                views_cursor = post_sampler_tail->cursor;
                tail_cursor = 0;
                owned_tail_completed = true;
            }
            if (views_cursor && !owned_tail_completed) {
                stream_cursor = views_cursor;
                drawn_vertices.reset();
                views_cursor = 0;
            }
            if (tail_cursor) {
                if (restored_primitive) {
                    pixel_cursor = {tail_cursor, call.output};
                }
                views_cursor = tail_cursor;
                tail_cursor = 0;
            }
            if (post_sampler_tail && post_sampler_tail->pending && post_sampler_tail_descriptor_step) {
                VertexDescriptors copied{};
                if (!post_sampler_tail->descriptor_destination || !post_sampler_tail->expected_valid)
                    return event;
                if (!post_sampler_tail->descriptor_effect_matches([&](uint64_t address, VertexDescriptors& value) {
                        return engine.memory().read(address, value) == cpu::CopyResult::ok;
                    })) return event;
                if (post_sampler_tail->alternative == PostSamplerTail::Alternative::vertex_copy) {
                    if (staged_vertices || streamed_vertices) return event;
                    if (engine.memory().read(post_sampler_tail->descriptor_destination, copied) != cpu::CopyResult::ok)
                        return event;
                    staged_vertices = copied;
                } else if (post_sampler_tail->alternative == PostSamplerTail::Alternative::stream_views) {
                    if (staged_vertices || streamed_vertices) return event;
                    if (engine.memory().read(post_sampler_tail->descriptor_destination, copied) != cpu::CopyResult::ok)
                        return event;
                    streamed_vertices = copied;
                } else return event;
                post_sampler_tail->complete_descriptor(queue_generation, post_sampler_tail->cursor,
                    post_sampler_tail->destination, [&](uint64_t address, VertexDescriptors& value) {
                        return engine.memory().read(address, value) == cpu::CopyResult::ok;
                    });
            }
            if (primitive_destination) {
                // Later updates clone the last completed SH payload. A
                // reservation alone does not make it a reusable source.
                previous_primitive = primitive_destination;
                tail_cursor = primitive_destination + 56;
                direct_tail.writer = direct_writer_sp;
                direct_tail.outer = outer_writer;
                direct_tail.tile = outer_writer ? tile : 0;
                if (direct_writer_sp && nested_target != &main.nested_surface) {
                    direct_tail.nested = nested_target;
                    direct_tail.selector = nested_profile().selector;
                }
                direct_writer_sp = 0;
                outer_writer = false;
            }
            primitive_destination = 0;
            returned_copy = true;
            break;
        }
        case Service::sysmodule:
            if (!run(services::sysmodule_load_binding, [&](const auto& args) {
                if (args.rdi != (call.output ? call.output : services::ngs2_module_id))
                    throw std::runtime_error("unsupported_sysmodule_id");
                return modules.load(args.rdi);
            })) return event;
            returned_load = true;
            break;
        case Service::ngs2_query:
            if (!ngs2_loaded()) throw std::runtime_error("ngs2_not_loaded");
            if (!run(services::ngs2_query_binding, [&](const auto& args) {
                if (args.rsi != call.output) throw std::runtime_error("invalid_platform_call");
                return services::Ngs2::query(engine.memory(), args.rdi, args.rsi);
            })) return event;
            returned_query = true;
            break;
        case Service::thread_pad_destroy:
            if (!run(services::thread_pad_destroy_binding, [&](const auto& args) {
                if (args.rdi != call.output || active_fs != caller.fs || launching())
                    throw std::runtime_error("invalid_worker_destroy");
                destroy_pad(args.rdi);
                return args.rax;
            })) return event;
            break;
        case Service::thread_pad_release: {
            if (!run(services::thread_pad_release_binding, [&](const auto& args) {
                if (args.rdi != call.output || !launching() || active_fs == caller.fs)
                    throw std::runtime_error("invalid_worker_release");
                signal_worker(event);
                return args.rax;
            })) return event;
            // The worker owns its callable and has returned from _Release.
            // Resume only the waiting parent for the remainder of _Launch.
            uint64_t payload{};
            if (main.worker_delete) {
                const auto& release = *main.worker_delete;
                payload = stack_word(engine, active_fs + worker_stack_top - 72);
                if (release.length != 16 || payload != release.output + parked_count * 16 ||
                    last_allocation != payload || !heap.owns(payload, 16) ||
                    uint32_t(stack_word(engine, payload)) != parked_count ||
                    stack_word(engine, payload + 8) != release.source)
                    throw std::runtime_error("invalid_worker_payload");
            }
            active_fs = caller.fs;
            event = resume_launch(event, call.output, payload);
            if (event.exit.reason != cpu::Reason::stopped) return event;
            ++main_services;
            break;
        }
        case Service::thread_pad_launch:
            if (!run(services::thread_pad_launch_binding, [&](const auto& args) {
                if (runnable.size() != 1 || launching() || args.rdi != call.output ||
                    args.rsi != call.source || call.length < init.text_begin ||
                    call.length >= init.text_end || active_fs != caller.fs)
                    throw std::runtime_error("invalid_worker_launch");
                // Compatibility profile supplies its reserved TCB and stack region.
                const uint64_t tls = 0x68000000 + parked_count * 0x50000;
                launch_worker(event, call.length, tls, main.return_pc);
                active_fs = tls;
                return args.rax;
            })) return event;
            break;
        case Service::thread_pad_construct:
            if (!run(services::thread_pad_construct_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                construct_pad(args.rdi);
                return args.rax;
            })) return event;
            break;
        case Service::reallocate:
            if (!run(services::realloc_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.length)
                    throw std::runtime_error("invalid_platform_call");
                return invoke_registered(args);
            })) return event;
            // A failed resize leaves the original allocation and its extent live.
            if (!call.output || event.exit.state.rax) {
                scalar_objects.erase(call.output);
                last_allocation = event.exit.state.rax;
                allocation_size = call.length;
            }
            break;
        case Service::deallocate:
            if (!run(services::free_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                if (call.before_free &&
                    (last_allocation != args.rdi || !heap.contains(args.rdi, allocation_size) ||
                     !call.before_free(engine, args.rdi, allocation_size)))
                    throw std::runtime_error("invalid_release_source");
                return invoke_registered(args);
            })) return event;
            if (joined_worker) worker_allocations.erase(call.output);
            scalar_objects.erase(call.output);
            if (call.before_free) {
                if (heap.contains(call.output, 1)) throw std::runtime_error("release_still_owned");
                ++guarded_releases;
            }
            if (last_allocation == call.output) {
                last_allocation.reset();
                allocation_size = 0;
            }
            break;
        case Service::operator_delete:
            if (!run(services::operator_delete_binding, [&](const auto& args) {
                if (!joined_worker || !joined_worker->payload || args.rdi != joined_worker->payload)
                    throw std::runtime_error("invalid_worker_delete");
                heap.retire_callable(args.rdi);
                if (last_allocation == args.rdi) {
                    last_allocation.reset();
                    allocation_size = 0;
                }
                joined_worker->payload = 0;
                return args.rax;
            })) return event;
            break;
        case Service::operator_new:
        case Service::callback_allocate:
        case Service::allocate:
            if (!run(call.service == Service::operator_new ? services::operator_new_binding : services::malloc_binding, [&](const auto& args) {
                if (args.rdi != call.length) throw std::runtime_error("invalid_platform_call");
                return invoke_registered(args);
            })) return event;
            if (joined_worker) {
                if (event.exit.state.rax) worker_allocations.insert(event.exit.state.rax);
            } else {
                last_allocation = event.exit.state.rax;
                allocation_size = call.length;
            }
            break;
        case Service::ngs2_create:
            if (!returned_query || !last_allocation || !*last_allocation || allocation_size != Audio::system_buffer_size)
                throw std::runtime_error("ngs2_missing_workspace");
            if (!run(services::ngs2_create_binding, [&](const auto& args) {
                if (args.rsi != call.source || args.rdx != call.output ||
                    stack_word(engine, args.rsi) != *last_allocation ||
                    stack_word(engine, args.rsi + 8) != services::Ngs2::system_buffer_size)
                    throw std::runtime_error("invalid_platform_call");
                return ngs2.create(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            returned_system = services::Ngs2::system_handle;
            break;
        case Service::rack_query:
            if (!returned_system) throw std::runtime_error("ngs2_missing_system");
            if (!run(services::ngs2_rack_query_binding, [&](const auto& args) {
                if (args.rdi != call.source || args.rsi != call.options || args.rdx != call.output)
                    throw std::runtime_error("invalid_platform_call");
                return ngs2.rack_query(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            rack(call.source).queried = true;
            break;
        case Service::rack_create: {
            auto& expected = rack(call.length);
            if (!expected.queried || !last_allocation || !*last_allocation || allocation_size != expected.size)
                throw std::runtime_error("ngs2_missing_workspace");
            if (!run(services::ngs2_rack_create_binding, [&](const auto& args) {
                if (args.rdx != call.options || args.rsi != call.length || args.rcx != call.source || args.r8 != call.output ||
                    stack_word(engine, args.rcx) != *last_allocation ||
                    stack_word(engine, args.rcx + 8) != expected.size)
                    throw std::runtime_error("invalid_platform_call");
                return ngs2.rack_create(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx, args.r8);
            })) return event;
            expected.returned = expected.handle;
            break;
        }
        case Service::rack_info:
            if (!run(services::ngs2_rack_info_binding, [&](const auto& args) {
                if (args.rsi != call.output || args.rdx != call.length)
                    throw std::runtime_error("invalid_platform_call");
                return ngs2.rack_info(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            returned_info = true;
            break;
        case Service::voice_handle:
            if (!run(services::ngs2_voice_handle_binding, [&](const auto& args) {
                if (args.rsi != call.source || args.rdx != call.output)
                    throw std::runtime_error("invalid_platform_call");
                if (sampler_step && args.rdi != call.length)
                    throw std::runtime_error("invalid_sampler_rack");
                return ngs2.voice_handle(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            ++looked_up;
            break;
        case Service::sampler_pitch:
        case Service::voice_control:
            if (!run(services::ngs2_voice_control_binding, [&](const auto& args) {
                if (args.rdi != call.source || args.rsi != call.output)
                    throw std::runtime_error("invalid_platform_call");
                if (call.service == Service::sampler_pitch)
                    return ngs2.sampler_pitch(engine.memory(), args.rdi, args.rsi);
                if (sampler_step) return ngs2.sampler_control(engine.memory(), args.rdi, args.rsi);
                return ngs2.voice_control(engine.memory(), args.rdi, args.rsi);
            })) return event;
            ++configured;
            break;
        case Service::sampler_block:
            if (!run(services::ngs2_voice_control_binding, [&](const auto& args) {
                if (args.rdi != call.source || args.rsi != call.output)
                    throw std::runtime_error("invalid_platform_call");
                return ngs2.sampler_block(engine.memory(), args.rdi, args.rsi, call.options, direct_memory);
            })) return event;
            ++configured;
            break;
        case Service::sampler_play:
            if (!run(services::ngs2_voice_run_binding, [&](const auto& args) {
                if (args.rdi != call.source || args.rsi != call.output || args.rdx != call.length)
                    throw std::runtime_error("invalid_platform_call");
                return ngs2.sampler_play(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            playing = ngs2.voice_playing(call.source);
            ++play_count;
            break;
        case Service::mixer_gain:
        case Service::sampler_gain:
            if (!run(services::ngs2_voice_run_binding, [&](const auto& args) {
                if (args.rsi != call.output || args.rdx != call.length ||
                    stack_word(engine, args.rsp + 24) != args.rdi)
                    throw std::runtime_error("invalid_platform_call");
                if (call.service == Service::mixer_gain)
                    return ngs2.mixer_gain(engine.memory(), args.rdi, args.rsi, args.rdx);
                return ngs2.sampler_gain(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            break;
        case Service::voice_run:
            if (!run(services::ngs2_voice_run_binding, [&](const auto& args) {
                if (args.rdi != call.source || args.rsi != call.output || args.rdx != call.length)
                    throw std::runtime_error("invalid_platform_call");
                if (sampler_step) return ngs2.sampler_run(engine.memory(), args.rdi, args.rsi, args.rdx);
                return ngs2.voice_run(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            // Sampler routing and gain commands are not PLAY events.
            if (sampler_step) break;
            playing = ngs2.voice_playing(call.source);
            ++play_count;
            break;
        case Service::attr_init:
            if (!run(services::thread_attr_init_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return guest_threads.attr_init(engine.memory(), args.rdi);
            })) return event;
            break;
        case Service::attr_stack:
            if (!run(services::thread_attr_stack_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.length)
                    throw std::runtime_error("invalid_platform_call");
                return guest_threads.attr_stack(engine.memory(), args.rdi, args.rsi);
            })) return event;
            break;
        case Service::thread_create:
            if (!run(services::thread_create_binding, [&](const auto& args) {
                if (runnable.size() != 1 || args.rdi != call.output || args.rsi != call.source ||
                    args.rdx != call.length || args.rdx < init.text_begin || args.rdx >= init.text_end ||
                    args.r8 != call.options)
                    throw std::runtime_error("invalid_platform_call");
                return guest_threads.create(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx, args.r8);
            })) return event;
            thread_result = static_cast<uint32_t>(event.exit.state.rax);
            break;
        case Service::attr_destroy:
            if (!run(services::thread_attr_destroy_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return guest_threads.attr_destroy(engine.memory(), args.rdi);
            })) return event;
            break;
        case Service::fill_run: {
            // A variable count of adjacent memset calls from the same site.
            // Every invocation must advance within a single bounded region.
            if (!call.output || !call.length || call.length > 4096 ||
                call.output > UINT64_MAX - call.length || call.source > UINT8_MAX ||
                !call.options || call.options > call.length)
                throw std::runtime_error("invalid_fill_run");
            uint64_t cursor = call.output;
            unsigned completed{};
            for (;;) {
                if (stopped(main.return_pc)) {
                    if (!next || !completed) throw std::runtime_error("missing_main_memset");
                    pending_boundary = true;
                    break;
                }
                const auto& a = event.exit.state;
                if (event.exit.reason != cpu::Reason::service) return event;
                if (event.exit.trap_pc != call.trap_pc || a.rsp != call.rsp ||
                    stack_word(engine, a.rsp) != call.return_pc) {
                    if (!completed) throw std::runtime_error("invalid_fill_run");
                    // Leave the already dispatched next call to its own
                    // handler, or report it as the final service boundary.
                    pending_boundary = true;
                    break;
                }
                if (a.rdi < cursor || a.rdi >= call.output + call.length ||
                    a.rsi > call.source || !a.rdx || a.rdx > call.options ||
                    a.rdx > call.output + call.length - a.rdi)
                    throw std::runtime_error("invalid_fill_run");
                const MainZeroFill fill{call.return_pc, a.rdi, a.rdx};
                cursor = a.rdi + a.rdx;
                if (!serve(regs.rsp, &fill, a.rsi)) return event;
                if (next) ++continued_calls;
                else if (completed) ++repeated_fills;
                ++completed;
                ++main_services;
                if (post_join.joined.slices)
                    post_join.returned(PostJoinTiming::Class::libc, main_services, StatePhase::none, elapsed, slices.count);
            }
            break;
        }
        case Service::fill:
            if (!main_fill({call.return_pc, call.output, call.length}, &call)) return event;
            break;
        case Service::strlcpy:
            if (!run(services::strlcpy_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.source || args.rdx != call.length)
                    throw std::runtime_error("invalid_platform_call");
                return invoke_registered(args);
            })) return event;
            break;
        case Service::save_data:
            if (!run(services::save_data_initialize_binding, [&](const auto& args) {
                return dialogs.initialize_save_data(args.rdi);
            })) return event;
            break;
        case Service::common_dialog:
            if (!run(services::common_dialog_initialize_binding, [&](const auto&) {
                return dialogs.initialize_common();
            })) return event;
            break;
        case Service::save_dialog:
            if (!run(services::save_dialog_initialize_binding, [&](const auto&) {
                return dialogs.initialize_save_dialog(modules.save_dialog_loaded());
            })) return event;
            break;
        case Service::save_create: {
            const bool repeated = saves.active();
            if (!run(services::save_mount_binding, [&](const auto& args) {
                if (!launch_step || (repeated ? save_point != call.output || !formatted_address
                                              : save_point || formatted_address) ||
                    args.rdi != call.source ||
                    args.rsi != call.output || stack_word(engine, args.rdi + 8) != call.source - 40)
                    throw std::runtime_error("invalid_platform_call");
                return saves.create(engine.memory(), args.rdi, args.rsi, save_data_initialized());
            })) return event;
            if (event.exit.state.rax != (repeated ? services::SaveMount::busy : 0) || !saves.active())
                throw std::runtime_error("save_create_failed");
            save_point = call.output;
            formatted_address = 0;
            break;
        }
        case Service::save_mount:
            if (!run(services::save_mount_binding, [&](const auto& args) {
                if (args.rdi != call.source || args.rsi != call.output)
                    throw std::runtime_error("invalid_platform_call");
                return services::SaveMount::mount(engine.memory(), args.rdi, args.rsi, save_data_initialized());
            })) return event;
            if (event.exit.state.rax == services::SaveMount::not_found) save_point = call.output;
            break;
        case Service::format:
            if (!run(services::snprintf_binding, [&](const auto& args) {
                return format_save_path(call, args);
            })) return event;
            retain_save_path(call);
            break;
        case Service::save_stat:
            if (!run(services::kernel_stat_binding, [&](const auto& args) {
                return stat_save_path(call, args);
            })) return event;
            break;
        case Service::save_unmount:
            if (!run(services::save_unmount_binding, [&](const auto& args) {
                if (!save_point || args.rsi != call.output || args.rsi != save_point)
                    throw std::runtime_error("invalid_platform_call");
                return saves.unmount(engine.memory(), args.rdi, args.rsi, save_data_initialized());
            })) return event;
            // A mismatched point leaves the live slot available for retry.
            if (!saves.active()) save_point = formatted_address = 0;
            break;
        case Service::uds_initialize:
            if (!run(services::uds_initialize_binding, [&](const auto& args) {
                if (!modules.uds_loaded() || args.rdi != call.output)
                    throw std::runtime_error("invalid_uds_setup");
                return uds.initialize(engine.memory(), args.rdi);
            })) return event;
            break;
        case Service::uds_context:
            if (!run(services::uds_create_context_binding, [&](const auto& args) {
                if (args.rdi != call.output || !returned_user || args.rsi != *returned_user)
                    throw std::runtime_error("invalid_platform_call");
                return uds.create_context(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx);
            })) return event;
            break;
        case Service::uds_handle:
            if (!run(services::uds_create_handle_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return uds.create_handle(engine.memory(), args.rdi);
            })) return event;
            break;
        case Service::uds_register:
            if (!run(services::uds_register_context_binding, [&](const auto& args) {
                return uds.register_context(args.rdi, args.rsi, args.rdx);
            })) return event;
            break;
        case Service::protect_data:
            if (!run(services::mprotect_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.length || args.rdx != call.source)
                    throw std::runtime_error("invalid_platform_call");
                return services::protect_data(engine, args.rdi, args.rsi, args.rdx);
            })) return event;
            break;
        case Service::agc_init:
            if (!run(services::agc_init_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return agc.initialize(engine.memory(), args.rdi, args.rsi);
            })) return event;
            break;
        case Service::agc_defaults:
        case Service::agc_internal: {
            const bool internal = call.service == Service::agc_internal;
            if (!run(internal ? services::agc_internal_binding : services::agc_defaults_binding,
                     [&](const auto& args) {
                if (!agc.initialized() || call.output != (internal ? services::Defaults::internal_base :
                                                                     services::Defaults::public_base))
                    throw std::runtime_error("invalid_agc_setup");
                return services::Defaults::get(engine, args.rdi, internal);
            })) return event;
            break;
        }
        case Service::agc_trinity:
            if (!run(services::agc_trinity_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return agc.trinity(engine.memory(), args.rdi);
            })) return event;
            break;
        case Service::registration_query:
            if (!run(services::registration_query_binding, [&](const auto& args) {
                if (!agc.initialized() || args.rdi != call.output || !call.options)
                    throw std::runtime_error("invalid_driver_query");
                return services::registration_query(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            break;
        case Service::direct_allocate:
            if (!run(services::direct_allocate_binding, [&](const auto& args) {
                if (args.rdi != call.length || args.rsi != call.source || args.rcx != call.output)
                    throw std::runtime_error("invalid_platform_call");
                return direct_memory.allocate(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx,
                                              sample_step && joined_worker != nullptr);
            })) return event;
            break;
        case Service::direct_label:
            if (!run(services::sprintf_s_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.length || args.rdx != call.source)
                    throw std::runtime_error("invalid_platform_call");
                return services::guest_sprintf_s(engine.memory(), args.rdi, args.rsi, args.rdx,
                                                 args.rcx, args.r8, args.rax);
            })) return event;
            break;
        case Service::cpu_map:
        case Service::direct_map:
            if (!run(services::direct_map_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.length || args.r9 != call.source ||
                    stack_word(engine, args.rsp + 8) != call.options)
                    throw std::runtime_error("invalid_platform_call");
                const bool cpu_only = call.service == Service::cpu_map;
                if (cpu_only && (!cpu_physical || *cpu_physical != args.r8))
                    throw std::runtime_error("invalid_cpu_mapping");
                return direct_memory.map_named(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx,
                    args.r8, args.r9, call.options, [&](uint64_t, services::DirectView view) {
                        view.install(engine);
                    }, cpu_only);
            })) return event;
            break;
        case Service::default_owner:
        case Service::max_name_length: {
            const bool owner = call.service == Service::default_owner;
            if (!run(owner ? services::default_owner_binding : services::max_name_length_binding,
                     [&](const auto& args) {
                if (!agc.initialized() || args.rdi != call.output || !call.options)
                    throw std::runtime_error("invalid_driver_query");
                return owner ? services::default_owner(engine.memory(), args.rdi)
                             : services::max_name_length(engine.memory(), args.rdi);
            })) return event;
            break;
        }
        case Service::mutex_lock:
        case Service::mutex_unlock: {
            const bool unlock = call.service == Service::mutex_unlock;
            if (!run(unlock ? services::mutex_unlock_binding : services::mutex_lock_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return constructor_services.mutex(engine.memory(), args.fs, args.rdi, unlock);
            })) return event;
            break;
        }
        case Service::thread_join:
            if (!run(services::thread_join_binding, [&](const auto& args) {
                if (runnable.size() != 1 || !waits.waiting.empty() || active_fs != caller.fs ||
                    !args.rdi || args.rsi || args.rdi == active_fs)
                    throw std::runtime_error("invalid_join");
                join_worker(event);
                active_fs = args.rdi;
                if (main.decoder) engine.set_service_stop(joined_worker->thread, first_decoder_entry(*main.decoder));
                return args.rax;
            })) return event;
            continue;
        case Service::sort_u32:
            if (!run(services::qsort_binding, [&](const auto& args) {
                if (!joined_worker || !main.unsigned_comparator || args.rcx != call.source ||
                    args.rcx < init.text_begin || args.rcx >= init.text_end ||
                    !main.unsigned_comparator(engine, args.rcx, init.text_end, call.options != 0))
                    throw std::runtime_error("unsupported_sort_comparator");
                services::sort_u32(engine.memory(), args.rdi, args.rsi, call.options != 0);
                return args.rax;
            })) return event;
            break;
        case Service::memcmp:
            if (!run(services::memcmp_binding, [&](const auto& args) {
                return services::guest_memcmp(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            break;
        case Service::thread_id:
            if (!run(services::thread_id_binding, invoke_registered)) return event;
            break;
        case Service::scalar_math:
        case Service::float_math:
        case Service::ldexp:
        case Service::powf:
        case Service::sinf:
        case Service::cosf:
        case Service::fmodf:
        case Service::remainderf:
            if (!run_scalar(call.service, call.output, profile, run).value()) return event;
            break;
        case Service::language:
            if (!run(services::system_param_binding, [&](const auto& args) {
                if (args.rsi != call.output) throw std::runtime_error("invalid_platform_call");
                return system_status.language(engine.memory(), args.rdi, args.rsi);
            })) return event;
            break;
        case Service::scratch: {
            const auto op = static_cast<ScratchOp>(call.length);
            const auto binding = op == ScratchOp::nop ? scratch_nop_binding :
                                 op == ScratchOp::write ? scratch_write_binding :
                                 op == ScratchOp::release ? scratch_release_binding : scratch_wait_binding;
            if (!update_active || !run(binding, [&](const auto& args) {
                const auto builder = call.output + 0x468;
                if (!agc.initialized() || !command_buffer || stack_word(engine, builder) != builder + 0x80 ||
                    stack_word(engine, builder + 8) != call.parent_return)
                    throw std::runtime_error("invalid_scratch_caller");
                return agc_scratch(engine, args, op, call.output, call.source, call.surface_sync);
            })) return event;
            scratch_ready = op == ScratchOp::wait ? call.output : 0;
            break;
        }
        case Service::scratch_copy:
            if (!update_active || !run(services::memcpy_binding, [&](const auto& args) {
                if (scratch_ready != call.source || command_buffer != call.output || !call.callers ||
                    !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    !valid_scratch_copy(engine, args, command_buffer, command_base, scratch_ready, call.surface_sync))
                    throw std::runtime_error("invalid_scratch_copy");
                acquire_buffer.pin(engine, command_buffer);
                return services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
            })) return event;
            if (!standalone_sync_step &&
                (cycle_site || call.surface_sync || pixel_step == PixelStep::flush || target_sync || stream_sync))
                surface_cursor.scratch_copied();
            scratch_ready = 0;
            relocated = event.exit.state.rax;
            next_patch = PatchOp::payload;
            break;
        case Service::scratch_patch: {
            const auto op = static_cast<PatchOp>(call.length);
            const auto binding = op == PatchOp::payload ? payload_binding :
                                 op == PatchOp::write ? patch_write_binding :
                                 op == PatchOp::wait ? patch_wait_binding : patch_release_binding;
            if (!update_active || !run(binding, [&](const auto& args) {
                if (op != next_patch || !relocated || command_buffer != call.source || !call.callers ||
                    !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    stack_word(engine, command_buffer + 16) != relocated + sizeof(scratch_words) ||
                    (op == PatchOp::payload && args.rdi != call.output))
                    throw std::runtime_error("invalid_scratch_patch");
                return agc_patch(engine, args, op, relocated, call.surface_sync);
            })) return event;
            if (op == PatchOp::release) {
                acquire_builder = call.callers->rbp;
                acquire_label = (relocated + 11) & ~uint64_t{7};
                relocated = 0;
            } else next_patch = op == PatchOp::payload ? PatchOp::write :
                              op == PatchOp::write ? PatchOp::wait : PatchOp::release;
            break;
        }
        case Service::acquire:
            if (!update_active || !run(acquire_binding, [&](const auto& args) {
                acquire_buffer.verify(engine, args.rdi);
                if (!agc.initialized() || args.rdi != command_buffer || args.rdi != call.output ||
                    (call.source ? !acquire_label : !global_pending) || !call.callers ||
                    call.callers->rbp != acquire_builder + (call.source ? 0 : 0x80) ||
                    !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }))
                    throw std::runtime_error("invalid_acquire_caller");
                if (surface_pass == &main.repeated_lines && !call.source) {
                    const auto& target = main.third_draw_passes.back();
                    if (!call.surface_sync || !main.sampler_pass.context.restores(
                            surface_pass->context, main.later_restore.context) ||
                        !main.sampler_restore.matches(args.rsp, command_buffer, main.nested_surface.storage,
                            target.slot, target.target, surface_pass->context,
                            [&](uint64_t a) { return stack_word(engine, a); }))
                        throw std::runtime_error("invalid_sampler_restore");
                }
                if (surface_pass == &main.next_state && !call.source && !pixel_surface.end) {
                    const auto& target = main.sampler_pass;
                    if (!call.surface_sync || !main.pixel_sampler.matches(args.rsp, command_buffer,
                            main.nested_surface.storage, target.slot, target.target, surface_pass->context,
                            [&](uint64_t a) { return stack_word(engine, a); }))
                        throw std::runtime_error("invalid_pixel_sampler");
                }
                if (surface_pass == &main.after_six && !call.source && !outer_surface.end &&
                    (!call.surface_sync || !outer_sampler(args.rsp, main.topology_bias, command_buffer,
                        main.nested_surface.storage, surface_pass->context,
                        [&](uint64_t a) { return stack_word(engine, a); })))
                    throw std::runtime_error("invalid_outer_sampler");
                if (surface_pass == &main.pixel_follow && !call.source &&
                    (!call.surface_sync || !main.direct_sampler(sampled_targets, args.rsp, command_buffer,
                        [&](uint64_t address) { return stack_word(engine, address); })))
                    throw std::runtime_error("invalid_direct_sampler");
                if (direct_flush && pixel_step == PixelStep::sampler && !call.source &&
                    !main.after_direct_sample(args.rsp, command_buffer,
                        [&](uint64_t address) { return stack_word(engine, address); }))
                    throw std::runtime_error("invalid_direct_sample");
                if (nested_sample == SampleStep::sync && !call.source) {
                    auto word = [&](uint64_t a) { return stack_word(engine, a); };
                    if (nested_target == &main.after_inputs
                        ? !input_sample_owner(args.rsp, main.topology_bias, command_buffer, *nested_target, word)
                        : outer_sample
                        ? !outer_sample_owner(args.rsp, main.topology_bias, command_buffer, *nested_target, word)
                        : !nested_sample_owner(args.rsp, main.topology_bias, command_buffer, *nested_target,
                                               word, nested_target == &main.sampled_surface))
                        throw std::runtime_error("invalid_nested_sample");
                }
                if (sampling_clear && !call.source &&
                    !clear_sampler(args.rsp, main.topology_bias, command_buffer, main.after_clear.target,
                                   main.post_clear_surface, [&](uint64_t a) { return stack_word(engine, a); }))
                    throw std::runtime_error("invalid_clear_sampler");
                if (sampling_restored && !call.source &&
                    (!restored_sampler(args.rsp, main.topology_bias, command_buffer, main.nested_surface.storage,
                                       main.after_tiles.context, [&](uint64_t a) { return stack_word(engine, a); }) ||
                     stack_word(engine, main.nested_surface.storage + main.after_tiles.slot) != main.after_tiles.target))
                    throw std::runtime_error("invalid_restored_sampler");
                return agc_acquire(engine, args, call.source ? acquire_label : 0, call.surface_sync);
            })) return event;
            if (!standalone_sync_step &&
                (cycle_site || sampling_clear || sampling_restored || target_sync || stream_sync || nested_sample == SampleStep::sync || restarted_target.published ||
                pixel_step == PixelStep::flush || pixel_step == PixelStep::sampler ||
                ((surface_pass == &main.pixel_follow || surface_pass == &main.after_six ||
                  post_loop) && call.surface_sync)))
                pixel_order.returned(call);
            if (!standalone_sync_step &&
                (cycle_site || call.surface_sync || pixel_step == PixelStep::flush || target_sync || stream_sync))
                surface_cursor.acquired(call.source != 0);
            acquire_buffer.appended(call.source != 0);
            acquire_label = 0;
            global_pending = call.source != 0;
            if (!global_pending) {
                acquire_builder = 0;
                if (standalone_sync_step) break;
                if (cycle_site) {
                    restart_end = pixel_cursor.end = stack_word(engine, command_buffer + 16);
                    break;
                }
                if (stream_sync) {
                    restart_end = pixel_cursor.end = stack_word(engine, command_buffer + 16);
                    if (stream_step == StreamStep::acquire) pending_context = &main.stream_restore;
                    stream_step = stream_sync.next;
                    break;
                }
                if (call.surface_sync) sync_end = stack_word(engine, command_buffer + 16);
                if (installing_clear_target) {
                    if (!post_clear_upload.published || !call.surface_sync ||
                        call.callers->parent_resume != main.post_clear_surface.resume) return event;
                    installing_clear_target = false;
                    nested_target = &main.post_clear_surface;
                    binding_clear_state = true;
                    post_clear_upload.end = pixel_cursor.end = restart_end = sync_end;
                }
                if (sampling_clear) {
                    sampling_clear = false;
                    installing_clear_target = true;
                    post_clear_upload = {sync_end, context.table, context.count};
                    post_clear_upload.descriptor_tail = pixel_cursor.table;
                    pixel_cursor.end = restart_end = sync_end;
                }
                if (sampling_restored) {
                    sampling_restored = false;
                    pending_context = &main.after_sample;
                    restored_surface.end = pixel_cursor.end = restart_end = sync_end;
                }
                if (nested_sample == SampleStep::sync) {
                    if (!outer_sample && nested_target == &main.sampled_surface) outer_sample = true;
                    else nested_sample = SampleStep::writer;
                    restart_end = pixel_cursor.end = sync_end;
                }
                if (restarted_target.published) {
                    nested_target = restarting;
                    if (restarting == &main.after_static || restarting == &main.after_inputs)
                        pixel_cursor.end = sync_end;
                    restart_end = sync_end;
                    restarted_target.end = sync_end;
                }
                if (pixel_step == PixelStep::flush || pixel_step == PixelStep::sampler) {
                    if (static_dispatch.packet && pixel_step == PixelStep::sampler) {
                        if (surface_pass || outer_sample || nested_sample != SampleStep::inactive) return event;
                        using Next = StaticDispatch::Next;
                        switch (static_dispatch.acquired(engine, sync_end, main.samplers.inputs.size(), main.samplers.copy_index)) {
                        case Next::invalid: return event;
                        case Next::writer:
                            nested_sample = SampleStep::writer;
                            pixel_step = PixelStep::inactive;
                            break;
                        case Next::complete:
                            if (restarting || restarted_target.published) return event;
                            retained_dispatch = static_dispatch;
                            static_dispatch = {};
                            restarting = &main.after_inputs;
                            pixel_step = PixelStep::inactive;
                            break;
                        case Next::sampler: break;
                        }
                        restart_end = pixel_cursor.end = sync_end;
                        break;
                    }
                    if (static_sync.packet && !static_sync.draw_end)
                        static_sync.finish_flush(pixel_cursor.end, context, shader_list, config);
                    pixel_cursor.end = stack_word(engine, command_buffer + 16);
                    pixel_step = pixel_step == PixelStep::flush ? PixelStep::upload : PixelStep::restore;
                }
                if (surface_pass == &main.pixel_follow) {
                    ++sampled_targets;
                    pixel_cursor.end = sync_end;
                }
                if (surface_pass == &main.after_six && !outer_surface.end) {
                    outer_surface = {sync_end, context.table, context.count};
                    outer_surface.descriptor_tail = pixel_cursor.table;
                }
                if (surface_pass == &main.next_state && !pixel_surface.end)
                    pixel_surface = {sync_end, context.table, context.count};
                if (surface_pass == &main.repeated_lines) {
                    pending_context = &main.sampler_pass;
                    surface_pass = nullptr;
                }
                if (call.surface_sync && surface_pass && call.callers->parent_resume == surface_pass->surface_return) {
                    if (surface_pass == &main.sampler_pass) {
                        if (!main.compute_lines.context.repeats_lines(main.repeated_lines.context,
                                                                     surface_pass->context)) return event;
                        pixel_cursor = {sync_end, context.table};
                        pending_context = &main.compute_lines;
                    }
                    if (surface_pass == &main.after_six) {
                        if (!outer_surface.published || !outer_surface.descriptor_tail) return event;
                        pixel_cursor = {sync_end, outer_surface.descriptor_tail};
                        target_upload = true;
                        pixel_step = PixelStep::flush;
                    }
                    if (surface_pass == &main.after_tiles) {
                        sampling_restored = true;
                        restored_surface.end = pixel_cursor.end = restart_end = sync_end;
                    }
                    if (surface_pass == &main.after_sample) {
                        sampled_target.end = pixel_cursor.end = restart_end = sync_end;
                        clearing_target = true;
                        pixel_step = PixelStep::flush;
                    }
                    if (surface_pass == &main.after_clear) {
                        sampling_clear = true;
                        clear_surface.end = pixel_cursor.end = restart_end = sync_end;
                    }
                    if (surface_pass == &main.restored_pass) pending_context = &main.following_pass;
                    if (surface_pass == &main.third_draw_passes.back()) {
                        if (!main.later_lines.context.repeats_lines(main.stream_pass.context, surface_pass->context))
                            return event;
                        pending_context = &main.later_lines;
                    }
                    if (surface_pass == &main.next_state) {
                        pixel_step = PixelStep::flush;
                        pixel_cursor = {sync_end, context.table};
                    }
                    surface_pass = nullptr;
                }
            }
            break;
        case Service::draw_auto: {
            const bool streamed = streamed_vertices.has_value();
            const bool owned_tail_draw = post_sampler_tail && post_sampler_tail->draw_ready();
            if (!update_active || !vertex_entry || surface_pass || streamed == staged_vertices.has_value() ||
                (streamed ? !installed_stream : !main.vertex_copy) ||
                !run(draw_auto_binding, [&](const auto& args) {
                    if (!agc.initialized() || call.output != command_buffer || args.rdi != command_buffer ||
                        !call.callers || !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }) ||
                        !config.count || config.pending || context.pending || shader_list.pending ||
                        vertex_entry != config.table + (config.count - 1) * 8 || args.rsp < 0x50)
                        throw std::runtime_error("invalid_auto_draw_owner");
                    if (post_sampler_tail && post_sampler_tail->pending &&
                        post_sampler_tail->alternative != PostSamplerTail::Alternative::none &&
                        !post_sampler_tail->draw_ready())
                        throw std::runtime_error("invalid_owned_tail_draw_phase");
                    if (post_sampler_tail && post_sampler_tail->pending &&
                               post_sampler_tail->draw_ready()) {
                        const bool selected_stream = post_sampler_tail->alternative == PostSamplerTail::Alternative::stream_views;
                        if (!direct_tail.writer || !main.vertex_copy ||
                            (selected_stream ? !streamed_vertices : !staged_vertices) ||
                            (selected_stream ? staged_vertices.has_value() : streamed_vertices.has_value()) || surface_pass ||
                            !restored_sync.retained(engine, command_base) ||
                            !valid_command_buffer(engine, command_buffer, command_base, vertex_cursor, true,
                                                  post_sampler_tail->destination) || !call.callers ||
                            !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }))
                            throw std::runtime_error("invalid_owned_tail_draw");
                    } else if (direct_tail.outer) {
                        if (!outer_viewport.closes(engine, context.table, context.count,
                                                   context.table + 8 * context.count, direct_tail.tile + 1))
                            throw std::runtime_error("changed_draw_viewport");
                        if (!streamed || !valid_outer_config(engine, args.rsp - 0x30, main.vertex_config_template,
                            vertex_entry, true, *installed_stream, command_buffer, command_base, vertex_cursor,
                            main.topology_bias, main.nested_surface.storage, *streamed_vertices, direct_tail, true))
                            throw std::runtime_error("invalid_outer_draw");
                    } else if (streamed) {
                        if (!valid_stream_config(engine, args.rsp - 0x30, main.vertex_config_template, vertex_entry,
                                                 true, *installed_stream, command_buffer, command_base, vertex_cursor,
                                                 main.topology_bias, main.nested_surface.storage, *streamed_vertices, true, following_primitive,
                                                 restored_primitive ? input_sync.tail : 0))
                            throw std::runtime_error("invalid_stream_draw_owner");
                    } else if (direct_tail.writer) {
                        if (!direct_tail.config(engine, args.rsp - 0x50, command_buffer, command_base,
                                vertex_cursor, main.topology_bias, main.nested_surface.storage, *main.vertex_copy,
                                *staged_vertices, main.vertex_config_template, vertex_entry, true, true))
                            throw std::runtime_error("invalid_direct_draw");
                    } else if (!valid_vertex_config(engine, args.rsp - 0x50, main.vertex_config_template, vertex_entry,
                                             true, *main.vertex_copy, main.nested_surface, command_buffer,
                                             command_base, *staged_vertices, true))
                        throw std::runtime_error("invalid_auto_draw_owner");
                    indirect::verify_list(engine, config.packet, indirect::uc, config.table, config.count);
                    indirect::verify_list(engine, context.packet, indirect::cx, context.table, context.count);
                    indirect::verify_list(engine, shader_list.packet, indirect::sh, shader_list.table, shader_list.count);
                    if (!after_register_packets(command_base, vertex_cursor,
                                                {config.packet, context.packet, shader_list.packet}))
                        throw std::runtime_error("invalid_draw_cursor");
                    const auto source = direct_tail.outer ? DrawSource::outer : !streamed ? DrawSource::initial :
                                        restored_primitive ? DrawSource::restored :
                                        following_primitive ? DrawSource::following : DrawSource::streamed;
                    if (direct_tail.after_static()) {
                        if (nested_target != &main.after_static || !staged_vertices || static_sync.packet ||
                            direct_flush || outer_flush || clearing_target || target_upload ||
                            pixel_step != PixelStep::inactive)
                            throw std::runtime_error("invalid_static_draw_state");
                        StaticDrawSync pending{vertex_cursor, vertex_entry, command_base + direct_tail.destination_slot(),
                                               *staged_vertices};
                        if (!pending.pin(engine, command_base, context, shader_list, config))
                            throw std::runtime_error("invalid_static_draw_registers");
                        if (!static_copy.pin(engine, command_base, sample_copy.source, vertex_cursor))
                            throw std::runtime_error("invalid_static_pixel_source");
                        static_sync = pending;
                    } else if (direct_tail.after_inputs()) {
                        if (nested_target != &main.after_inputs || input_sync.packet || !staged_vertices ||
                            nested_sample != SampleStep::inactive || outer_sample ||
                            !prior_primitive.pin(engine, previous_primitive + 8))
                            throw std::runtime_error("invalid_input_draw_state");
                        input_sync = {vertex_cursor, vertex_entry, command_base + direct_tail.destination_slot(),
                                      *staged_vertices};
                        input_copy.source = input_pixels.packet.source;
                        if (!input_sync.pin(engine, command_base, context, shader_list, config) ||
                            !input_copy.pin(engine, command_base, vertex_cursor))
                            throw std::runtime_error("invalid_input_draw_registers");
                    } else if (restored_primitive) {
                        if (!streamed_vertices || !installed_stream || restored_sync.packet)
                            throw std::runtime_error("invalid_restored_draw_state");
                        restored_sync = {vertex_cursor, vertex_entry, installed_stream->output, *streamed_vertices};
                        if (!restored_sync.pin(engine, command_base, context, shader_list, config))
                            throw std::runtime_error("invalid_restored_draw_registers");
                    }
                    const auto packet = agc_draw_auto(engine, args, vertex_cursor, source);
                    // Pin the bytes at packet publication, before guest execution resumes.
                    if (streamed) {
                        if (post_sampler_tail && post_sampler_tail->pending &&
                            post_sampler_tail->alternative == PostSamplerTail::Alternative::stream_views) {
                            if (!post_sampler_tail->stream_identity_valid)
                                throw std::runtime_error("missing_owned_stream_identity");
                            vertex_capture.remember_stream(engine, direct_memory, command_base, packet,
                                post_sampler_tail->stream_identity.output,
                                post_sampler_tail->stream_identity.options, *streamed_vertices, source, vertex_entry);
                        } else {
                            vertex_capture.remember_stream(engine, direct_memory, command_base, packet,
                                installed_stream->output, installed_stream->options, *streamed_vertices, source, vertex_entry);
                        }
                    } else if (direct_tail.writer) {
                        vertex_capture.remember_direct(engine, direct_memory, command_base, packet,
                            owned_tail_draw ? post_sampler_tail->destination :
                                command_base + direct_tail.destination_slot(),
                            main.vertex_copy->options, *staged_vertices, vertex_entry);
                        if (direct_tail.after_inputs()) vertex_capture.remember_pixels(engine, input_pixels);
                    } else {
                        vertex_capture.remember(engine, direct_memory, command_base, packet,
                            main.vertex_copy->output, main.vertex_copy->options, *staged_vertices);
                    }
                    return packet;
                })) return event;
            if (post_sampler_tail && post_sampler_tail->pending && post_sampler_tail->phase == 3 &&
                post_sampler_tail->config_add_effect && !post_sampler_tail->published)
                post_sampler_tail->published_draw();
            next_pass = direct_tail.writer ? nullptr : restored_primitive ? &main.after_stream :
                        !streamed ? &main.post_pass :
                        following_primitive ? &main.third_draw_passes.front() : &main.stream_pass;
            context.drawn = config.drawn = shader_list.drawn = true;
            if (dynamic_agc && !dynamic_agc_active && owned_tail_draw && post_sampler_tail &&
                post_sampler_tail->published) {
                dynamic_agc_state.adopt(indirect::cx, context.packet, command_buffer, context.table,
                                        static_cast<uint32_t>(context.count), context.capacity);
                dynamic_agc_state.adopt(indirect::sh, shader_list.packet, command_buffer, shader_list.table,
                                        static_cast<uint32_t>(shader_list.count), shader_list.capacity);
                dynamic_agc_state.adopt(indirect::uc, config.packet, command_buffer, config.table,
                                        static_cast<uint32_t>(config.count), config.capacity);
                dynamic_agc_state.activate_capture(engine, command_buffer);
                if (draw_timeline) draw_timeline->activate(*dynamic_agc_state.baseline());
                dynamic_agc_active = true;
            }
            if (direct_tail.outer) {
                if (target_site != main.outer_sync.end() || main.outer_sync.empty()) return event;
                pixel_cursor = {vertex_cursor + 12, command_base + direct_tail.destination_slot()};
                if (final_tile(tile) && !prior_primitive.pin(engine, previous_primitive + 8)) return event;
                draw_sync = {vertex_cursor, vertex_entry, pixel_cursor.table, tile};
                target_site = main.outer_sync.begin();
            } else if (direct_tail.post_clear()) {
                if (nested_target != &main.post_clear_surface || restarting || restarted_target.published ||
                    tile != gpu::outer_stream_limit || context.capacity != 244 || context.count != 210 ||
                    shader_list.count != 18 || config.count != 8 ||
                    !prior_primitive.pin(engine, previous_primitive + 8)) return event;
                pixel_cursor = {vertex_cursor + 12, command_base + direct_tail.destination_slot()};
                restarting = &main.after_static;
            } else if (direct_tail.after_static()) {
                pixel_cursor = {vertex_cursor + 12, static_sync.tail};
                pixel_step = PixelStep::flush;
            } else if (direct_tail.after_inputs()) {
                pixel_cursor = {vertex_cursor + 12, input_sync.tail};
                input_sync.finish_flush(pixel_cursor.end, context, shader_list, config);
                outer_sample = true;
                nested_sample = SampleStep::sync;
            } else if (direct_tail.nested) {
                if (!prior_primitive.pin(engine, previous_primitive + 8) ||
                    !sample_copy.pin(engine, command_base, vertex_cursor)) return event;
                nested_sample = SampleStep::sync;
                pixel_cursor = {vertex_cursor + 12, command_base + direct_tail.destination_slot()};
            } else if (direct_tail.writer && !direct_tail.nested) {
                direct_flush = true;
                pixel_cursor = {vertex_cursor + 12, command_base + direct_tail.destination_slot()};
                pixel_step = PixelStep::flush;
            }
            if (owned_tail_draw && post_sampler_tail && post_sampler_tail->published)
                pixel_cursor.table = post_sampler_tail->destination;
            if (restored_primitive) {
                pixel_cursor.end = vertex_cursor + 12;
                restored_sync.finish_flush(pixel_cursor.end, context, shader_list, config);
                restored_primitive = false;
            }
            direct_tail = {};
            if (post_sampler_tail && post_sampler_tail->pending && post_sampler_tail->phase == 4)
                post_sampler_tail.reset();
            restart_end = vertex_cursor + 12;
            vertex_entry = vertex_cursor = 0;
            drawn_vertices = streamed ? streamed_vertices : staged_vertices;
            staged_vertices.reset();
            streamed_vertices.reset();
            installed_stream.reset();
            break;
        }
        case Service::event_write:
            if (standalone_sync_step) {
                if (!run(event_write_binding, [&](const auto& args) { return agc_event_write(engine, args); })) return event;
                break;
            }
            if (!update_active || !run(event_write_binding, [&](const auto& args) {
                rejected_event_caller = event_caller_rejection(agc.initialized(), command_buffer, call, args,
                    [&](uint64_t a) { return stack_word(engine, a); });
                if (rejected_event_caller)
                    throw std::runtime_error("invalid_event_caller");
                return agc_event_write(engine, args);
            })) return event;
            if (cycle_site || sampling_clear || sampling_restored || target_sync || stream_sync || nested_sample == SampleStep::sync || restarted_target.published ||
                pixel_step == PixelStep::flush || pixel_step == PixelStep::sampler ||
                ((surface_pass == &main.pixel_follow || surface_pass == &main.after_six ||
                  post_loop) && call.surface_sync))
                pixel_order.returned(call);
            if (cycle_site || call.surface_sync || pixel_step == PixelStep::flush || target_sync || stream_sync)
                surface_cursor.event_written();
            break;
        case Service::pad_vibration:
            if (!update_active || !run(services::pad_set_vibration_binding, [&](const auto& args) {
                if (!returned_pad || args.rdi != *returned_pad || args.rsi != call.output)
                    throw std::runtime_error("invalid_platform_call");
                return pad.set_vibration(engine.memory(), args.rdi, args.rsi);
            })) return event;
            break;
        case Service::port_info:
            if (!update_active || !run(services::ngs2_voice_get_port_info_binding, [&](const auto& args) {
                const auto index = stack_word(engine, args.rsp + 32);
                if (args.rbp != args.rsp + 72 || args.rdx != call.output || args.rcx != 24 ||
                    index >= services::Ngs2::sampler_voices ||
                    stack_word(engine, args.rsp + 24) != call.source + 8 * index ||
                    stack_word(engine, call.source + 8 * index) != args.rdi)
                    throw std::runtime_error("invalid_sampler_port_caller");
                return ngs2.voice_get_port_info(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx);
            })) return event;
            break;
        case Service::random:
            if (!update_active || !run(services::rand_binding, [&](const auto& args) {
                if (args.rbp != call.output || !call.output ||
                    stack_word(engine, args.rbp) != call.output + 0xc0)
                    throw std::runtime_error("invalid_random_caller");
                return invoke_registered(args);
            })) return event;
            break;
        case Service::guard_acquire:
        case Service::guard_release: {
            const bool enter = call.service == Service::guard_acquire;
            if (!update_active || !run(enter ? services::guard_acquire_binding : services::guard_release_binding,
                    [&](const auto& args) {
                if (args.rdi != call.output || args.rbp != args.rsp + 0xb8)
                    throw std::runtime_error("invalid_update_guard");
                return enter ? update_guard.acquire(engine.memory(), args.rdi)
                             : update_guard.release(engine.memory(), args.rdi);
            })) return event;
            break;
        }
        case Service::sh_upload:
        case Service::compute_list:
        case Service::compute_dispatch: {
            const bool upload_data = call.service == Service::sh_upload;
            const bool list = call.service == Service::compute_list;
            const auto binding = upload_data ? sh_direct_binding : list ? compute_list_binding : compute_dispatch_binding;
            if (!update_active || !run(binding, [&](const auto& args) {
                const auto frame = call.rsp + (upload_data ? 0xe8 : 0xc8);
                const auto parent = stack_word(engine, frame + 8);
                if (!agc.initialized() || compute_next != call.service || args.rdi != command_buffer ||
                    args.rdi != call.output || main.embedded_shaders.size() < 2 || embedded != main.embedded_shaders.end() ||
                    stack_word(engine, frame - 0xa8) != args.rdi || stack_word(engine, frame) != frame + 0x70 ||
                    (parent != call.source && parent != call.length) || stack_word(engine, frame + 0x78) != call.parent_return)
                    throw std::runtime_error("invalid_compute_caller");
                if (!valid_command_buffer(engine, command_buffer, command_base, compute_cursor) ||
                    (!upload_data && parent != compute_parent))
                    throw std::runtime_error("invalid_compute_buffer");
                const auto& program = main.embedded_shaders[1];
                const auto header = stack_word(engine, program.output);
                const auto* shader = shaders.verified(engine.memory(), header);
                if (header != program.source || !shader || shader->type)
                    throw std::runtime_error("invalid_compute_shader");
                // The zero-stride caller builds a 16-byte element view. Its
                // descriptor holds the dispatch count, not the surface pointer.
                const auto descriptor = stack_word(engine, frame - 0x60);
                const auto records = uint32_t(stack_word(engine, frame - 0x58));
                const auto surface = stack_word(engine, frame - 0xb8);
                if (upload_data) {
                    if (!call.callers || args.rbp != call.callers->rbp || stack_word(engine, args.rbp) != frame ||
                        stack_word(engine, args.rbp + 8) != call.callers->resume ||
                        args.r8 != args.rdx || args.r9 != args.rcx || !records ||
                        (descriptor & 0xffffffffffffull) != surface || ((descriptor >> 48) & 0x3fff) != 16 ||
                        !engine.gpu_readable(surface, uint64_t(records) * 16))
                        throw std::runtime_error("invalid_compute_descriptor");
                    compute_parent = parent;
                    compute_records = records;
                    return agc_sh_upload(engine, args);
                }
                if (args.rbp != frame || records != compute_records)
                    throw std::runtime_error("invalid_compute_frame");
                if (list) {
                    if (args.rsi != stack_word(engine, header + 32) || args.rdx != ((stack_word(engine, header + 88) >> 32) & 255))
                        throw std::runtime_error("invalid_compute_registers");
                    return agc_compute_list(engine, args);
                }
                if (args.rsi != records || !valid_compute_modifier(engine, header, args.r8))
                    throw std::runtime_error("invalid_compute_groups");
                return agc_compute_dispatch(engine, args);
            })) return event;
            if (surface_pass == &main.sampler_pass && call.service == Service::compute_dispatch)
                dispatched_surface = {event.exit.state.rax, context.table, context.count, compute_records};
            // Both writers return the address of the just-published packet.
            compute_cursor = upload_data ? event.exit.state.rax + 40 : list ? event.exit.state.rax + 88 : 0;
            if (compute_site) {
                if (!cycle_dispatch->pin(engine, command_buffer, command_base, event.exit.state.rax,
                                        pixel_cursor.table, compute_records)) return event;
                restart_end = pixel_cursor.end = compute_cursor ? compute_cursor : event.exit.state.rax + 20;
                if (compute_cursor) {
                    cycle_compute->advanced(pixel_cursor.end);
                    cycle_sync = *cycle_compute;
                } else {
                    stream_successor = cycle_compute->after_dispatch(engine, *cycle_dispatch, pixel_cursor);
                    if (!stream_successor || !published_draws.finish_cycle(engine, command_base)) return event;
                }
            } else if (stream_step == StreamStep::compute) {
                if (!stream_dispatch.pin(engine, command_buffer, command_base, event.exit.state.rax,
                                         pixel_cursor.table, compute_records)) return event;
                pixel_cursor.end = compute_cursor ? compute_cursor : event.exit.state.rax + 20;
                if (!compute_cursor) stream_step = StreamStep::target;
            } else if (pixel_step == PixelStep::upload) {
                if (nested_target == &main.after_static &&
                    !static_dispatch.pin(engine, command_buffer, command_base, event.exit.state.rax,
                                         pixel_cursor.table, compute_records)) return event;
                pixel_cursor.end = compute_cursor ? compute_cursor : event.exit.state.rax + 20;
                if (call.service == Service::compute_dispatch) {
                    if (clearing_target) {
                        if (surface_pass || context.pending || context.count != 132 ||
                            main.after_clear.context.state != main.after_sample.context.state ||
                            main.after_clear.surface_return == main.after_sample.surface_return)
                            throw std::runtime_error("invalid_restored_clear");
                        clear_dispatch = {event.exit.state.rax, pixel_cursor.table, compute_records};
                        clear_surface = {pixel_cursor.end, context.table, context.count};
                        clear_surface.descriptor_tail = pixel_cursor.table;
                        surface_pass = &main.after_clear;
                        pixel_step = PixelStep::inactive;
                        clearing_target = false;
                    } else if (target_upload) {
                        if (target_site != main.outer_sync.begin() || target_site == main.outer_sync.end())
                            throw std::runtime_error("invalid_outer_sync");
                        target_dispatch = {event.exit.state.rax, pixel_cursor.table, compute_records};
                        target_upload = false;
                        pixel_step = PixelStep::inactive;
                    } else if (outer_flush) {
                        if (nested_target != &main.sampled_surface || surface_pass || next_pass ||
                            !context.drawn || !shader_list.drawn || !config.drawn)
                            throw std::runtime_error("invalid_outer_dispatch");
                        outer_dispatch = {event.exit.state.rax, pixel_cursor.table, compute_records};
                        next_pass = &main.after_six;
                        nested_target = &main.nested_surface;
                        restart_end = pixel_cursor.end;
                        outer_flush = false;
                        pixel_step = PixelStep::inactive;
                    } else pixel_step = PixelStep::sampler;
                }
            }
            compute_next = upload_data ? Service::compute_list : list ? Service::compute_dispatch : Service::sh_upload;
            break;
        }
        case Service::sh_direct:
        case Service::pixel_direct:
            if (!run(sh_direct_binding, [&](const auto& args) {
                const bool ps = call.service == Service::pixel_direct;
                if (!frame_step && !writer_site(args.rsp, main.nested_surface.sp, ps, direct_writer_sp,
                    nested_sample == SampleStep::writer, outer_sample, outer_writer))
                    throw std::runtime_error("unexpected_update_writer");
                const bool wide_pixel = !frame_step && !interpolants.end && main.nested_context.sp && args.rsp <= UINT64_MAX - 0x40 &&
                             args.rsp + 0x40 == main.nested_context.sp;
                const bool selected_pixel = ps && !frame_step &&
                    (nested_sample == SampleStep::writer || interpolants.end ||
                     surface_pass == &main.next_state || surface_pass == &main.pixel_follow);
                const bool continuation = interpolants.end &&
                    interpolants.layout == InterpolantPage::Layout::continuation;
                if (continuation && (!interpolants.accepts_payload(args.r9) || args.r9 != main.inputs_writer.words))
                    throw std::runtime_error("invalid_pixel_reservation");
                const bool wide_writer = interpolants.end &&
                    (continuation || interpolants.layout == InterpolantPage::Layout::post_clear ||
                     interpolants.layout == InterpolantPage::Layout::after_static);
                direct_words = compute_writer ? StreamTopology::pixel_words :
                               continuation ? main.inputs_writer.words :
                               interpolants.end ? InterpolantPage::extent(interpolants.layout).payload_words :
                               nested_sample == SampleStep::writer && static_dispatch.packet ? 20 :
                               nested_sample == SampleStep::writer && nested_target == &main.after_inputs ? 30 :
                               selected_pixel ? (surface_pass == &main.pixel_follow ? 28 : 16) :
                               wide_pixel ? 20 : 12;
                direct_sp = args.rsp;
                if (!frame_step) {
                    if (!update_active || direct_packet || args.rdi != command_buffer ||
                        args.r8 || args.r9 != direct_words ||
                        (selected_pixel && (!pixel_owner(args.rsp) ||
                            stack_word(engine, args.rsp + 16) != direct_words ||
                            (!wide_writer && nested_sample != SampleStep::writer &&
                             !valid_pixel_writer(engine, args.rsp, call.length, direct_words)))) ||
                        (wide_pixel && (stack_word(engine, args.rsp + 16) != 20 || surface_pass ||
                            !main.nested_context.matches(args.rsp + 0x40, main.nested_surface, command_buffer,
                                [&](uint64_t a) { return stack_word(engine, a); }))) ||
                        args.rbp != args.rsp + 24 || stack_word(engine, args.rbp) != args.rsp + 0x68 ||
                        (ps ? (nested_sample != SampleStep::writer && !valid_pixel_frame(engine, args.rsp, call.length, 0,
                              continuation ? &main.inputs_writer : nullptr)) :
                              direct_writer_sp ? (sync_end != pixel_cursor.end ||
                                  stack_word(engine, args.rsp + 16) != 12) :
                              (wide_pixel || surface_pass || context.capacity == 512 ||
                               !valid_primitive_frame(engine, args.rsp, call.length, following_primitive, restored_primitive))) ||
                        !valid_command_buffer(engine, command_buffer, command_base, 0))
                        throw std::runtime_error("invalid_pixel_reservation");
                    direct_outer = stack_word(engine, args.rsp + (ps ? 176 : 160));
                }
                if (!agc.initialized() || args.rdi != call.output || args.rbp != args.rsp + 24 ||
                    args.rsi != (ps ? 12 : 0x8c) ||
                    stack_word(engine, args.rsp + 32) != call.source ||
                    (frame_step && stack_word(engine, args.rsp + (ps ? 176 : 144)) != call.length))
                    throw std::runtime_error("invalid_direct_register_caller");
                const bool track_restart = restart_end && (config.drawn ||
                    (ps && (surface_pass == &main.third_draw_passes.back() || surface_pass == &main.after_sample)));
                if (track_restart &&
                    !valid_command_buffer(engine, command_buffer, command_base, restart_end))
                    throw std::runtime_error("changed_restart_cursor");
                if (!frame_step && !ps) {
                    if (restored_primitive && !valid_command_buffer(engine, command_buffer, command_base,
                                                                    sync_end, false, input_sync.tail))
                        throw std::runtime_error("changed_restored_primitive_cursor");
                    direct_packet = agc_primitive_reserve(engine, args, sync_end);
                    if (direct_writer_sp) pixel_cursor.end = direct_packet + 56;
                    sync_end = 0;
                } else if (selected_pixel || (ps && !frame_step && pixel_cursor.end)) {
                    direct_packet = pixel_cursor.reserve(engine, args, command_base, direct_words);
                } else {
                    direct_packet = wide_pixel ? agc_pixel_reserve(engine, args) : agc_sh_direct(engine, args);
                }
                if (track_restart) restart_end = direct_packet + (direct_words + 2) * 4;
                direct_offset = uint32_t(args.rsi);
                return direct_packet;
            })) return event;
            if (compute_writer) {
                successor->phase = StreamTopology::Phase::pixel_payload;
                stream_successor = *successor;
            }
            break;
        case Service::payload:
            if (!run(payload_binding, [&](const auto& args) {
                if (!frame_step && (!update_active || !direct_outer || call.source != command_buffer ||
                    args.rsp < 32 || args.rsp - 32 != direct_sp ||
                    (direct_offset == 0x8c ?
                        (direct_writer_sp ? direct_sp != direct_writer_sp :
                        (surface_pass || !valid_primitive_frame(engine, direct_sp, call.length, following_primitive, restored_primitive) ||
                         stack_word(engine, direct_sp + 160) != direct_outer)) :
                        (nested_sample != SampleStep::writer && !valid_pixel_frame(engine, direct_sp, call.length, direct_outer,
                            interpolants.end && interpolants.layout == InterpolantPage::Layout::continuation
                                ? &main.inputs_writer : nullptr))) ||
                    !valid_command_buffer(engine, command_buffer, command_base, direct_packet + (direct_words + 2) * 4, true,
                                          restored_primitive ? input_sync.tail : 0)))
                    throw std::runtime_error("invalid_pixel_payload");
                if (!frame_step && direct_offset == 12 && pixel_cursor.end &&
                    !pixel_cursor.owns_payload(engine, command_buffer, command_base, direct_packet, direct_words))
                    throw std::runtime_error("changed_pixel_cursor");
                if (!direct_packet || args.rsi != direct_packet || args.rdi != call.output ||
                    args.rbp != args.rsp + 72 || stack_word(engine, args.rsp + 8) != direct_packet)
                    throw std::runtime_error("invalid_payload_caller");
                if (compute_writer) return agc_payload<StreamTopology::pixel_words>(engine, args, direct_offset);
                if (interpolants.end || direct_words == 16 || direct_words == 28 || direct_words == 30 || static_dispatch.packet) {
                    if (!pixel_owner(direct_sp)) throw std::runtime_error("changed_pixel_owner");
                    if (direct_words == 20) return agc_payload<20>(engine, args, direct_offset);
                    if (direct_words == 30) return agc_payload<30>(engine, args, direct_offset);
                    if (direct_words == 28) return agc_payload<28>(engine, args, direct_offset);
                    return agc_payload<16>(engine, args, direct_offset);
                }
                if (direct_words == 20)
                    return nested_pixel_payload(engine, args, direct_offset, direct_sp, main.nested_context,
                                                main.nested_surface, command_buffer,
                                                [&](uint64_t a) { return stack_word(engine, a); });
                return agc_payload(engine, args, direct_offset);
            })) return event;
            if (compute_writer) {
                if (!successor->payload_returned(pixel_cursor, direct_packet)) return event;
                stream_successor = *successor;
                restart_end = pixel_cursor.end;
            } else if (restore_writer) {
                if (direct_words != 12 || direct_offset != 12 || pixel_cursor.end != direct_packet + 56)
                    return event;
                restart_end = pixel_cursor.end;
                stream_step = StreamStep::config;
            }
            if (direct_words == 16 && surface_pass == &main.next_state) next_payload.ready = true;
            if (direct_words == 28 && surface_pass == &main.pixel_follow) follow_payload.ready = true;
            if (direct_offset == 0x8c) {
                if (frame_step) previous_primitive = direct_packet;
                else primitive_destination = direct_packet;
            }
            if (interpolants.end) {
                if (surface_pass == &main.after_stream) {
                    if (restart_end != pixel_cursor.end || !stream_payload.can_reserve()) return event;
                    stream_payload.ready = true;
                } else if (nested_target == &main.post_clear_surface) {
                    if (config.drawn || config.pending || nested_payload.end ||
                        !clear_config.completed(restart_end, direct_packet, pixel_cursor.end, direct_words))
                        return event;
                    restart_end = pixel_cursor.end;
                } else nested_payload.end = pixel_cursor.end;
                sample_copy.source = direct_packet;
                interpolants = {};
            }
            if (nested_sample == SampleStep::writer) {
                if (static_dispatch.packet) static_copy.destination = direct_packet;
                else if (nested_target == &main.after_inputs) input_copy.destination = direct_packet;
                else sample_copy.destination = direct_packet;
                nested_sample = SampleStep::copy;
            }
            direct_packet = 0;
            direct_offset = 0;
            direct_outer = 0;
            direct_sp = 0;
            direct_words = 0;
            break;
        case Service::prim:
        case Service::interpolant: {
            const bool prim = call.service == Service::prim;
            if ((!frame_step && !rebind_step && !prim_step) || !run(prim ? prim_binding : interpolant_binding, [&](const auto& args) {
                const auto shader = primitive_bind.select(engine.memory(), shaders, call.source);
                const bool pixel = !prim && call.length;
                const bool lines = line_list();
                const uint64_t topology = lines ? 2 : 4;
                if (prim_step && (call.output != command_buffer ||
                    (prim ? args.r8 != topology : (args.rcx != shader || args.r8 != args.rdx || args.r9 != topology)) ||
                    (lines && uint32_t(stack_word(engine, surface_pass->context.state + 16)) != topology) ||
                    stack_word(engine, command_buffer + 0x418) != (topology << 32)))
                    throw std::runtime_error("invalid_update_topology");
                if (!agc.initialized() || args.rbp != args.rsp + (pixel ? (prim_step ? 0x38 : 0x138) : (prim_step ? 0x168 : 0x148)))
                    throw std::runtime_error("invalid_primitive_shader");
                if (prim) {
                    if ((!prim_step && args.r8 != 4) || args.rcx != shader || args.rdi != args.rsp + (prim_step ? 0x120 : 0x108) || args.rsi != args.rsp + 8)
                        throw std::runtime_error("invalid_primitive_outputs");
                    const auto result = agc_prim(engine, args);
                    if (prim_step) prim_pair = stack_word(engine, args.rdi + 8);
                    return result;
                }
                if (args.rsi != shader || args.rdx != stack_word(engine, call.output + 0xa8))
                    throw std::runtime_error("invalid_interpolant_shader");
                if (pixel) {
                    if (args.rdx != pixel_bind.select(engine.memory(), shaders, call.length) ||
                        args.rsi != stack_word(engine, call.output + 0x118))
                        throw std::runtime_error("invalid_pixel_shader");
                    const auto status = agc_pixel(engine, args, prim_step ? PixelFrame::update : PixelFrame::bind);
                    if (rebind_step && !generated_pairs.pin(engine, args.rdi))
                        throw std::runtime_error("missing_generated_interpolants");
                    return status;
                }
                return agc_interpolant(engine, args);
            })) return event;
            break;
        }
        case Service::cx_indirect:
        case Service::cx_address:
        case Service::cx_copy:
        case Service::cx_add:
        case Service::sh_indirect:
        case Service::sh_address:
        case Service::sh_copy:
        case Service::sh_add:
        case Service::uc_indirect:
        case Service::uc_address:
        case Service::uc_copy:
        case Service::uc_add: {
            if (!agc.initialized() || stack_word(engine, call.rsp + 64) != call.length)
                throw std::runtime_error("invalid_register_caller");
            UcOwner uc_owner{};
            const bool context_pair = !frame_step && !rebind_step && !prim_step && call.output == 1 &&
                                      (call.service == Service::cx_copy || call.service == Service::cx_add);
            const bool restart_config = !frame_step && call.service == Service::uc_indirect;
            const bool restart = (!frame_step && call.service == Service::cx_indirect) ||
                                 restart_shader || restart_config;
            if (post_sampler_uc_step && post_sampler_uc_origin && main.post_sampler_uc &&
                main.post_pixel_surface_sync &&
                (call.service == Service::uc_copy || call.service == Service::uc_add)) {
                const bool copy = call.service == Service::uc_copy;
                const auto& sites = *main.post_sampler_uc;
                const auto& expected = post_sampler_uc.pending() ? sites.add : sites.copy;
                const auto expected_wrapper_return = post_sampler_uc.pending()
                    ? sites.add_wrapper_return : sites.copy_wrapper_return;
                if (call.trap_pc != expected.trap_pc || call.return_pc != expected.return_pc ||
                    !call.callers || !startup.targets.contains(call.trap_pc) ||
                    !startup.targets.at(call.trap_pc)->selected ||
                    startup.targets.at(call.trap_pc)->selected->address != expected.trap_pc ||
                    event.thread != main_thread || event.exit.state.fs != active_fs ||
                    !post_sampler_uc_origin->matches(sites.profile, event.exit.state,
                        expected_wrapper_return, main.post_pixel_surface_sync->update_return,
                        [&](uint64_t address) { return stack_word(engine, address); }))
                    throw std::runtime_error("invalid_post_sampler_uc_owned_call");
                const auto invoke = [&](const auto& args) {
                    const CommandAllocation allocation{command_buffer, command_base, queue_generation,
                                                       pixel_cursor.end, pixel_cursor.table};
                    if (copy) {
                        const auto result = post_sampler_uc.copy(engine, args, post_sampler_uc_origin->origin,
                            allocation, config, published_draws.config, cancel);
                        return result;
                    }
                    const auto result = post_sampler_uc.add(engine, args, post_sampler_uc_origin->origin, allocation,
                        config, published_draws.config, cancel);
                    post_sampler_primitive = PostSamplerPrimitive::rebase(
                        main.target_topology, *post_sampler_uc_origin, main.post_sampler_uc->profile, args.rsp,
                        allocation.generation, main.post_pixel_surface_sync->update_return);
                    post_sampler_uc_origin.reset();
                    return result;
                };
                if (!run(copy ? services::memcpy_binding : uc_add_binding, invoke)) return event;
                break;
            }
            const auto post_draw_owner = [&](uint64_t sp) {
                const auto* profile = next_pass ? &next_pass->context : active_context();
                return profile && profile->matches(sp, main.context_return, main.nested_surface.storage,
                    command_buffer, [&](uint64_t a) { return stack_word(engine, a); });
            };
            SurfaceUpload* publication = nullptr;
            const bool relocate = !frame_step && call.service == Service::cx_address;
            const bool split = !frame_step && (call.service == Service::cx_indirect || relocate) &&
                               surface_pass == &main.third_draw_passes.back();
            const auto split_kind = mapped_split ? mapping_split() :
                                    split ? ListSplit::surface : ListSplit::none;
            if (mapped_split) {
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                const auto sp = call.rsp;
                if (!update_active || surface_pass || next_pass || !call.callers || call.output != command_buffer ||
                    !call.callers->matches(event.exit.state, word) || sp > UINT64_MAX - 0x1d7 ||
                    word(sp + 0x178) != sp + 0x1c8 || word(sp + 0x1d0) != main.context_return ||
                    word(sp + 0x1a8) != word(rebind.pixel_source(rebind_calls)) ||
                    !nested_profile().matches(sp + 0x110, *nested_target, command_buffer, word) ||
                    !valid_command_buffer(engine, command_buffer, command_base, restart_end, false,
                        mapping_page() + (relocate ? 0 : 4096)))
                    throw std::runtime_error("invalid_interpolant_split");
                pixel_bind.select(engine.memory(), shaders, rebind.pixel_source(rebind_calls));
            } else if (viewport_restart && restart) {
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                if (!context.drawn || !shader_list.drawn || !config.drawn || surface_pass || next_pass ||
                    !call.callers || !call.callers->matches(event.exit.state, word) || call.output != command_buffer ||
                    !outer_viewport.closes(engine, context.table, context.count, event.exit.state.rsi, tile) ||
                    !outer_viewport.frame(call.rsp, main.topology_bias, command_buffer,
                                          main.nested_surface.storage, word, tile == gpu::outer_stream_limit) ||
                    !outer_viewport.next_tile(call.rsp, word, tile) ||
                    !valid_viewport_source(engine, main.viewport_template, call.rsp + 72) ||
                    !valid_command_buffer(engine, command_buffer, command_base,
                                          pixel_cursor.end, false, pixel_cursor.table))
                    throw std::runtime_error("invalid_viewport_restart");
            } else if (restarting && restart) {
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                if (!update_active || next_pass || surface_pass || call.service != Service::cx_indirect ||
                    !call.callers || call.output != command_buffer || !call.callers->matches(event.exit.state, word) ||
                    call.rsp != restarting->sp || !context.drawn ||
                    !valid_command_buffer(engine, command_buffer, command_base, restart_end, false, pixel_cursor.table) ||
                    !valid_surface_frame(call.rsp, command_buffer, 0, *restarting, word) ||
                    !valid_viewport_source<16>(engine, main.surface_template, call.rsp + 72))
                    throw std::runtime_error("invalid_direct_restart");
            } else if (split) {
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                if (!update_active || next_pass || !call.callers || call.output != command_buffer ||
                    !call.callers->matches(event.exit.state, word) ||
                    !valid_command_buffer(engine, command_buffer, command_base, restart_end) ||
                    !valid_surface_frame(call.rsp, command_buffer, surface_pass->surface_return,
                                         main.nested_surface, word, main.nested_surface.storage,
                                         surface_pass->target, surface_pass->slot) ||
                    !valid_viewport_source<16>(engine, main.surface_template, call.rsp + 72))
                    throw std::runtime_error("invalid_surface_split_caller");
            } else if (restart_config && direct_tail.tile && stream_cursor) {
                auto word = [&](uint64_t address) { return stack_word(engine, address); };
                const auto dst = event.exit.state.rsi;
                if (!config.drawn || context.drawn || !shader_list.drawn || config.pending ||
                    !call.callers || !call.callers->matches(event.exit.state, word) ||
                    call.output != command_buffer || !installed_stream || !streamed_vertices ||
                    dst < 8 || word(dst - 8) != (((uint64_t(gpu::outer_first(tile - 1))) << 32) | 0x24a) ||
                    restart_end != stream_cursor ||
                    !valid_outer_config(engine, call.rsp, main.vertex_config_template, dst, false, *installed_stream,
                                        command_buffer, command_base, stream_cursor, main.topology_bias,
                                        main.nested_surface.storage, *streamed_vertices, direct_tail))
                    throw std::runtime_error("invalid_stream_config_restart");
            } else if (restart_config && nested_target != &main.nested_surface) {
                if (!nested_payload.consume(restart_end, pixel_cursor.end))
                    throw std::runtime_error("missing_nested_payload");
                auto word = [&](uint64_t a) { return stack_word(engine, a); };
                if (nested_target == &main.after_inputs) {
                    if (pixel_cursor.table != static_sync.tail ||
                        !input_pixels.pin(engine, command_buffer, command_base, sample_copy.source,
                                          restart_end, pixel_cursor.table))
                        throw std::runtime_error("invalid_input_pixel_allocation");
                    pixel_cursor.table = input_pixels.block.source;
                }
                if (!update_active || surface_pass || next_pass || !config.drawn ||
                    !call.callers || !call.callers->matches(event.exit.state, word) || call.output != command_buffer ||
                    !nested_profile().config_owner(call.rsp, *nested_target, main.context_return, command_buffer, word) ||
                    !valid_command_buffer(engine, command_buffer, command_base, restart_end, false, pixel_cursor.table) ||
                    !valid_uc_pair(engine, main.uc_template, nested_profile().state + 16, call.rsp + 0x170,
                                   event.exit.state.rsi, false))
                    throw std::runtime_error("invalid_nested_uc_restart");
            } else if (restart_shader && surface_pass == &main.input_restore) {
                if (!update_active || !call.callers || call.output != command_buffer ||
                    !call.callers->matches(event.exit.state, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    call.rsp > UINT64_MAX - 0x110 || !post_draw_owner(call.rsp + 0x110) || !input_sync.accepts_shader_restart(
                        pixel_cursor.end, restart_end, context, shader_list, config))
                    throw std::runtime_error("invalid_input_shader_restart");
                pixel_bind.select(engine.memory(), shaders, rebind.pixel_source(rebind_calls));
            } else if (restart_shader && nested_target != &main.nested_surface) {
                if (!update_active || surface_pass || next_pass || !shader_list.drawn ||
                    call.rsp > UINT64_MAX - 0x110 ||
                    !nested_profile().matches(call.rsp + 0x110, *nested_target, command_buffer,
                        [&](uint64_t a) { return stack_word(engine, a); }) ||
                    stack_word(engine, call.rsp + 0x1d0) != main.context_return ||
                    !valid_command_buffer(engine, command_buffer, command_base, restart_end, false,
                                          pixel_cursor.table))
                    throw std::runtime_error("invalid_nested_shader_restart");
                pixel_bind.select(engine.memory(), shaders, rebind.pixel_source(rebind_calls));
            } else if (restart) {
                if (restart_config && surface_pass == &main.after_stream) {
                    if (!stream_payload.can_sample() || !config.drawn || config.pending ||
                        pixel_cursor.table != restored_sync.tail || pixel_cursor.end != restart_end ||
                        !vertex_capture.pin_stream_pixels(engine, command_buffer, sample_copy.source,
                                                          restart_end, restored_sync.tail))
                        throw std::runtime_error("invalid_stream_pixel_allocation");
                    pixel_cursor.table -= input_pixels.block.bytes.size();
                }
                const auto depth = restart_shader ? 0x110u : restart_config ? 0x140u : 0u;
                if (!update_active || !call.callers || call.output != command_buffer ||
                    !call.callers->matches(event.exit.state, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    (depth ? !active_context() : (!next_pass || surface_pass)) ||
                    !post_draw_owner(call.rsp + depth) || !valid_command_buffer(engine, command_buffer, command_base, 0))
                    throw std::runtime_error("invalid_context_restart");
            } else if (!frame_step && !rebind_step) {
                const bool config_pair = call.service == Service::uc_copy || call.service == Service::uc_add;
                const auto& list = config_pair ? config : context;
                const bool add = call.service == Service::cx_add || call.service == Service::uc_add;
                const bool selected = update_active && (config_pair || add || call.service == Service::cx_copy);
                try {
                    require_context_caller(selected, call, list, add, event.exit.state, main, published_draws,
                                           [&](uint64_t a) { return stack_word(engine, a); }, previous_stream);
                } catch (const std::runtime_error& error) {
                    rejected_uc_copy = rejected_uc_copy_contract(previous_stream, call.service, error.what(),
                        engine, event.exit.state, config, published_draws.config, main.uc_template, command_buffer,
                        active_context(), main.nested_surface.storage);
                    if (rejected_uc_copy) {
                        auto word = [&](uint64_t a) { return stack_word(engine, a); };
                        rejected_restore = compare_restore(engine, main, surface_pass, next_pass, pending_context,
                            command_buffer, command_base, restart_end, pixel_cursor, word);
                        compare_uc_operation(rejected_restore, engine, main, call, event.exit.state,
                                             command_buffer, word, &published_draws, pixel_cursor.end);
                    }
                    throw;
                }
                const auto dst = list.table + list.count * 8;
                const auto sp = call.rsp;
                if (prim_step) {
                    if (call.output != 1 || !prim_pair || stack_word(engine, call.source) != prim_pair ||
                        (add && stack_word(engine, dst) != prim_pair))
                        throw std::runtime_error("invalid_primitive_pair");
                } else if (topology_step) {
                    if (!successor->matches(engine, main, call, nested_target, command_buffer, command_base,
                                            pixel_cursor, context, shader_list, config, published_draws,
                                            [&](uint64_t a) { return stack_word(engine, a); }))
                        throw std::runtime_error("invalid_topology_pair");
                    if (successor->pixel) pixel_bind.select(engine.memory(), shaders, main.stream_rebind.front().source);
                    uc_owner.operation = UcOperation::topology;
                } else if (const auto* group = topology_group(sp); config_pair && group) {
                    if (call.output != 1 || !topology_owner(sp, group) ||
                        !valid_uc_pair(engine, main.uc_template, command_buffer + 0x41c, call.source, dst, add))
                        throw std::runtime_error("invalid_topology_pair");
                    uc_owner.operation = group == &main.nested_topology ? UcOperation::nested_topology :
                        group == &main.target_topology ? UcOperation::target_topology :
                        group == &main.direct_topology ? UcOperation::direct_topology : UcOperation::topology;
                } else if (config_pair && direct_tail.outer && stream_cursor) {
                    if (surface_pass || !installed_stream || !streamed_vertices ||
                        call.output != 1 || call.source != sp + 0x50 ||
                        !valid_outer_config(engine, sp, main.vertex_config_template, dst, add, *installed_stream,
                                            command_buffer, command_base, stream_cursor, main.topology_bias,
                                            main.nested_surface.storage, *streamed_vertices, direct_tail))
                        throw std::runtime_error("invalid_outer_config");
                    uc_owner.operation = UcOperation::outer_vertices;
                } else if (config_pair && main.vertex_copy && !direct_config_ready(
                               sp, main.vertex_copy->rsp, direct_tail.writer, stream_cursor)) {
                    throw std::runtime_error("missing_direct_upload");
                } else if (config_pair && post_sampler_tail && post_sampler_tail->pending &&
                           post_sampler_tail->permits_config(call.service) && direct_tail.writer && stream_cursor &&
                           post_sampler_tail->alternative != PostSamplerTail::Alternative::none &&
                           post_sampler_tail->descriptor_effect) {
                    if (surface_pass || !main.vertex_copy || call.output != 1 || call.source != sp + 0x50 ||
                        !restored_sync.retained(engine, command_base) ||
                        !valid_command_buffer(engine, command_buffer, command_base, stream_cursor, true,
                                              post_sampler_tail->destination) || !call.callers ||
                        !call.callers->matches(event.exit.state, [&](uint64_t a) { return stack_word(engine, a); }) ||
                        stack_word(engine, sp + 0x70) != main.topology_bias + 0x1c887 ||
                        !post_sampler_tail->vertex_config_matches(
                            engine, main.vertex_config_template, call, dst, add,
                            [&](uint64_t address, VertexDescriptors& value) {
                                return engine.memory().read(address, value) == cpu::CopyResult::ok;
                            },
                            [&](uint64_t address) { return stack_word(engine, address); }))
                        throw std::runtime_error("invalid_owned_tail_config");
                    uc_owner.operation = UcOperation::direct_vertices;
                } else if (config_pair && direct_tail.writer && stream_cursor) {
                    if (surface_pass || !main.vertex_copy || !staged_vertices || call.output != 1 ||
                        call.source != sp + 0x50 || !direct_tail.config(engine, sp, command_buffer, command_base,
                            stream_cursor, main.topology_bias, main.nested_surface.storage, *main.vertex_copy,
                            *staged_vertices, main.vertex_config_template, dst, add))
                        throw std::runtime_error("invalid_direct_config");
                    uc_owner.operation = UcOperation::direct_vertices;
                } else if (config_pair && main.stream_views && sp + 64 == main.stream_views->rsp) {
                    if (!streamed_vertices || !installed_stream || surface_pass || call.output != 1 || call.source != sp + 0x50 ||
                        !valid_stream_config(engine, sp, main.vertex_config_template, dst, add, *installed_stream,
                                             command_buffer, command_base, stream_cursor, main.topology_bias,
                                             main.nested_surface.storage, *streamed_vertices, false, following_primitive,
                                             restored_primitive ? input_sync.tail : 0))
                        throw std::runtime_error("invalid_stream_configuration");
                    uc_owner.operation = UcOperation::stream_vertices;
                } else if (config_pair && main.vertex_copy && sp + 64 == main.vertex_copy->rsp) {
                    if (!staged_vertices || surface_pass || call.output != 1 || call.source != sp + 0x50 ||
                        !valid_vertex_config(engine, sp, main.vertex_config_template, dst, add, *main.vertex_copy,
                                             main.nested_surface, command_buffer, command_base, *staged_vertices))
                        throw std::runtime_error("invalid_vertex_configuration");
                    uc_owner.operation = UcOperation::vertices;
                } else if (config_pair) {
                    if (nested_target == &main.post_clear_surface && !main.nested_prim.empty() &&
                        sp == main.nested_prim.front().rsp) {
                        if (clear_config.end != restart_end || restart_end != pixel_cursor.end ||
                            !nested_profile().clear_config_owner(sp, *nested_target, main.context_return,
                                command_buffer, [&](uint64_t a) { return stack_word(engine, a); }) ||
                            !valid_command_buffer(engine, command_buffer, command_base, restart_end, false,
                                                  pixel_cursor.table) ||
                            !clear_config.verify(engine, dst, add))
                            throw std::runtime_error("changed_post_clear_config");
                    } else if (nested_target != &main.nested_surface && !main.nested_prim.empty() &&
                               sp == main.nested_prim.front().rsp &&
                               (!nested_profile().config_owner(sp, *nested_target, main.context_return, command_buffer,
                                   [&](uint64_t a) { return stack_word(engine, a); }) ||
                                !valid_command_buffer(engine, command_buffer, command_base, restart_end, false,
                                                      pixel_cursor.table)))
                        throw std::runtime_error("changed_nested_uc_restart");
                    if (!main.nested_prim.empty() && sp == main.nested_prim.front().rsp &&
                        (surface_pass || sp > UINT64_MAX - 0x140 ||
                         !nested_profile().matches(sp + 0x140, *nested_target, command_buffer,
                            [&](uint64_t a) { return stack_word(engine, a); })))
                        throw std::runtime_error("invalid_nested_config");
                    if (active_context() && !cycle_config && !post_draw_owner(sp + 0x140))
                        throw std::runtime_error("invalid_post_draw_config");
                    const auto state = stack_word(engine, sp + 0x1e0);
                    if (call.output != 1 || stack_word(engine, sp + 0x1a8) != sp + 0x1f8 ||
                        stack_word(engine, sp + 0x200) != main.context_return ||
                        !state || state > UINT64_MAX - 19 ||
                        !valid_uc_pair(engine, main.uc_template, state + 16, call.source, dst, add,
                                       line_list()))
                        throw std::runtime_error("invalid_config_pair");
                    uc_owner.operation = !main.nested_prim.empty() && sp == main.nested_prim.front().rsp
                        ? UcOperation::nested_state : UcOperation::state;
                } else if (call.output == 1) {
                    const auto pair = std::ranges::find(main.context_pairs, call.length, &MainCall::ContextPair::wrapper);
                    if (pair == main.context_pairs.end() || stack_word(engine, sp + 0x68) != sp + 0xb8 ||
                        stack_word(engine, sp + 0xc0) != main.context_return)
                        throw std::runtime_error("invalid_pair_caller");
                    const auto state = stack_word(engine, sp + 0xa0);
                    StreamCxParent stream_parent{};
                    if (pending_context) {
                        if (!pending_context->context.matches(sp, main.context_return, main.nested_surface.storage,
                                command_buffer, [&](uint64_t a) { return stack_word(engine, a); }))
                            throw std::runtime_error("invalid_context_transition");
                    } else if (stream_pair_step) {
                        stream_parent = require_stream_context(main, init, sp, command_buffer, state,
                            [&](uint64_t a) { return stack_word(engine, a); },
                            [&](uint64_t a, auto& bytes) { engine.read(a, bytes); }, successor->prior_compute_data());
                    } else if (active_context()) {
                        if (surface_pass->state_return != active_context()->resume || !post_draw_owner(sp))
                            throw std::runtime_error("invalid_post_draw_state");
                    } else if (main.nested_context.sp && sp == main.nested_context.sp) {
                        const auto& profile = nested_profile();
                        if (surface_pass || !profile.matches(sp, *nested_target, command_buffer,
                                [&](uint64_t a) { return stack_word(engine, a); }))
                            throw std::runtime_error("invalid_nested_context");
                    } else {
                        const auto parent = stack_word(engine, sp + 0xf0);
                        const auto pass = std::ranges::find(main.surface_passes, parent, &MainCall::SurfacePass::state_return);
                        if (pass == main.surface_passes.end() ||
                            (pass != main.surface_passes.begin() && stack_word(engine, sp + 0x168)) ||
                            ((!add && pair == main.context_pairs.begin()) ? surface_pass != nullptr : surface_pass != &*pass))
                            throw std::runtime_error("invalid_surface_pass");
                        if (stack_word(engine, sp + 0xb8) != sp + 0xe8 ||
                            stack_word(engine, sp + 0xe8) != sp + 0x158 || stack_word(engine, sp + 0x158) != sp + 0x1d8 ||
                            uint32_t(stack_word(engine, sp + 0xd4)) != 0x26)
                            throw std::runtime_error("invalid_pair_caller");
                        const auto owner = stack_word(engine, sp + 0xd8);
                        if (!state || state > UINT64_MAX - 15 || !owner || owner > UINT64_MAX - 0xe17 ||
                            owner != stack_word(engine, sp + 0x138) || state != stack_word(engine, owner + 0xe10))
                            throw std::runtime_error("invalid_pair_state");
                        surface_pass = &*pass;
                    }
                    const auto data = stack_word(engine, state + 8);
                    if (stream_pair_step)
                        successor->require_input({main.nested_surface.storage, stream_parent.resume, data,
                                                  stream_parent.compute_state}, add);
                    if (!data || data > UINT64_MAX - 8 ||
                        !valid_context_pair(engine, pair->id, data + (pair->byte ? 8 : 4), pair->byte, call.source, dst, add))
                        throw std::runtime_error("invalid_context_pair");
                } else if (stream_surface_site) {
                    // The checked stream frame owns the typed append below.
                } else if (call.output == 16) {
                    if (surface_pass == &main.sampler_pass &&
                        !dispatched_surface.matches(engine, command_buffer, command_base,
                                                    context.table, context.count, false, surface_cursor))
                        throw std::runtime_error("changed_compute_surface");
                    // The guest runs after relocation and again between
                    // copy and add. Both cursors must still own this page.
                    if (surface_pass == &main.third_draw_passes.back() &&
                        (context.count || context.capacity != 512 ||
                         context.packet + sizeof(indirect::Packet) != restart_end ||
                         !valid_command_buffer(engine, command_buffer, command_base, restart_end,
                                               false, context.table)))
                        throw std::runtime_error("changed_surface_allocation");
                    if (restarting && (surface_pass || sp != restarting->sp || context.count ||
                        context.packet + sizeof(indirect::Packet) != restart_end ||
                        !valid_command_buffer(engine, command_buffer, command_base, restart_end,
                                              false, pixel_cursor.table)))
                        throw std::runtime_error("invalid_direct_target");
                    if (!valid_surface_frame(sp, command_buffer, surface_pass ? surface_pass->surface_return : 0,
                                             restarting ? *restarting :
                                             installing_clear_target ? main.post_clear_surface : main.nested_surface,
                                             [&](uint64_t a) { return stack_word(engine, a); },
                                             active_context() ? main.nested_surface.storage : 0,
                                             surface_pass ? surface_pass->target : 0,
                                             surface_pass ? surface_pass->slot : 0) ||
                        !valid_viewport<16>(engine, main.surface_template, call.source, dst, add))
                        throw std::runtime_error("invalid_surface_registers");
                    if (post_loop) {
                        if (!post_loop->matches(engine, command_buffer, command_base,
                                                       context.table, context.count, false, surface_cursor))
                            throw std::runtime_error("changed_restored_surface");
                        if (add) publication = post_loop;
                    }
                    if (surface_pass == &main.after_six) {
                        if (!outer_surface.matches(engine, command_buffer, command_base,
                                                   context.table, context.count, false, surface_cursor))
                            throw std::runtime_error("changed_outer_surface");
                        if (add) publication = &outer_surface;
                    }
                    if (surface_pass == &main.next_state &&
                        !pixel_surface.matches(engine, command_buffer, command_base,
                                               context.table, context.count, false, surface_cursor))
                        throw std::runtime_error("changed_pixel_surface");
                    if (call.service == Service::cx_add) {
                        if (surface_pass == &main.sampler_pass) publication = &dispatched_surface.upload;
                        if (surface_pass == &main.next_state) publication = &pixel_surface;
                    }
                } else if (call.output != 10 || stack_word(engine, sp + 184) != sp + 312 ||
                           stack_word(engine, sp + 320) != call.parent_return ||
                           !valid_viewport(engine, main.viewport_template, call.source, dst, add) ||
                           (stream_step == StreamStep::viewport && !stream_viewport.check(engine, call.source, dst, add)) ||
                           (viewport_pending && !outer_viewport.check(engine, call.source, dst, add)))
                    throw std::runtime_error("invalid_viewport_caller");
            }
            const bool cx = call.service <= Service::cx_add, uc = call.service >= Service::uc_indirect;
            if (uc && !frame_step && (call.service == Service::uc_copy || call.service == Service::uc_add)) {
                if (uc_owner.operation == UcOperation::none) throw std::runtime_error("invalid_uc_pair_copy");
                uc_owner.context = surface_pass ? &surface_pass->context : nullptr;
                uc_owner.target = nested_target;
                uc_owner.command_buffer = command_buffer;
            }
            const bool stream_pair = (restore_config || topology_step) && !frame_step;
            auto& active_list = cx ? context : uc ? config : shader_list;
            auto& saved_list = cx ? published_context : uc ? published_draws.config : published_draws.shader;
            auto& [packet, table, count, pending, capacity, drawn] = active_list;
            const auto header = cx ? indirect::cx : uc ? indirect::uc : indirect::sh;
            const auto dcb = call.output;
            if (call.service == Service::cx_indirect || call.service == Service::sh_indirect ||
                call.service == Service::uc_indirect) {
                if (!run(cx ? cx_indirect_binding : uc ? uc_indirect_binding : sh_indirect_binding, [&](const auto& args) {
                    if (restart && args.rdi == dcb) {
                        const bool outer = next_pass == &main.after_stream || surface_pass == &main.after_stream ||
                                           next_pass == &main.input_restore || surface_pass == &main.input_restore ||
                                           next_pass == &main.after_six || surface_pass == &main.after_six ||
                                           post_loop;
                        if (outer && (pixel_cursor.end != restart_end ||
                            !valid_command_buffer(engine, dcb, command_base, restart_end, false, pixel_cursor.table)))
                            throw std::runtime_error("changed_outer_cursor");
                        const auto start = (cx ? context : uc ? config : shader_list).restart(
                            engine, args, header, restart_end, split_kind);
                        restart_end = start + sizeof(indirect::Packet);
                        if (outer) pixel_cursor.end = restart_end;
                        return start;
                    }
                    if (restart || args.rdi != dcb || args.rsi != 8 || args.rdx)
                        throw std::runtime_error("invalid_register_placeholder");
                    table = count = pending = 0;
                    capacity = 512;
                    drawn = false;
                    packet = (cx ? agc_cx_indirect : uc ? agc_uc_indirect : agc_sh_indirect)(engine, args);
                    if (uc) uc_pair = {};
                    return packet;
                })) return event;
            } else if (call.service == Service::cx_address || call.service == Service::sh_address ||
                       call.service == Service::uc_address) {
                if (!run(cx ? cx_address_binding : uc ? uc_address_binding : sh_address_binding, [&](const auto& args) {
                    if (relocate) {
                        if (split_kind == ListSplit::none) throw std::runtime_error("unexpected_surface_relocation");
                        return context.relocate_surface(engine, args, stack_word(engine, dcb + 8),
                                                        stack_word(engine, dcb + 24), restart_end, split_kind);
                    }
                    table = stack_word(engine, dcb + 24);
                    const auto end = stack_word(engine, dcb + 8);
                    if (args.rdi != packet || args.rsi != table || table < packet + 20 ||
                        table > end || end - table != (cx ? 4096 : uc ? 12288 : 8192) || !engine.gpu_readable(table, 4096))
                        throw std::runtime_error("invalid_register_table");
                    return (cx ? agc_cx_address : uc ? agc_uc_address : agc_sh_address)(engine, args);
                })) return event;
            } else if (call.service == Service::cx_copy || call.service == Service::sh_copy ||
                       call.service == Service::uc_copy) {
                if (!run(services::memcpy_binding, [&](const auto& args) {
                    if (stream_surface_site)
                        return stream_surface.apply(engine, {command_buffer, command_base, queue_generation,
                                                             pixel_cursor.end, pixel_cursor.table},
                                                    call, args, main.surface_template, active_list, saved_list);
                    if (stream_pair)
                        return uc_pair.copy_stream(engine, args, call.source, uc_owner, active_list, saved_list, cancel);
                    indirect::verify_copy(engine, packet, header, table, count, pending);
                    uint64_t source{}, pairs{};
                    if (call.output) {
                        pairs = call.output;
                        source = call.source;
                    } else {
                        // The first bind initializes both lists. The pixel shader appends to each.
                        auto& bind = (rebind_step || count) ? pixel_bind : primitive_bind;
                        const auto shader = bind.select(engine.memory(), shaders, call.source, cx);
                        pairs = (stack_word(engine, shader + 0x58) >> (cx ? 24 : 32)) & 255;
                        source = stack_word(engine, shader + (cx ? 0x18 : 0x20));
                    }
                    const auto result = copy_register_list(engine, args, source, pairs, active_list, saved_list, [&] {
                        if (rebind_step && cx && pairs == 32 && !generated_pairs.matches(engine, source))
                            throw std::runtime_error("changed_interpolant_source");
                    });
                    if (context_pair) cx_pair.copied(args.rsp, call.length, source, stack_word(engine, source));
                    if (uc && !frame_step) uc_pair.copied(args.rsp, source, stack_word(engine, source), uc_owner, active_list);
                    return result;
                })) return event;
                if (post_pixel_color) {
                    successor->phase = StreamTopology::Phase::color_add;
                    stream_successor = *successor;
                }
                if (topology_step) {
                    successor->phase = StreamTopology::Phase::add;
                    stream_successor = *successor;
                }
            } else if (!run(cx ? cx_add_binding : uc ? uc_add_binding : sh_add_binding, [&](const auto& args) {
                if (stream_surface_site)
                    return stream_surface.apply(engine, {command_buffer, command_base, queue_generation,
                                                         pixel_cursor.end, pixel_cursor.table},
                                                call, args, main.surface_template, active_list, saved_list);
                indirect::verify_list(engine, packet, header, table, count);
                if (args.rdi != packet || args.rsi != pending)
                    throw std::runtime_error("invalid_register_count");
                if (rebind_step && cx && pending == 32 &&
                    !generated_pairs.matches(engine, generated_pairs.source, table + 8 * count))
                    throw std::runtime_error("changed_interpolant_copy");
                const auto status = context_pair
                    ? cx_pair.add(engine, args, call.length, call.source, stack_word(engine, call.source))
                    : uc && !frame_step
                    ? uc_pair.add(engine, args, call.source, stack_word(engine, call.source), uc_owner, active_list,
                                  stream_pair ? &saved_list : nullptr, cancel)
                    : (cx ? agc_cx_add : uc ? agc_uc_add : agc_sh_add)(engine, args);
                if (stream_pair) return status;
                count += pending;
                if (restarted_target.published && context_pair) {
                    if (restarting != &main.after_static) {
                        restarted_target = {};
                        restarting = nullptr;
                    }
                } else if (restarting && call.service == Service::cx_add) {
                    restarted_target = {restart_end, context.table, 0};
                    restarted_target.descriptor_tail = pixel_cursor.table;
                    publication = &restarted_target;
                }
                if (publication && !publication->commit(engine, table, count))
                    throw std::runtime_error("invalid_surface_commit");
                pending = 0;
                if (saved_list.list.packet == packet && !saved_list.extend(engine, active_list))
                    throw std::runtime_error("changed_published_registers");
                return status;
            })) return event;
            if (post_sampler_tail && post_sampler_tail->pending &&
                post_sampler_tail->phase == 2 && uc_owner.operation == UcOperation::direct_vertices &&
                call.service == Service::uc_copy)
                post_sampler_tail->config_copied();
            if (post_pixel_color && stream_surface_site && call.service == Service::cx_add && main.post_pixel_surface_sync) {
                if (!post_pixel_sync) post_pixel_sync.emplace();
                post_pixel_sync->published({command_buffer, command_base, queue_generation, pixel_cursor.end, pixel_cursor.table},
                                           published_context.list, call.callers->parent);
            }
            if (topology_step && call.service == Service::uc_add) {
                successor->phase = StreamTopology::Phase::primitive;
                stream_successor = *successor;
            }
            if (post_sampler_tail && post_sampler_tail->pending &&
                post_sampler_tail->phase == 2 && uc_owner.operation == UcOperation::direct_vertices &&
                call.service == Service::uc_add)
                post_sampler_tail->config_added();
            break;
        }
        case Service::reset_queue:
            if (!frame_step || !run(reset_queue_binding, [&](const auto& args) {
                std::array<uint8_t, 4> state{};
                if (!agc.initialized() || args.rdi != call.output || args.rsi != 0x3ff ||
                    args.rax != call.source || engine.memory().read(call.source, state) != cpu::CopyResult::ok ||
                    args.rdx != std::bit_cast<uint32_t>(state))
                    throw std::runtime_error("invalid_reset_queue");
                return agc_reset_queue(engine, args);
            })) return event;
            vertex_capture = {};
            published_draws = {};
            uc_pair = {};
            stream_history = {};
            command_buffer = call.output;
            command_base = event.exit.state.rax;
            ++queue_generation;
            dynamic_agc_state.reset();
            if (draw_timeline) draw_timeline->reset();
            dynamic_agc_active = false;
            dynamic_scratch.reset();
            stream_surface = {};
            post_sampler_uc.reset();
            post_sampler_uc_origin.reset();
            post_sampler_primitive.reset();
            post_sampler_writer.reset();
            post_sampler_tail.reset();
            post_surface_sampler_done.reset();
            break;
        case Service::set_flip:
            if (!frame_step || !run(set_flip_binding, [&](const auto& args) {
                if (!agc.initialized() || args.rdi != call.output || !video_out.lookup(args.rsi) ||
                    args.rsi > UINT32_MAX || args.rdx > UINT32_MAX || args.rcx != 1 || args.r8)
                    throw std::runtime_error("invalid_set_flip");
                return agc_set_flip(engine, args);
            })) return event;
            break;
        case Service::dialog_update:
            if (!frame_step || !run(services::save_dialog_update_binding, [&](const auto&) {
                return dialogs.update_save_dialog();
            })) return event;
            break;
        case Service::hide_splash:
            if (!launch_step || !run(services::hide_splash_binding, invoke_registered)) return event;
            break;
        case Service::system_status:
            if (!run(services::system_status_binding, [&](const auto& args) {
                if (args.rdi != call.output) throw std::runtime_error("invalid_platform_call");
                return invoke_registered(args);
            })) return event;
            break;
        case Service::counter_read:
            if (!run(services::counter_binding, invoke_registered)) return event;
            break;
        case Service::counter_frequency:
            if (!run(services::counter_frequency_binding, invoke_registered)) return event;
            break;
        case Service::register_owner:
            if (!update_active || !run(services::register_owner_binding, [&](const auto& args) {
                if (!agc.initialized() || main.embedded_shaders.empty() || embedded != main.embedded_shaders.end() ||
                    args.rdi != call.output || args.rsi != call.source || !call.callers ||
                    !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }))
                    throw std::runtime_error("invalid_register_owner_call");
                return services::register_owner(engine.memory(), args.rdi);
            })) return event;
            break;
        case Service::embedded_shader:
            if (!run(services::shader_binding, [&](const auto& args) {
                std::array<uint8_t, 1> guard{};
                if (!agc.initialized() || args.rdi != call.output || args.rsi != call.source ||
                    args.rdx != call.length || args.rax != 0x8a6c0002 || !call.callers ||
                    !call.callers->matches(args, [&](uint64_t a) { return stack_word(engine, a); }) ||
                    stack_word(engine, call.rsp + 0x120) != call.parent_return ||
                    engine.memory().read(main.embedded_shaders.front().output - 3, guard) != cpu::CopyResult::ok ||
                    guard[0] != 1)
                    throw std::runtime_error("invalid_embedded_shader_call");
                return shaders.create_embedded(engine.memory(), args.rdi, args.rsi, args.rdx,
                    {call.embedded_header_bytes, call.embedded_code_bytes}, call.embedded_type,
                    [&](uint64_t base, uint64_t size) { return engine.gpu_readable(base, size); });
            })) return event;
            ++embedded;
            break;
        case Service::shader:
            if (!run(services::shader_binding, [&](const auto& args) {
                if (!agc.initialized() || args.rdi != call.output || args.rsi != call.source ||
                    args.rdx != call.length || args.rax != 0x8a6c0002)
                    throw std::runtime_error("invalid_shader_call");
                return shaders.create(engine.memory(), args.rdi, args.rsi, args.rdx,
                    [&](uint64_t base, uint64_t size) {
                        return direct_memory.mapped(base, 65536) && engine.gpu_readable(base, size);
                    }, shader_step ? std::optional{shader_upload.copied()} : std::nullopt);
            })) return event;
            break;
        case Service::compare:
            if (!run(services::strcmp_binding, [&](const auto& args) {
                if (args.rdi != call.output || args.rsi != call.source)
                    throw std::runtime_error("invalid_platform_call");
                return invoke_registered(args);
            })) return event;
            break;
        case Service::video_attribute:
            if (!run(services::video_attribute_binding, [&](const auto& args) {
                if (!returned_video_handle || args.rdi != call.output)
                    throw std::runtime_error("invalid_video_attribute");
                services::video_attribute(engine.memory(), args.rdi, args.rsi, args.rdx, args.rcx, args.r8,
                                          args.r9, stack_word(engine, args.rsp + 8),
                                          stack_word(engine, args.rsp + 16));
                return args.rax; // The setter has a void return convention.
            })) return event;
            break;
        case Service::video_buffers:
            if (!run(services::video_buffers_binding, [&](const auto& args) {
                if (args.rcx != call.output || args.r9 != call.source)
                    throw std::runtime_error("invalid_video_buffers");
                return video_buffers.register_buffers(engine.memory(), video_out, args.rdi, args.rsi,
                    args.rdx, args.rcx, args.r8, args.r9, uint32_t(stack_word(engine, args.rsp + 8)),
                    stack_word(engine, args.rsp + 16), [&](uint64_t address, uint64_t size) {
                        return direct_memory.mapped(address, size) && engine.gpu_readable(address, size);
                    });
            })) return event;
            break;
        default: throw std::runtime_error("unsupported_platform_service");
        }
        const auto prior_libc = continued_calls;
        sync_builder.returned(call);
        if (post_pixel_sync_step) {
            if (auto done = sync_predecessor->returned(engine, *main.post_pixel_surface_sync, call.service)) {
                const auto end = done->allocation.end;
                if (!valid_command_buffer(engine, command_buffer, command_base, end, false, pixel_cursor.table))
                    throw std::runtime_error("post_pixel_sync_final_cursor");
                restart_end = pixel_cursor.end = end;
                completed_post_pixel_sync = std::move(done);
            } else post_pixel_sync = std::move(sync_predecessor);
        }
        if (post_surface_sampler_step) {
            if (auto done = sampler_sync->returned(engine, *main.post_surface_sampler_sync, call.service, cancel)) {
                restart_end = pixel_cursor.end = done->allocation.end;
                post_surface_binding.reset();
                post_surface_sampler_done = std::move(done);
                if (main.post_sampler_uc)
                    engine.set_service_stop(event.thread, main.post_sampler_uc->profile.call_pc);
            } else post_surface_sampler = std::move(sampler_sync);
        }
        if (cycle_site) cycle_sync.returned(pixel_cursor.end);
        if (cycle_fill) cycle_sync = *cycle_compute;
        if (shader_step) {
            const auto word = call.service == Service::direct_allocate || call.service == Service::direct_map
                ? stack_word(engine, call.output) : 0;
            shader_upload.returned(call, word, direct_memory, engine);
            ++shader_calls;
            if (call.service == Service::shader) ++pixel_shaders;
        } else if (texture) {
            if (call.service == Service::deallocate) {
                if (const auto completed = upload.completed_linear_upload()) linear_upload = completed;
            }
            upload.returned(engine, call, last_allocation.value_or(0), allocation_size);
            if (call.service == Service::direct_map && upload.mapped_buffer())
                buffers.record(upload.mapped_buffer(), upload.extent());
            ++texture_calls;
            if (call.service == Service::copy) {
                ++texture_rows;
                if (upload.finish_borrowed(engine, event.exit, cancel, deadline)) ++texture_uploads;
                if (event.exit.reason != cpu::Reason::stopped) return event;
            }
            if (call.service == Service::deallocate) ++texture_uploads;
        } else if (sampler_step) {
            if (++sampler == main.sampler_setup.end()) {
                if (!ngs2.sampler_ready(call.source)) throw std::runtime_error("incomplete_sampler_setup");
                sampler = main.sampler_setup.begin();
                ++sampler_index;
            }
            ++platform_calls;
        } else if (decoded_step) {
            decoded.returned(call);
            if (call.service == Service::sampler_play) update_voice = update_gain_sp = 0;
            ++platform_calls;
        } else if (sample_step) {
            if (call.service == Service::direct_allocate) {
                cpu_physical = stack_word(engine, call.output);
                sample_size = call.length;
            }
            if (call.service == Service::cpu_map) {
                const auto address = stack_word(engine, call.output);
                if (!direct_memory.cpu_contains(address, call.length) || engine.gpu_readable(address, call.length))
                    throw std::runtime_error("invalid_cpu_mapping");
                sample_address = address;
                cpu_physical.reset();
            }
            if (joined_worker && call.service == Service::mutex_unlock) {
                sample = main.sample_upload.begin();
            } else if (++sample == main.sample_upload.end()) {
                sample = main.sample_upload.begin();
                ++sample_index;
            }
            ++platform_calls;
        } else {
            if (viewport_restart && call.service == Service::cx_indirect) {
                viewport_restart = false;
                viewport_pending = true;
                pixel_cursor.end = restart_end;
                outer_viewport = {};
            }
            if (stream_sync && call.sync_profile == 0x26170e) {
                if ((++stream_sync_index == main.stream_surface_sync.size()) !=
                    (call.service == Service::acquire && !call.source)) return event;
            }
            if (stream_surface_site && !post_pixel_color && call.service == Service::cx_add) {
                if (context.pending || context.count != 71 || published_context.list.count != context.count) return event;
                stream_step = StreamStep::acquire;
            }
            if (stream_step == StreamStep::viewport && call.service == Service::cx_add) {
                if (context.pending || context.count != 55 || !stream_viewport.destination) return event;
                if (published_context.list.count != context.count ||
                    stream_viewport.destination != context.table + 45 * 8 ||
                    !std::ranges::equal(stream_viewport.snapshot, published_context.data().last(80)))
                    return event;
                stream_step = StreamStep::sample;
            }
            if (viewport_pending && call.service == Service::cx_add) {
                if (context.pending || !outer_viewport.destination || direct_writer_sp ||
                    call.rsp > UINT64_MAX - 0x60 || nested_target != &main.nested_surface) return event;
                viewport_pending = false;
                if (tile < gpu::outer_stream_limit) {
                    outer_writer = true;
                    direct_writer_sp = call.rsp + 0x60;
                    sync_end = pixel_cursor.end;
                } else pending_context = &main.after_tiles;
            }
            if (target_sync && ++target_site == main.outer_sync.end()) {
                if (call.service != Service::acquire || call.source) return event;
                pixel_cursor.end = stack_word(engine, command_buffer + 16);
                if (draw_sync.packet) {
                    draw_sync = {};
                    restart_end = pixel_cursor.end;
                    ++tile;
                    viewport_restart = true;
                } else {
                    target_dispatch = {};
                    viewport_pending = true;
                }
            }
            if (gain_step) {
                update_voice = stack_word(engine, call.rsp + 24);
                update_gain_sp = call.rsp;
            }
            if (call.service == Service::cx_indirect && !frame_step && next_pass) {
                surface_pass = next_pass;
                next_pass = nullptr;
            }
            if (call.service == Service::uc_indirect && direct_tail.tile && stream_cursor)
                stream_cursor = pixel_cursor.end = restart_end;
            if (cycle_config) {
                successor->config_returned(published_draws);
                stream_successor = *successor;
            } else if (restore_config && call.service == Service::uc_add) stream_step = StreamStep::primitive;
            if (call.service == Service::uc_add && clear_config.end) clear_config = {};
            if (call.service == Service::uc_add && stream_cursor) {
                vertex_entry = config.table + (config.count - 1) * 8;
                vertex_cursor = stream_cursor;
                stream_cursor = 0;
            }
            if (call.service == Service::uc_add && main.vertex_copy && call.rsp + 64 == main.vertex_copy->rsp) {
                vertex_entry = config.table + (config.count - 1) * 8;
                vertex_cursor = stack_word(engine, command_buffer + 16);
            }
            if (restarting == &main.after_static && nested_target == restarting &&
                call.service == Service::cx_add) {
                if (!static_pairs.published(engine, context)) return event;
                if (context.count == 18) {
                    restarted_target = {};
                    restarting = nullptr;
                }
            }
            if (binding_clear_state && call.service == Service::cx_add && context.count == 165 &&
                !clear_pairs.published(engine, context.table)) return event;
            if (binding_clear_state && call.service == Service::cx_add && context.count == 166)
                binding_clear_state = false;
            if (pending_context && call.service == Service::cx_copy) {
                surface_pass = pending_context;
                pending_context = nullptr;
            }
            if (rebind_step) {
                rebind.advance(rebind_site);
                if (compute_rebind) {
                    if (!successor->rebind_returned(call.service, context, shader_list)) return event;
                    if (!rebind.pending()) successor->phase = StreamTopology::Phase::pixel_writer;
                    stream_successor = *successor;
                } else if (!rebind.pending() && surface_pass == &main.stream_restore) {
                    if (stream_step != StreamStep::inactive || context.pending || shader_list.pending ||
                        context.count != 114 || shader_list.count != 12 || pixel_cursor.end != restart_end)
                        return event;
                    stream_step = StreamStep::writer;
                } else if (!rebind.pending() && surface_pass == &main.after_stream) {
                    if (!restored_sync.draw_end || nested_sample != SampleStep::inactive ||
                        config.pending || !config.drawn || pixel_cursor.table != restored_sync.tail ||
                        pixel_cursor.end != restart_end || context.count != 43 || shader_list.count != 6 ||
                        !interpolants.publish_continuation(engine, context, shader_list, restart_end,
                            static_sync.published_cx.table, restored_sync.tail,
                            restored_sync.published_cx, restored_sync.published_sh) ||
                        !published_context.extend(engine, context) || !published_draws.shader.extend(engine, shader_list))
                        throw std::runtime_error("invalid_stream_interpolants");
                } else if (!rebind.pending() && nested_target != &main.nested_surface) {
                    const bool sampled = nested_target == &main.sampled_surface;
                    if (sampled && (shader_list.packet + sizeof(indirect::Packet) != restart_end ||
                        shader_list.drawn || shader_list.pending || !shader_list.count))
                        throw std::runtime_error("invalid_sampled_shader_list");
                    using Layout = InterpolantPage::Layout;
                    const bool cleared = nested_target == &main.post_clear_surface;
                    if (cleared) {
                        if (pixel_cursor.end != restart_end ||
                            !valid_command_buffer(engine, command_buffer, command_base, restart_end,
                                                  false, pixel_cursor.table)) return event;
                        for (const auto* saved : {&restored_surface, &sampled_target, &clear_surface, &post_clear_upload})
                            if (!saved->retained(engine, context.table, pixel_cursor.table, context.count)) return event;
                    }
                    const auto layout = static_mapping ? Layout::after_static :
                                        cleared ? Layout::post_clear : sampled ? Layout::sampled : Layout::fresh;
                    const bool published = nested_target == &main.after_inputs
                        ? static_sync.draw_end && pixel_cursor.table == static_sync.tail &&
                          interpolants.publish_continuation(engine, context, shader_list, restart_end,
                              static_sync.published_cx.table, static_sync.tail,
                              static_sync.published_cx, static_sync.published_sh)
                        : interpolants.publish(engine, context, restart_end, mapping_page(), layout, &shader_list);
                    if (!published || (cleared && pixel_cursor.table != interpolants.table))
                        throw std::runtime_error("invalid_interpolant_page");
                    pixel_cursor = {restart_end, interpolants.table};
                }
            }
            if (stream_pair_step && successor->context_returned(call)) stream_successor = *successor;
            if (prim_step && stream_primitive) {
                if (prim_index + 1 < prim_group->size()) stream_successor = *successor;
                else if (!successor->pixel) {
                    successor->primitive_returned();
                    stream_successor = *successor;
                } else if (successor->begin_color_append(main, *prim_group, prim_index, queue_generation)) {
                    stream_successor = *successor;
                }
            }
            if (cycle_primitive && prim_index + 1 < prim_group->size()) stream_successor = *successor;
            if (prim_step && post_sampler_primitive && prim_group == &post_sampler_primitive->calls)
                post_sampler_primitive->advance();
            if (prim_step && ++prim_index == prim_group->size()) {
                if (restore_primitive) {
                    if (stream_history.returned(main, *prim_group, prim_index) &&
                        !next_pass && !pending_context && !main.stream_topology.empty() &&
                        (!cycle_primitive || !successor->compute_input || successor->pixel))
                        stream_successor = cycle_primitive
                            ? successor->next_cycle(context, shader_list, config)
                            : StreamTopology{nested_target, command_buffer, command_base,
                                             pixel_cursor, context, shader_list, config};
                    stream_step = StreamStep::inactive;
                }
                if (surface_pass == &main.later_restore && prim_group == &main.topology_update) {
                    if (!main.repeated_lines.context.after_restore(main.later_lines.context,
                            surface_pass->context, main.third_draw_passes.back().context)) return event;
                    pending_context = &main.repeated_lines;
                }
                if (line_list() && surface_pass != &main.repeated_lines && prim_group == &main.topology_update) {
                    pending_context = main.triangle_restore(surface_pass);
                    if (!pending_context) return event;
                }
                if (prim_group == &main.target_topology && nested_target != &main.nested_surface) {
                    if (surface_pass || !restart_end || config.pending || context.pending ||
                        !valid_command_buffer(engine, command_buffer, command_base, restart_end, false,
                                              pixel_cursor.table)) return event;
                    direct_writer_sp = prim_group->front().rsp + 0x110;
                    sync_end = pixel_cursor.end = restart_end;
                }
                if (prim_group == &main.direct_topology) {
                    direct_writer_sp = prim_group->front().rsp + 0x110;
                    surface_pass = nullptr;
                }
                if (prim_group == &main.topology_update) {
                    if (surface_pass == &main.compute_restore) {
                        const auto& repeated = main.repeated_triangles.context;
                        if (!repeated.restores(main.compute_lines.context, surface_pass->context) ||
                            repeated.resume == main.sampler_pass.context.resume) return event;
                        pending_context = &main.repeated_triangles;
                    }
                    if (surface_pass == &main.pixel_restore) {
                        pending_context = main.after_pixel(surface_pass);
                        if (!pending_context) return event;
                    }
                    if (surface_pass == &main.repeated_triangles) pending_context = &main.next_state;
                    const auto& passes = main.third_draw_passes;
                    for (size_t i = 1; i < passes.size(); ++i)
                        if (surface_pass == &passes[i - 1]) pending_context = &passes[i];
                }
                if (post_loop && prim_group == &main.topology_update) {
                    const bool sampled = post_loop == &sampled_target;
                    if (context.count != (sampled ? 116 : 55) || context.pending || post_loop->end ||
                        pixel_cursor.end != restart_end ||
                        !valid_command_buffer(engine, command_buffer, command_base, restart_end,
                                              false, pixel_cursor.table)) return event;
                    *post_loop = {restart_end, context.table, context.count};
                    post_loop->descriptor_tail = pixel_cursor.table;
                }
                if (surface_pass == &main.after_stream && prim_group == &main.topology_update) {
                    if (!stream_payload.can_sample() || stream_step != StreamStep::inactive || stream_dispatch.packet ||
                        context.count != 45 || config.count != 2 || context.pending || config.pending ||
                        pixel_cursor.end != restart_end) return event;
                    if (!published_draws.config.extend(engine, config)) return event;
                    stream_step = StreamStep::first;
                    surface_pass = nullptr;
                }
                if (surface_pass == &main.input_restore && prim_group == &main.topology_update) {
                    if (!following_primitive || !input_sync.draw_end || restored_primitive ||
                        pixel_cursor.end != restart_end || !prior_primitive.matches(engine, previous_primitive + 8) ||
                        !valid_command_buffer(engine, command_buffer, command_base, restart_end, false, pixel_cursor.table))
                        throw std::runtime_error("invalid_restored_primitive");
                    restored_primitive = true;
                    sync_end = pixel_cursor.end;
                    surface_pass = nullptr;
                }
                if (surface_pass == &main.following_pass && prim_group == &main.topology_update) {
                    following_primitive = true;
                    surface_pass = nullptr;
                }
                const bool finished_post_sampler = post_sampler_primitive &&
                    prim_group == &post_sampler_primitive->calls;
                if (finished_post_sampler) {
                    if (main.target_topology.empty() || !main.primitive_copy || context.pending || config.pending ||
                        pixel_cursor.end != restart_end ||
                        !valid_command_buffer(engine, command_buffer, command_base, restart_end, false, pixel_cursor.table))
                        return event;
                    const auto writer_rsp = main.target_topology.front().rsp + 0x110;
                    const auto sh_matches = [&](const auto& site) {
                        return site.service == Service::sh_direct && site.rsp == writer_rsp &&
                            site.trap_pc && site.return_pc == main.topology_bias + 0x22db2 &&
                            site.output == command_buffer && site.source == main.topology_bias + 0x24793 &&
                            site.length == main.topology_bias && site.options == main.topology_bias + 0x23010;
                    };
                    const auto payload_matches = [&](const auto& site) {
                        return site.service == Service::payload && site.rsp == writer_rsp + 32 &&
                            site.trap_pc && site.return_pc == main.topology_bias + 0x247a0 &&
                            site.output == writer_rsp + 48 && site.source == command_buffer &&
                            site.length == main.topology_bias && site.options == main.topology_bias + 0x27e00;
                    };
                    if (std::ranges::count_if(main.update_calls, sh_matches) != 1 ||
                        std::ranges::count_if(main.update_calls, payload_matches) != 1) return event;
                    const auto sh = std::ranges::find_if(main.update_calls, sh_matches);
                    const auto payload = std::ranges::find_if(main.update_calls, payload_matches);
                    post_sampler_writer = PostSamplerWriter::rebase(
                        *sh, *payload, *main.primitive_copy, *post_sampler_primitive,
                        writer_rsp, {command_buffer, command_base, queue_generation,
                                     pixel_cursor.end, pixel_cursor.table});
                    direct_writer_sp = post_sampler_writer->calls.front().rsp;
                    sync_end = pixel_cursor.end = restart_end;
                }
                prim_group = nullptr;
                if (finished_post_sampler) post_sampler_primitive.reset();
                prim_index = 0;
                prim_pair = 0;
            }
            if (frame_step) {
                update_voice = update_gain_sp = 0;
                ++platform_calls;
                update_active = ++frame_site == main.frame_calls.end();
                if (update_active) frame_site = main.frame_calls.begin();
            } else finish_continuation(next, launch_step, lookup, platform_calls, continued_calls);
            if (post_sampler_writer_step && post_sampler_writer) {
                post_sampler_writer->advance();
                if (!post_sampler_writer->pending()) {
                    post_sampler_writer.reset();
                    direct_writer_sp = 0;
                    sync_end = 0;
                }
            }
            // Only the pinned launch call after the parent's checked RET qualifies.
            if (launch_step && call.service == Service::bulk_zero && active_fs == caller.fs &&
                joined_workers == parked.size() &&
                (!slices.preserve_join_time || call.state_phase == StatePhase::first_clear))
                slices.state_cleared(elapsed, cancel, max_ticks, deadline);
        }
        // The pinned first upload checks all rows before free. Subsequent
        // uploads pass TextureUpload's comparison and release state machine.
        // In both cases the guest RET and caller frame have been checked.
        if (call.service == Service::deallocate && sites && guarded_releases == 1 &&
            (texture || call.before_free) && call.trap_pc == sites->release.trap_pc &&
            call.return_pc == sites->release.return_pc && call.rsp == sites->release.rsp)
            slices.released(++texture_releases, elapsed, cancel, max_ticks, deadline);
        if (call.batch_after_return) {
            // A single runnable context needs no rotation during long guest
            // loops. All service traps, checkpoints and the absolute deadline
            // still apply. Never reset the session dispatch count.
            if (runnable.size() != 1 ||
                (call.batch_after_return != 4096 && call.batch_after_return != 16384))
                throw std::runtime_error("invalid_batch_schedule");
            quantum = call.batch_after_return;
        }
        if (post_join.joined.slices && active_fs == caller.fs && main_services > post_join.last_index) {
            using Kind = PostJoinTiming::Class;
            auto kind = launch_step ? Kind::launch : texture ? Kind::texture : shader_step ? Kind::shader :
                        continued_calls != prior_libc ? Kind::libc : Kind::platform;
            post_join.returned(kind, main_services, call.state_phase, elapsed, slices.count);
        }
    }
    if (!stopped(main.return_pc)) return event;
    if (event.exit.state.rsp != caller.rsp) throw std::runtime_error("invalid_main_return");
    event.exit.detail = "main_returned";
    return event;
} catch (const services::GuestProcessExit& exit) {
    engine.cancel();
    event.exit.detail = exit.what();
    event.exit.reason = cpu::Reason::stopped;
    return event;
} catch (const std::exception& error) {
    // Preserve the last checkpoint or service trap for fault diagnostics.
    engine.cancel();
    event.exit.detail = error.what();
    // A checked service can observe interruption between CPU dispatches.
    event.exit.reason = event.exit.detail == "cancelled" || event.exit.detail == "deadline"
        ? cpu::Reason::cancelled : cpu::Reason::fault;
    return event;
}
}
