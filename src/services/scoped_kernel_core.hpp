#pragma once
#include "services/fallback_kernel.hpp"
#include "services/scoped_clock.hpp"
#include "services/scoped_direct.hpp"
#include "services/scoped_equeue.hpp"
#include "services/scoped_event_flag.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/scoped_vm.hpp"
#include <cstdlib>

namespace ps5::services {
// ps5rs 6122a08e libc.txt and libkernel.txt. All mutable state belongs to
// the serialized session, including clocks, worker names and UUID identity.
inline constexpr std::string_view scoped_clock_nid = "QZP6I9ZZxpE";
inline constexpr std::string_view scoped_sleep_nid = "-ZR+hG7aDHw";
inline constexpr std::string_view scoped_clock_gettime_nid = "QBi7HCK03hw";
inline constexpr std::string_view scoped_get_sched_nid = "P41kTWUS3EI", scoped_set_sched_nid = "oIRFTjoILbg";
inline constexpr std::string_view scoped_rename_nid = "GBUY7ywdULE", scoped_uuid_nid = "Xjoosiw+XPI";
inline constexpr std::string_view scoped_is_stack_nid = "yDBwVAolDgg", scoped_range_name_nid = "DGMG3JshrZU";
inline constexpr std::string_view scoped_is_trinity_nid = "tU5e3f9gSiU";
inline constexpr std::string_view scoped_gpo_nid = "ca7v6Cxulzs", scoped_gpi_nid = "4oXYe9Xmk0Q";
// AnyPS5 discussion #726 and 7251c7a8 libkernel/System/src/Process.cpp.
inline constexpr std::string_view scoped_operation_mode_nid = "NH6xARDOVv8";
inline constexpr std::string_view scoped_umtx_nid = "04AjkP0jO9U"; // _umtx_op
inline constexpr std::array scoped_kernel_core_nids{
    scoped_sleep_nid, scoped_clock_gettime_nid, scoped_get_sched_nid, scoped_set_sched_nid,
    scoped_rename_nid, scoped_uuid_nid, scoped_is_stack_nid, scoped_range_name_nid, scoped_is_trinity_nid,
    scoped_gpo_nid, scoped_gpi_nid, scoped_clear_event_flag_nid, scoped_cancel_event_flag_nid,
    scoped_event_filter_nid, scoped_delete_user_event_nid, scoped_checked_release_nid, scoped_direct_query_nid,
    scoped_operation_mode_nid, scoped_umtx_nid};

// AnyPS5 7251c7a8 libkernel/SyncOnAddress. Shared word waits
// compare once on entry. A wake completes the saved call even if another
// guest has already restored the original value.
inline std::optional<uint32_t> scoped_umtx(cpu::GuestMemory& memory, uint64_t error_slot,
                                           auto& waits, const auto& event, uint64_t caller) {
    const auto& r = event.exit.state;
    auto fault = [&](uint32_t error = 14) -> uint32_t {
        if (!scoped_io::put(memory, error_slot, error))
            throw std::runtime_error("scoped_errno_write_denied");
        return UINT32_MAX;
    };
    switch (uint32_t(r.rsi)) {
    case 2: { // UMTX_OP_WAIT
        // A null size selects a relative uint32_t microsecond timeout.
        // Retry the saved call without rereading a guest-owned timeout.
        if (r.r8 && r.rcx) throw std::runtime_error("unsupported_umtx_timeout");
        if (waits.resumed()) return waits.address_timed_out() ? fault(60) : 0;
        uint32_t micros{};
        if (r.r8 && !scoped_io::get(memory, r.r8, micros)) return fault();
        if (r.rdi & 7) throw std::runtime_error("unaligned_umtx_wait");
        uint64_t word{};
        if (!scoped_io::get(memory, r.rdi, word)) return fault();
        if (word != r.rdx) return 0;
        if (r.r8) {
            if (!micros) return fault(60); // ETIMEDOUT
            waits.sleep_on_address(event, caller, micros);
        } else waits.sleep_until_ready(event, caller);
        return std::nullopt;
    }
    case 3: { // UMTX_OP_WAKE wakes at least one if present.
        if (!r.rdi) return fault();
        const auto count = std::max<int32_t>(1, int32_t(r.rdx));
        waits.notify_address(event.exit.trap_pc, r.rdi, count);
        return 0;
    }
    default: throw std::runtime_error("unsupported_umtx_operation");
    }
}

// AnyPS5 7251c7a8 libkernel/System/src/Process.cpp. The 60-bit UUID v1
// timestamp uses 100 ns since the Gregorian epoch and little-endian fields.
inline uint32_t scoped_uuid(cpu::GuestMemory& memory, uint64_t output, FallbackKernel::Metadata& state) {
    if (!output) return 0x80020016;
    if (!state.uuid_time) {
        arc4random_buf(state.uuid_node.data(), state.uuid_node.size());
        state.uuid_node[0] = (state.uuid_node[0] & 0x3f) | 0x80;
        state.uuid_node[2] |= 1; // Random multicast node, never a host hardware address.
    }
    const auto now = GuestClock::realtime_now().time_since_epoch();
    const auto ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100;
    state.uuid_time = std::max<uint64_t>(state.uuid_time + 1, ticks + 122192928000000000ll);
    std::array<uint64_t, 2> uuid{state.uuid_time | (uint64_t{1} << 60), std::bit_cast<uint64_t>(state.uuid_node)};
    return scoped_io::put(memory, output, uuid) ? 0 : 0x8002000e;
}

// The scheduler handles sleep, and the mapping owner commits a checked
// release only after validating view ownership and video pins.
inline uint64_t scoped_kernel_core(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                                   FallbackKernel& kernel, ScopedEventFlag& flags, ScopedEqueue& queues,
                                   const ScopedDirect& direct, ScopedVm& vm, const auto& schedule) {
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, denied = 0x8002000d;
    // libc/src/Time.cpp uses the process clock in signed 64-bit microseconds.
    if (nid == scoped_clock_nid) return kernel.elapsed_ns() / 1000;
    if (nid == scoped_clock_gettime_nid) {
        if (!r.rsi) return fault;
        std::array<int64_t, 2> now{};
        if (auto error = read_scoped_clock(uint32_t(r.rdi), now, kernel.elapsed_ns())) return 0x80020000u | error;
        return scoped_io::put(memory, r.rsi, now) ? 0 : fault;
    }
    if (nid == scoped_get_sched_nid || nid == scoped_set_sched_nid) {
        const auto op = scoped_posix_sched_nids[nid == scoped_get_sched_nid];
        const auto error = kernel.posix_sched(op, memory, r, true);
        return error ? 0x80020000u | error : 0;
    }
    if (nid == scoped_rename_nid || nid == scoped_range_name_nid) {
        const bool thread = nid == scoped_rename_nid;
        if (thread && (!r.rdi || !kernel.registered(r.rdi))) return 0x80020003;
        const auto address = thread ? r.rsi : r.rdx;
        if (!thread && !address) return fault;
        std::array<uint8_t, 32> name{};
        if (address) {
            for (size_t i = 0; i < name.size(); ++i) {
                if (address > UINT64_MAX - i || !scoped_io::get(memory, address + i, name[i])) return fault;
                if (!name[i]) break;
            }
            if (name.back()) return 0x8002003f;
        }
        if (!thread) return vm.name_range(r.rdi, r.rsi, name);
        if (name.front()) kernel.metadata.names[r.rdi] = name;
        else kernel.metadata.names.erase(r.rdi);
        return 0;
    }
    if (nid == scoped_is_stack_nid) {
        uint64_t low{}, high{};
        if (r.rdi == UINT64_MAX) return invalid;
        if (const auto* worker = schedule.live_stack(r.rdi)) {
            low = worker->bottom;
            high = worker->top;
        } else {
            uint8_t byte;
            if (!vm.contains(r.rdi, 1) && !scoped_io::get(memory, r.rdi, byte)) return denied;
        }
        if (r.rsi && !scoped_io::put(memory, r.rsi, low)) return fault;
        if (r.rdx && !scoped_io::put(memory, r.rdx, high)) return fault;
        return 0;
    }
    if (nid == scoped_direct_query_nid) return direct.query(memory, r);
    if (nid == scoped_clear_event_flag_nid || nid == scoped_cancel_event_flag_nid)
        return flags.dispatch(nid, memory, r, r.fs);
    if (nid == scoped_event_filter_nid || nid == scoped_delete_user_event_nid)
        return queues.dispatch(nid, memory, r);
    if (nid == scoped_uuid_nid) return scoped_uuid(memory, r.rdi, kernel.metadata);
    if (nid == scoped_is_trinity_nid) return 0; // The scoped AGC profile models the base console.
    if (nid == scoped_operation_mode_nid) {
        // sceKernelGetOperationMode reports the same base-console profile.
        // Validate both independent int outputs before publishing either.
        if (!scoped_io::writable<int32_t>(memory, r.rdi) || !scoped_io::writable<int32_t>(memory, r.rsi) ||
            !scoped_io::put(memory, r.rdi, int32_t{2}) || !scoped_io::put(memory, r.rsi, int32_t{0}))
            throw std::runtime_error("operation_mode_output_denied");
        return r.rax; // void
    }
    if (nid == scoped_gpi_nid) return kernel.metadata.gpo;
    if (nid == scoped_gpo_nid) {
        kernel.metadata.gpo = uint32_t(r.rdi);
        return r.rax; // void
    }
    throw std::runtime_error("unsupported_scoped_kernel_call");
}
}
