#include "runtime/bounded.hpp"
#include "runtime/agc_copy_guard.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"
#include "services/defaults.hpp"
#include "services/heap.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t first = 0x70000000, on_exit_pc = first + 16;
constexpr uint64_t fill_pc = first + 32, scratch = 0x62000000;
constexpr uint64_t intent_pc = first + 40, params = scratch + 64;
constexpr uint64_t video_pc = first + 42, handle = scratch + 0x80, priority = scratch + 0x88;
constexpr uint64_t user_pc = first + 44;
constexpr uint64_t pad_init_pc = first + 46, initial_user_pc = first + 48, pad_open_pc = first + 50;
constexpr uint64_t user_output = scratch + 0x90;
constexpr uint64_t pad_info_pc = first + 52, info_output = scratch + 0x100;
constexpr uint64_t copy_pc = first + 54, copy_output = scratch + 0x140;
constexpr uint64_t sysmodule_pc = first + 56, ngs2_pc = first + 58, malloc_pc = first + 60;
constexpr uint64_t ngs2_output = scratch + 0x180;
constexpr uint64_t ngs2_create_pc = first + 62, ngs2_handle = scratch + 0x280;
constexpr uint64_t rack_query_pc = first + 64, rack_create_pc = first + 66;
constexpr uint64_t sampler_output = scratch + 0x290, sampler_workspace = 0x500100a0;
constexpr uint64_t callbacks = first + 4096, lazy = 0x71000000;

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void context_diagnostics() {
    PlatformCall call{Service::cx_copy, 0, 0, 0, 2};
    MainCall main{};
    PublishedDraws published{};
    auto& updates = main.update_calls;
    RegisterList list{};
    const cpu::Registers state{.rbp = 16};
    auto expect = [&](bool selected, bool add, unsigned reads, std::string_view reason) {
        unsigned seen{};
        auto word = [&](uint64_t at) -> uint64_t {
            require(seen < reads, "unexpected caller read");
            constexpr std::array<uint64_t,3> offsets{16,24,40}, values{32,1,2};
            require(at == offsets[seen], "caller read order");
            return values[seen++];
        };
        try {
            require_context_caller(selected, call, list, add, state, main, published, word);
        } catch (const std::runtime_error& error) {
            if (reason.empty() || reason != error.what()) throw;
            require(seen == reads, "wrong failure precedence");
            return;
        }
        require(reason.empty() && seen == reads, "missing context diagnostic");
    };
    expect(true, false, 0, "invalid_context_caller_frame_missing_cx_copy_none");
    call.callers = PlatformCall::Callers{16,32,9,2};
    expect(false, false, 0, "invalid_context_caller_service");
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_cx_copy_none");
    auto other = call;
    other.service = Service::cx_add;
    updates.push_back(other);
    other = call;
    ++other.return_pc;
    updates.push_back(other);
    other = call;
    ++other.rsp;
    updates.push_back(other);
    other = call;
    ++other.length;
    updates.push_back(other);
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_cx_copy_none");
    updates.push_back(call);
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_cx_copy_one");
    auto alternative = call;
    alternative.callers->resume = 1;
    updates.push_back(alternative);
    // A matching alternative must never replace the selected callback.
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_cx_copy_multiple");
    std::ranges::reverse(updates);
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_cx_copy_multiple");
    call.service = Service::cx_add;
    expect(true, true, 2, "invalid_context_caller_frame_mismatch_cx_add_one");
    call.service = Service::uc_copy;
    updates = {call};
    other = call;
    ++other.length; // UC selection does not inspect the CX wrapper key.
    updates.push_back(other);
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_uc_copy_multiple_other_counts_differ_parent_not_evaluated_no_immediate_restore");
    published.context.list.count = 115;
    published.shader.list.count = 12;
    published.config.list.count = 3;
    main.nested_prim.assign(4, call);
    expect(true, false, 2, "invalid_context_caller_frame_mismatch_uc_copy_multiple_nested_primitive_counts_match_parent_not_evaluated_no_immediate_restore");
    for (auto* saved : {&published.context, &published.shader, &published.config}) {
        --saved->list.count;
        expect(true, false, 2, "invalid_context_caller_frame_mismatch_uc_copy_multiple_nested_primitive_counts_differ_parent_not_evaluated_no_immediate_restore");
        ++saved->list.count;
    }
    main.nested_prim.clear();
    for (auto* group : {&main.topology_update, &main.nested_topology, &main.target_topology, &main.direct_topology}) {
        group->assign(4, call);
        expect(true, false, 2, "invalid_context_caller_frame_mismatch_uc_copy_multiple_topology_counts_match_parent_not_evaluated_no_immediate_restore");
        group->clear();
    }
    constexpr std::string_view prefix = "invalid_context_caller_frame_mismatch_uc_copy_multiple_other_counts_match_parent_";
    auto parent = [&](unsigned reads, const char* role) {
        expect(true, false, reads, std::string(prefix) + role + "_no_immediate_restore");
    };
    call.callers = PlatformCall::Callers{0,32,1,3};
    parent(0, "not_evaluated");
    call.callers = PlatformCall::Callers{16,48,1,3};
    parent(1, "not_evaluated");
    call.callers = PlatformCall::Callers{16,32,1,3};
    parent(3, "unknown");
    // Different registered depths may share a family. Different families
    // with the same parent return cannot be distinguished by this read.
    auto profile = [&](auto& group) {
        group.resize(4);
        auto& site = group.front();
        site.service = Service::interpolant;
        site.rsp = call.rsp + 16;
        site.callers = PlatformCall::Callers{32,48,1,2};
    };
    profile(main.prim_update);
    profile(main.stream_prim);
    profile(main.nested_prim);
    parent(3, "state");
    profile(main.topology_update);
    parent(3, "ambiguous");
    main.prim_update.clear();
    main.stream_prim.clear();
    main.nested_prim.clear();
    profile(main.nested_topology);
    parent(3, "topology");
    main.nested_topology.clear();
    main.topology_update.clear();
    profile(main.target_topology);
    parent(3, "target");
    profile(main.direct_topology);
    parent(3, "ambiguous");
    main.target_topology.clear();
    parent(3, "direct");
    call.callers->parent_resume = 2;
    expect(true, false, 3, "invalid_context_caller_list");
    call.service = Service::uc_add;
    updates.push_back(call);
    call.callers.reset();
    expect(true, true, 0, "invalid_context_caller_frame_missing_uc_add_one");
    call.service = Service::cx_copy;
    call.callers = PlatformCall::Callers{16,32,1,2};
    list.count = 5;
    list.capacity = 4;
    list.pending = 1;
    expect(true, false, 3, "invalid_context_caller_list");
    list.table = 64;
    list.drawn = true;
    expect(true, false, 3, "invalid_context_caller_list");
    list.drawn = false;
    expect(true, false, 3, "invalid_context_caller_capacity");
    list.count = 3;
    expect(true, false, 3, "invalid_context_caller_capacity");
    list.count = 2;
    expect(true, false, 3, "invalid_context_caller_pending");
    list.pending = 0;
    expect(true, false, 3, {});
    call.service = Service::cx_add;
    expect(true, true, 3, "invalid_context_caller_pending");
    list.pending = 2;
    expect(true, true, 3, {});
}

template<class Verify>
void reject(Verify verify, const loader::Plan& plan, const std::vector<uint8_t>& bytes,
            std::string_view expected) {
    try {
        verify(plan, bytes);
    } catch (const std::runtime_error& error) {
        if (expected == error.what()) return;
        throw;
    }
    throw std::runtime_error("accepted unverified entry prefix, expected " + std::string(expected));
}

enum class Mode {
    unresolved, boundary, init_env, register_callbacks, dt_init, init_budget, init_fault, decoder_budget,
    init_bad_return, guest_main, main_budget, main_return, main_bad_return,
    bad_argc, bad_argv, bad_terminator,
    constructors, wrong_target, constructor_budget, main_fills, wrong_fill,
    intent, null_intent, intent_budget, bad_reserved, wrong_intent_site,
    video, bad_video, wrong_video_site, video_budget,
    user, bad_priority, wrong_user_site, user_budget, terminal_fill,
    pad, wrong_pad_site, wrong_user_output, protected_output, bad_pad_config, pad_budget,
    scalar_new, exhausted_new, bypass_new_plt,
    pad_info, wrong_info_output, protected_info, info_budget,
    copy, wrong_copy_source, wrong_copy_length, protected_copy,
    sysmodule, bad_sysmodule_id, ngs2_query, bad_ngs2_options, wrong_ngs2_output,
    allocate, wrong_allocation_length, ngs2_create, wrong_handle_output,
    sampler_query, sampler_allocate, sampler_create, wrong_sampler_output,
    submixer_copy, submixer_query, submixer_allocate, submixer_create, wrong_submixer_options,
    rack_info, voice_handle, wrong_voice_output, first_voice, all_voices, bad_voice_command,
    reverb_query, reverb_allocate, reverb_create, reverb_voice,
    reverb_setup, reverb_copy, reverb_params, reverb_run, bad_reverb_event,
    mastering_copy, mastering_query, mastering_allocate, mastering_create, mastering_voices,
    first_route, first_play, all_routes,
    first_master_setup, master_setups, first_output, first_master_play, all_outputs,
    attr_init, attr_stack, thread_create, attr_destroy,
    record_fill, record_copy, second_fill, strlcpy,
    dialog_load, second_user, save_data, common_dialog, save_dialog,
    mount_fill, save_mount, format_path, save_stat, save_unmount,
    uds_load, uds_fill, uds_init, uds_user, uds_context, uds_handle, uds_register,
    first_gpu_fill, second_gpu_fill, writable_data, readonly_data, agc_init,
    agc_defaults, agc_internal, agc_trinity, registration_query,
    direct_allocate, direct_label, direct_map,
    first_record_fill, first_record_copy, second_record_fill, second_record_copy, default_owner,
    max_name_length, second_allocate, second_label, second_map,
    repeat_owner, repeat_length, wrong_repeat_output,
    first_surface_fill, second_surface_fill, wrong_surface_length,
    nested_surface_fill, surface_map, wrong_buffer_count, wrong_shader_thunk, wrong_fill_byte, wrong_callback_slot,
    wrong_child_entry, wrong_fill_extent, join, bad_join_free, bad_join_stack, join_payload, missing_delete
};

namespace submixer {
constexpr uint64_t source = scratch + 0x400, options = scratch + 0x500;
constexpr uint64_t output = scratch + 0x2a0, workspace = 0x50011160;
constexpr uint64_t info_pc = first + 68, voice_pc = first + 70;
constexpr uint64_t info_output = scratch + 0x600, voice_output = scratch + 0x700;
constexpr uint64_t control_pc = first + 72, command_address = scratch + 0x800;

unsigned controls(Mode mode) {
    if (mode == Mode::first_voice) return 1;
    if (mode == Mode::all_voices) return 5;
    return 0;
}

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::submixer_copy: return 1;
    case Mode::submixer_query: return 2;
    case Mode::submixer_allocate:
    case Mode::wrong_submixer_options: return 3;
    case Mode::submixer_create: return 4;
    case Mode::rack_info:
    case Mode::wrong_voice_output: return 5;
    case Mode::voice_handle:
    case Mode::bad_voice_command: return 6;
    case Mode::first_voice:
    case Mode::all_voices: return 5 + 2 * controls(mode);
    default: return 0;
    }
}

// The generated 200-byte option has a 64-byte empty name, a 512-sample
// grain, five voices and two output channels. All reserved fields are zero.
constexpr auto option_bytes() {
    std::array<uint8_t, 200> bytes{};
    bytes[0] = 200;
    bytes[77] = 2;
    bytes[80] = 5;
    bytes[84] = bytes[88] = 1;
    bytes[92] = 8;
    bytes[96] = 10;
    bytes[100] = 2;
    bytes[176] = bytes[184] = bytes[192] = 8;
    bytes[180] = 4;
    bytes[188] = 1;
    return bytes;
}

void prepare(Mode mode, cpu::Engine& engine, std::vector<PlatformCall>& calls) {
    std::array<uint8_t, 202> guard;
    guard.fill(0xa5);
    engine.write(source, option_bytes());
    engine.write(options - 1, guard);
    engine.write(output, std::span(guard).first(16));
    calls.push_back({Service::copy, copy_pc, 0x8023d5, 0x7ffeff88, options, source, 200});
    if (mode == Mode::submixer_copy) return;
    calls.push_back({Service::rack_query, rack_query_pc, 0x802405, 0x7ffeff88, ngs2_output, 8192, 0, options});
    if (mode == Mode::submixer_query) return;
    calls.push_back({Service::allocate, malloc_pc, 0x802435, 0x7ffeff88, 0, 0, 262});
    if (mode == Mode::submixer_allocate) return;
    calls.push_back({Service::rack_create, rack_create_pc, 0x802475, 0x7ffeff88, output, ngs2_output, 8192, options});
    if (mode == Mode::wrong_submixer_options) ++calls.back().options;
    if (returns(mode) < 5) return;

    std::array<uint8_t, 280> sentinels;
    sentinels.fill(0xa5);
    engine.write(info_output - 8, sentinels);
    engine.write(info_pc + 1, std::array<uint8_t, 1>{0xc3});
    calls.push_back({Service::rack_info, info_pc, 0x8024a5, 0x7ffeff88, info_output, 0, 232});
    if (mode == Mode::rack_info) return;
    engine.write(voice_pc + 1, std::array<uint8_t, 1>{0xc3});
    const auto pairs = controls(mode);
    if (pairs || mode == Mode::bad_voice_command)
        engine.write(control_pc + 1, std::array<uint8_t, 1>{0xc3});
    std::array<uint32_t, 4> setup{16, 0x20000000, 2, 0};
    if (mode == Mode::bad_voice_command) setup[2] = 3;
    engine.write(command_address, std::bit_cast<std::array<uint8_t, 16>>(setup));
    for (unsigned index = 0; index < std::max(1u, pairs); ++index) {
        calls.push_back({Service::voice_handle, voice_pc, 0x8024d5, 0x7ffeff88, voice_output, index});
        if (mode == Mode::wrong_voice_output) ++calls.back().output;
        if (pairs || mode == Mode::bad_voice_command)
            calls.push_back({Service::voice_control, control_pc, 0x802505, 0x7ffeff88, command_address, 0x2000 + index});
    }
}

void verify_voice(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    constexpr uint32_t guard = 0xa5a5a5a5;
    constexpr std::array<uint32_t, 58> info{
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, // empty name
        3,0, workspace,0,262,0, 0,0,0,0,0,0,0,0,0,0, guard,guard, 1,0,
        1,8192,3,64,512,5,40,1,1,8,10,2,0,0,1};
    std::array<uint32_t, 70> expected;
    expected.fill(guard);
    std::copy(info.begin(), info.end(), expected.begin() + 2);
    const auto pairs = controls(mode);
    const auto lookups = pairs ? pairs : unsigned(mode == Mode::voice_handle || mode == Mode::bad_voice_command);
    if (lookups) {
        expected[66] = 0x2000 + lookups - 1; // most recent voice handle
        expected[67] = 0;
    }
    std::array<uint8_t, 280> actual{};
    require(result.submixer_handle == 3 && result.rack_info_returned &&
            result.voice_returns == lookups && result.voice_controls == pairs &&
            memory.read(info_output - 8, actual) == cpu::CopyResult::ok &&
            actual == std::bit_cast<decltype(actual)>(expected), "wrong rack information or voice handle extent");
    const auto& regs = result.exit.state;
    if (pairs) {
        require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                result.target_identity && result.target_identity->module == "libSceNgs2.prx" && regs.rax == 0,
                "wrong boundary after voice setup");
        if (pairs == 1) {
            require(result.target == "MwmHz8pAdAo#G#H" && result.return_pc == 0x8024d5 &&
                    result.exit.trap_pc == voice_pc && regs.rip == voice_pc + 1 &&
                    regs.rdi == 3 && regs.rsi == 1 && regs.rdx == voice_output, "wrong second voice lookup");
        } else {
            require(result.target == "0eFLVCfWVds#G#H" && result.return_pc == 0x802535 &&
                    result.exit.trap_pc == rack_query_pc && regs.rip == rack_query_pc + 1 &&
                    regs.rdi == 8193 && regs.rsi == 0 && regs.rdx == ngs2_output, "wrong reverb query boundary");
        }
    } else if (mode == Mode::bad_voice_command) {
        require(result.exit.reason == cpu::Reason::fault && result.reason == "unsupported_ngs2_voice_command" &&
                result.exit.trap_pc == control_pc && regs.rip == control_pc + 1 &&
                regs.rdi == 0x2000 && regs.rsi == command_address, "wrong voice command rejection");
    } else if (lookups) {
        require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                result.target == "uu94irFOGpA#G#H" && result.target_identity &&
                result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x802505 &&
                result.exit.trap_pc == lazy && regs.rip == lazy + 1 && regs.rax == 0 &&
                regs.rdi == 0x2000 && regs.rsi == scratch + 0x800, "wrong voice control boundary");
    } else {
        require(regs.rax == 0 && regs.rdi == 3 && regs.rsi == 0 && regs.rdx == voice_output,
                "wrong voice handle arguments");
        if (mode == Mode::wrong_voice_output) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call" &&
                    result.exit.trap_pc == voice_pc && regs.rip == voice_pc + 1, "wrong voice output rejection");
        } else {
            require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                    result.target == "MwmHz8pAdAo#G#H" && result.target_identity &&
                    result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x8024d5 &&
                    result.exit.trap_pc == lazy && regs.rip == lazy + 1, "wrong voice handle boundary");
        }
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto& regs = result.exit.state;
    const bool queried = returns(mode) >= 2, allocated = returns(mode) >= 3, created = returns(mode) >= 4;
    constexpr uint64_t guard = 0xa5a5a5a5a5a5a5a5ull;
    constexpr auto option = option_bytes();
    std::array<uint8_t, 202> copied{};
    require(memory.read(options - 1, copied) == cpu::CopyResult::ok &&
            copied.front() == 0xa5 && copied.back() == 0xa5 &&
            std::equal(option.begin(), option.end(), copied.begin() + 1), "wrong submixer option copy");

    const std::array<uint64_t, 9> context{
        guard, allocated ? workspace : queried ? 0 : sampler_workspace,
        queried ? 262u : 4278u, 0, 0, 0, 0, 0, guard};
    std::array<uint8_t, 72> bytes{};
    require(result.submixer_queried == queried && result.allocation == (allocated ? workspace : sampler_workspace) &&
            memory.read(ngs2_output - 8, bytes) == cpu::CopyResult::ok &&
            bytes == std::bit_cast<decltype(bytes)>(context), "wrong submixer workspace");
    const std::array<uint64_t, 7> handles{guard, 1, guard, 2, guard, created ? uint64_t{3} : guard, guard};
    std::array<uint8_t, 56> actual{};
    require(result.ngs2_handle == 1 && result.sampler_handle == 2 && result.submixer_handle.has_value() == created &&
            memory.read(ngs2_handle - 8, actual) == cpu::CopyResult::ok &&
            actual == std::bit_cast<decltype(actual)>(handles), "wrong submixer handle extent");

    if (returns(mode) >= 5) return verify_voice(mode, result, memory);
    require(!result.rack_info_returned && !result.voice_returns, "unexpected voice service return");
    if (created) {
        require(result.submixer_handle == 3 && result.exit.reason == cpu::Reason::service &&
                result.reason == "unresolved_call" && result.target == "M4LYATRhRUE#G#H" &&
                result.target_identity && result.target_identity->module == "libSceNgs2.prx" &&
                result.return_pc == 0x8024a5 && result.exit.trap_pc == lazy && regs.rip == lazy + 1 &&
                regs.rax == 0 && regs.rdi == 3 && regs.rsi == scratch + 0x600 && regs.rdx == 232,
                "wrong rack information boundary");
    } else if (allocated) {
        require(regs.rax == workspace && regs.rdi == 1 && regs.rsi == 8192 && regs.rdx == options &&
                regs.rcx == ngs2_output && regs.r8 == output && result.exit.trap_pc == rack_create_pc &&
                regs.rip == rack_create_pc + 1, "wrong submixer create frame");
        if (mode == Mode::wrong_submixer_options) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call",
                    "wrong submixer option rejection");
        } else {
            require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                    result.target == "cLV4aiT9JpA#G#H" && result.return_pc == 0x802475,
                    "wrong submixer create boundary");
        }
    } else if (queried) {
        require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                result.target == "gQX+4GDQjpM#D#E" && result.return_pc == 0x802435 &&
                result.exit.trap_pc == malloc_pc && regs.rip == malloc_pc + 1 && regs.rax == 0 &&
                regs.rdi == 262, "wrong submixer malloc boundary");
    } else {
        require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                result.target == "0eFLVCfWVds#G#H" && result.return_pc == 0x802405 &&
                result.exit.trap_pc == rack_query_pc && regs.rip == rack_query_pc + 1 &&
                regs.rax == options && regs.rdi == 8192 && regs.rsi == options && regs.rdx == ngs2_output,
                "wrong submixer query boundary");
    }
}
}

namespace reverb {
constexpr uint64_t output = scratch + 0x2b0, workspace = 0x50011270;
constexpr uint64_t voice = scratch + 0x720, command = scratch + 0x820;
constexpr std::array<uint32_t, 6> setup{24, 0x20010000, 2, 2, 0, 0};
constexpr uint64_t source = scratch + 0x900, params = scratch + 0x980, event = scratch + 0xa00;
constexpr uint64_t run_pc = first + 74;
constexpr std::array<uint32_t, 2> header{96, 0x20010001};

constexpr auto parameters() {
    std::array<uint8_t, 88> bytes{};
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(i + 1);
    return bytes;
}

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::reverb_query: return 1;
    case Mode::reverb_allocate: return 2;
    case Mode::reverb_create: return 3;
    case Mode::reverb_voice: return 4;
    case Mode::reverb_setup: return 5;
    case Mode::reverb_copy: return 6;
    case Mode::reverb_params:
    case Mode::bad_reverb_event: return 7;
    case Mode::reverb_run: return 8;
    default: return 0;
    }
}

void prepare(Mode mode, cpu::Engine& engine, std::vector<PlatformCall>& calls) {
    std::array<uint8_t, 24> guard;
    guard.fill(0xa5);
    engine.write(output - 8, guard);
    engine.write(voice - 8, guard);
    engine.write(command, std::bit_cast<decltype(guard)>(setup));
    calls.push_back({Service::rack_query, rack_query_pc, 0x802535, 0x7ffeff88, ngs2_output, 8193});
    if (mode == Mode::reverb_query) return;
    calls.push_back({Service::allocate, malloc_pc, 0x802565, 0x7ffeff88, 0, 0, 198});
    if (mode == Mode::reverb_allocate) return;
    calls.push_back({Service::rack_create, rack_create_pc, 0x8025a5, 0x7ffeff88, output, ngs2_output, 8193});
    if (mode == Mode::reverb_create) return;
    calls.push_back({Service::voice_handle, submixer::voice_pc, 0x8025d5, 0x7ffeff88, voice, 0});
    if (mode == Mode::reverb_voice) return;

    engine.write(source, parameters());
    std::array<uint8_t, 104> record;
    record.fill(0xa5);
    engine.write(params, record);
    engine.write(params, std::bit_cast<std::array<uint8_t, 8>>(header));
    calls.push_back({Service::voice_control, submixer::control_pc, 0x802605, 0x7ffeff88, command, 0x3000});
    if (mode == Mode::reverb_setup) return;
    calls.push_back({Service::copy, copy_pc, 0x802635, 0x7ffeff88, params + 8, source, 88});
    if (mode == Mode::reverb_copy) return;
    calls.push_back({Service::voice_control, submixer::control_pc, 0x802665, 0x7ffeff88, params, 0x3000});
    std::array<uint32_t, 4> play{2, 1024, 1, 0xa5a5a5a5};
    if (mode == Mode::bad_reverb_event) play[2] = 0;
    engine.write(event, std::bit_cast<std::array<uint8_t, 16>>(play));
    if (mode == Mode::reverb_params) return;
    engine.write(run_pc + 1, std::array<uint8_t, 1>{0xc3});
    calls.push_back({Service::voice_run, run_pc, 0x802695, 0x7ffeff88, event, 0x3000, 1});
}

void verify_control(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto& regs = result.exit.state;
    constexpr auto payload = parameters();
    constexpr auto id = std::bit_cast<std::array<uint8_t, 8>>(header);
    std::array<uint8_t, 104> expected, actual;
    expected.fill(0xa5);
    std::copy(id.begin(), id.end(), expected.begin());
    if (returns(mode) >= 6) std::copy(payload.begin(), payload.end(), expected.begin() + 8);
    require(memory.read(params, actual) == cpu::CopyResult::ok && expected == actual,
            "wrong reverb parameter payload or extent");
    if (mode == Mode::bad_reverb_event) {
        require(result.exit.reason == cpu::Reason::fault && result.reason == "unsupported_ngs2_voice_event" &&
                result.exit.trap_pc == run_pc && regs.rip == run_pc + 1 &&
                regs.rdi == 0x3000 && regs.rsi == event && regs.rdx == 1, "wrong reverb event rejection");
        return;
    }
    require(result.exit.reason == cpu::Reason::service && result.target_identity, "missing reverb service");
    if (mode == Mode::reverb_params) {
        require(result.reason == "unresolved_call" && result.target == "AbYvTOZ8Pts#G#H" &&
                result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x802695 &&
                result.exit.trap_pc == lazy && regs.rip == lazy + 1 && regs.rax == 0 &&
                regs.rdi == 0x3000 && regs.rsi == event && regs.rdx == 1, "wrong voice run boundary");
    } else if (mode == Mode::reverb_copy) {
        require(result.reason == "service_boundary" && result.target == "uu94irFOGpA#G#H" &&
                result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x802665 &&
                result.exit.trap_pc == submixer::control_pc && regs.rip == submixer::control_pc + 1 &&
                regs.rax == params + 8 && regs.rdi == 0x3000 && regs.rsi == params, "wrong parameter control boundary");
    } else {
        const bool playing = mode == Mode::reverb_run;
        require(result.reason == "service_boundary" && result.target == "Q3VBxCXhUHs#D#E" &&
                result.target_identity->module == "libc.prx" && result.return_pc == (playing ? 0x8026c5 : 0x802635) &&
                result.exit.trap_pc == copy_pc && regs.rip == copy_pc + 1 && regs.rax == 0 &&
                regs.rdi == (playing ? scratch + 0xc00 : params + 8) &&
                regs.rsi == (playing ? scratch + 0xb00 : source) && regs.rdx == (playing ? 184 : 88),
                "wrong reverb memcpy boundary");
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const bool allocated = returns(mode) >= 2, created = returns(mode) >= 3, found = returns(mode) >= 4;
    constexpr uint64_t guard = 0xa5a5a5a5a5a5a5a5ull;
    const std::array<uint64_t, 9> context{guard, allocated ? workspace : 0, 198, 0, 0, 0, 0, 0, guard};
    std::array<uint8_t, 72> bytes{};
    require(result.reverb_queried && result.allocation == (allocated ? workspace : submixer::workspace) &&
            memory.read(ngs2_output - 8, bytes) == cpu::CopyResult::ok &&
            bytes == std::bit_cast<decltype(bytes)>(context), "wrong reverb workspace");
    auto guarded = [&](uint64_t address, uint64_t value) {
        const std::array<uint64_t, 3> expected{guard, value, guard};
        std::array<uint8_t, 24> actual{};
        return memory.read(address - 8, actual) == cpu::CopyResult::ok &&
               actual == std::bit_cast<decltype(actual)>(expected);
    };
    require(result.ngs2_handle == 1 && result.sampler_handle == 2 && result.submixer_handle == 3 &&
            result.rack_info_returned && result.voice_returns == 5u + found &&
            result.voice_controls == 5u + (returns(mode) >= 5) + (returns(mode) >= 7) &&
            result.voice_playing == (mode == Mode::reverb_run) &&
            result.reverb_handle.has_value() == created && (!created || result.reverb_handle == 4) &&
            guarded(output, created ? 4 : guard) && guarded(voice, found ? 0x3000 : guard),
            "wrong reverb rack or voice handle");

    if (returns(mode) >= 5) return verify_control(mode, result, memory);
    const auto& regs = result.exit.state;
    auto boundary = [&](const char* target, uint64_t pc, uint64_t resume) {
        return result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
               result.target == target && result.target_identity &&
               result.target_identity->module == (pc == malloc_pc ? "libc.prx" : "libSceNgs2.prx") &&
               result.exit.trap_pc == pc && regs.rip == pc + 1 && result.return_pc == resume;
    };
    if (found) {
        std::array<uint8_t, 24> actual{};
        require(boundary("uu94irFOGpA#G#H", submixer::control_pc, 0x802605) && regs.rax == 0 &&
                regs.rdi == 0x3000 && regs.rsi == command && memory.read(command, actual) == cpu::CopyResult::ok &&
                actual == std::bit_cast<decltype(actual)>(setup), "wrong reverb voice setup boundary");
    } else if (created) {
        require(boundary("MwmHz8pAdAo#G#H", submixer::voice_pc, 0x8025d5) && regs.rax == 0 &&
                regs.rdi == 4 && regs.rsi == 0 && regs.rdx == voice, "wrong reverb voice lookup boundary");
    } else if (allocated) {
        require(boundary("cLV4aiT9JpA#G#H", rack_create_pc, 0x8025a5) && regs.rax == workspace &&
                regs.rdi == 1 && regs.rsi == 8193 && regs.rdx == 0 && regs.rcx == ngs2_output &&
                regs.r8 == output, "wrong reverb rack create boundary");
    } else {
        require(boundary("gQX+4GDQjpM#D#E", malloc_pc, 0x802565) && regs.rax == 0 && regs.rdi == 198,
                "wrong reverb malloc boundary");
    }
}
}

namespace mastering {
constexpr uint64_t source = scratch + 0xb00, options = scratch + 0xc00, route = scratch + 0xa20;
constexpr uint64_t output = scratch + 0x2c0, workspace = 0x50011340, voices = scratch + 0x740;

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::mastering_copy: return 1;
    case Mode::mastering_query: return 2;
    case Mode::mastering_allocate: return 3;
    case Mode::mastering_create: return 4;
    case Mode::mastering_voices: return 7;
    case Mode::first_route: return 8;
    case Mode::first_play: return 9;
    case Mode::all_routes: return 18;
    default: return 0;
    }
}

constexpr auto option_bytes() {
    std::array<uint8_t, 184> bytes{};
    bytes[0] = 184;
    bytes[77] = 2; // 512 samples
    bytes[80] = 3; // voices
    bytes[84] = 1;
    bytes[176] = bytes[180] = 8;
    return bytes;
}

void prepare(Mode mode, cpu::Engine& engine, std::vector<PlatformCall>& calls) {
    std::array<uint8_t, 186> guard;
    guard.fill(0xa5);
    engine.write(source, option_bytes());
    engine.write(options - 1, guard);
    engine.write(output - 8, std::span(guard).first(24));
    calls.push_back({Service::copy, copy_pc, 0x8026c5, 0x7ffeff88, options, source, 184});
    if (mode == Mode::mastering_copy) return;
    calls.push_back({Service::rack_query, rack_query_pc, 0x8026f5, 0x7ffeff88, ngs2_output, 12288, 0, options});
    if (mode == Mode::mastering_query) return;
    calls.push_back({Service::allocate, malloc_pc, 0x802725, 0x7ffeff88, 0, 0, 230});
    if (mode == Mode::mastering_allocate) return;
    calls.push_back({Service::rack_create, rack_create_pc, 0x802765, 0x7ffeff88, output, ngs2_output, 12288, options});
    if (mode == Mode::mastering_create) return;

    engine.write(voices - 8, std::span(guard).first(40));
    for (unsigned i = 0; i < 6; ++i)
        engine.write(route + i * 32, std::bit_cast<std::array<uint8_t, 24>>(std::array<uint32_t, 6>{24, 5}));
    constexpr std::array<uint32_t, 4> setup{16, 0x30000000, 2, 0};
    engine.write(scratch + 0xae0, std::bit_cast<std::array<uint8_t, 16>>(setup));
    for (unsigned i = 0; i < 3; ++i)
        calls.push_back({Service::voice_handle, submixer::voice_pc, 0x802795, 0x7ffeff88, voices + 8 * i, i});
    if (mode == Mode::mastering_voices) return;

    auto connect = [&](uint64_t resume, uint64_t producer, unsigned record) {
        calls.push_back({Service::voice_control, submixer::control_pc, resume, 0x7ffeff88,
                         route + 32 * record, producer});
    };
    auto play = [&](uint64_t resume, uint64_t producer) {
        calls.push_back({Service::voice_run, reverb::run_pc, resume, 0x7ffeff88, reverb::event, producer, 1});
    };
    connect(0x8027d5, 0x2000, 0);
    if (mode == Mode::first_route) return;
    play(0x802805, 0x2000);
    if (mode == Mode::first_play) return;
    connect(0x802835, 0x2001, 1);
    play(0x802865, 0x2001);
    connect(0x802895, 0x2002, 2);
    connect(0x8028c5, 0x3000, 3);
    play(0x8028f5, 0x2002);
    connect(0x802925, 0x2003, 4);
    play(0x802955, 0x2003);
    connect(0x802985, 0x2004, 5);
    play(0x8029b5, 0x2004);
}

void verify_voices(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    constexpr uint64_t guard = 0xa5a5a5a5a5a5a5a5ull;
    constexpr std::array<uint64_t, 5> handles{guard, 0x4000, 0x4001, 0x4002, guard};
    constexpr std::array<uint32_t, 6> targets{0x4000, 0x4000, 0x3000, 0x4000, 0x4002, 0x4001};
    std::array<uint8_t, 40> actual{};
    std::array<uint8_t, 24> bytes{};
    require(memory.read(voices - 8, actual) == cpu::CopyResult::ok &&
            actual == std::bit_cast<decltype(actual)>(handles), "wrong mastering voice handles");
    const unsigned written = mode == Mode::all_routes ? 6 : mode == Mode::first_play ? 2 : 1;
    for (unsigned i = 0; i < targets.size(); ++i) {
        const std::array<uint32_t, 6> command{24, 5, 0, 0, i < written ? targets[i] : 0u, 0};
        require(memory.read(route + 32 * i, bytes) == cpu::CopyResult::ok &&
                bytes == std::bit_cast<decltype(bytes)>(command), "wrong mastering route command");
    }
    const auto& regs = result.exit.state;
    if (mode == Mode::first_route) {
        require(result.target == "AbYvTOZ8Pts#G#H" && result.exit.trap_pc == reverb::run_pc &&
                result.return_pc == 0x802805 && regs.rax == 0 && regs.rdi == 0x2000 &&
                regs.rsi == reverb::event && regs.rdx == 1, "wrong submixer play boundary");
        return;
    }
    require(result.target == "uu94irFOGpA#G#H" && result.exit.trap_pc == submixer::control_pc &&
            regs.rax == 0, "wrong mastering control boundary");
    if (mode == Mode::all_routes) {
        constexpr std::array<uint32_t, 4> setup{16, 0x30000000, 2, 0};
        std::array<uint8_t, 16> record{};
        require(result.return_pc == 0x8029e5 && regs.rdi == 0x4000 && regs.rsi == scratch + 0xae0 &&
                memory.read(regs.rsi, record) == cpu::CopyResult::ok &&
                record == std::bit_cast<decltype(record)>(setup), "wrong mastering setup command");
    } else if (mode == Mode::first_play) {
        require(result.return_pc == 0x802835 && regs.rdi == 0x2001 && regs.rsi == route + 32,
                "wrong second route boundary");
    } else {
        require(result.return_pc == 0x8027d5 && regs.rdi == 0x2000 && regs.rsi == route,
                "wrong first route boundary");
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto& regs = result.exit.state;
    const bool queried = returns(mode) >= 2, allocated = returns(mode) >= 3, created = returns(mode) >= 4;
    constexpr uint64_t guard = 0xa5a5a5a5a5a5a5a5ull;
    constexpr auto option = option_bytes();
    std::array<uint8_t, 186> copied{};
    require(memory.read(options - 1, copied) == cpu::CopyResult::ok &&
            copied.front() == 0xa5 && copied.back() == 0xa5 &&
            std::equal(option.begin(), option.end(), copied.begin() + 1), "wrong mastering option copy");
    const std::array<uint64_t, 9> context{
        guard, allocated ? workspace : queried ? 0 : reverb::workspace,
        queried ? 230u : 198u, 0, 0, 0, 0, 0, guard};
    std::array<uint8_t, 72> bytes{};
    require(result.mastering_queried == queried && result.allocation == (allocated ? workspace : reverb::workspace) &&
            memory.read(ngs2_output - 8, bytes) == cpu::CopyResult::ok &&
            bytes == std::bit_cast<decltype(bytes)>(context), "wrong mastering workspace");
    const std::array<uint64_t, 3> handle{guard, created ? uint64_t{5} : guard, guard};
    std::array<uint8_t, 24> actual{};
    const unsigned routes = mode == Mode::all_routes ? 6 : returns(mode) >= 8 ? 1 : 0;
    const unsigned plays = mode == Mode::all_routes ? 5 : mode == Mode::first_play ? 1 : 0;
    require(result.reverb_handle == 4 && result.voice_playing && result.voice_controls == 7 + routes &&
            result.play_events == 1 + plays &&
            result.mastering_handle.has_value() == created && (!created || result.mastering_handle == 5) &&
            memory.read(output - 8, actual) == cpu::CopyResult::ok &&
            actual == std::bit_cast<decltype(actual)>(handle), "wrong mastering rack handle");
    const bool looked_up = returns(mode) >= 7;
    require(result.voice_returns == (looked_up ? 9u : 6u) && result.exit.reason == cpu::Reason::service &&
            result.reason == "service_boundary" && result.target_identity &&
            result.target_identity->module == (mode == Mode::mastering_query ? "libc.prx" : "libSceNgs2.prx") &&
            regs.rip == result.exit.trap_pc + 1, "wrong mastering boundary");
    if (looked_up) return verify_voices(mode, result, memory);
    if (created) {
        require(result.target == "MwmHz8pAdAo#G#H" && result.exit.trap_pc == submixer::voice_pc &&
                result.return_pc == 0x802795 && regs.rax == 0 && regs.rdi == 5 && regs.rsi == 0 &&
                regs.rdx == voices, "wrong mastering voice lookup");
    } else if (allocated) {
        require(result.target == "cLV4aiT9JpA#G#H" && result.exit.trap_pc == rack_create_pc &&
                result.return_pc == 0x802765 && regs.rax == workspace && regs.rdi == 1 && regs.rsi == 12288 &&
                regs.rdx == options && regs.rcx == ngs2_output && regs.r8 == output, "wrong mastering rack create");
    } else if (queried) {
        require(result.target == "gQX+4GDQjpM#D#E" && result.exit.trap_pc == malloc_pc &&
                result.return_pc == 0x802725 && regs.rax == 0 && regs.rdi == 230, "wrong mastering allocation");
    } else {
        require(result.target == "0eFLVCfWVds#G#H" && result.exit.trap_pc == rack_query_pc &&
                result.return_pc == 0x8026f5 && regs.rax == options && regs.rdi == 12288 &&
                regs.rsi == options && regs.rdx == ngs2_output, "wrong mastering query");
    }
}
}

namespace outputs {
constexpr uint64_t stereo = scratch + 0xae0, mono = scratch + 0xaf0;
constexpr uint64_t assignment = scratch + 0xd00, attribute = scratch + 0xe00;

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::first_master_setup: return 1;
    case Mode::master_setups: return 3;
    case Mode::first_output: return 4;
    case Mode::first_master_play: return 5;
    case Mode::all_outputs: return 9;
    default: return 0;
    }
}

void prepare(Mode mode, cpu::Engine& engine, std::vector<PlatformCall>& calls) {
    constexpr std::array<uint32_t, 4> mono_setup{16, 0x30000000, 1, 0};
    constexpr std::array<uint32_t, 4> select{16, 0x30000005, 0xffffffff, 0};
    engine.write(mono, std::bit_cast<std::array<uint8_t, 16>>(mono_setup));
    for (unsigned i = 0; i < 3; ++i) {
        engine.write(assignment + 16 * i, std::bit_cast<std::array<uint8_t, 16>>(select));
        if (i < returns(mode))
            calls.push_back({Service::voice_control, submixer::control_pc, 0x8029e5, 0x7ffeff88,
                             i == 1 ? mono : stereo, 0x4000 + i});
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (returns(mode) <= 3 + 2 * i) break;
        calls.push_back({Service::voice_control, submixer::control_pc, 0x802a25, 0x7ffeff88,
                         assignment + 16 * i, 0x4000 + i});
        if (returns(mode) <= 4 + 2 * i) break;
        calls.push_back({Service::voice_run, reverb::run_pc, 0x802a55, 0x7ffeff88, reverb::event, 0x4000 + i, 1});
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto plays = mode == Mode::all_outputs ? 3u : mode == Mode::first_master_play ? 1u : 0u;
    require(result.mastering_handle == 5 && result.voice_returns == 9 &&
            result.voice_controls == 13 + returns(mode) - plays && result.play_events == 6 + plays &&
            result.voice_playing, "wrong mastering control or play counts");
    const auto written = mode == Mode::first_master_setup ? 0u : std::min(3u, plays + 1);
    for (unsigned i = 0; i < 3; ++i) {
        const std::array<uint32_t, 4> expected{16, 0x30000005, i < written ? i : 0xffffffff, 0};
        std::array<uint8_t, 16> bytes{};
        require(memory.read(assignment + i * 16, bytes) == cpu::CopyResult::ok &&
                bytes == std::bit_cast<decltype(bytes)>(expected), "wrong mastering output index");
    }
    const auto& regs = result.exit.state;
    require(result.exit.reason == cpu::Reason::service && result.target_identity &&
            regs.rip == result.exit.trap_pc + 1 && regs.rax == 0, "wrong mastering service return");
    if (mode == Mode::all_outputs) {
        require(result.reason == "unresolved_call" && result.target == "nsYoNRywwNg#C#D" &&
                result.target_identity->module == "libkernel.prx" && result.exit.trap_pc == lazy &&
                result.return_pc == 0x802a85 && regs.rdi == attribute, "wrong pthread attr boundary");
        return;
    }
    require(result.reason == "service_boundary" && result.target_identity->module == "libSceNgs2.prx",
            "wrong mastering provider");
    if (mode == Mode::first_output) {
        require(result.target == "AbYvTOZ8Pts#G#H" && result.exit.trap_pc == reverb::run_pc &&
                result.return_pc == 0x802a55 && regs.rdi == 0x4000 && regs.rsi == reverb::event &&
                regs.rdx == 1, "wrong mastering play boundary");
    } else {
        require(result.target == "uu94irFOGpA#G#H" && result.exit.trap_pc == submixer::control_pc,
                "wrong mastering voice control");
        if (mode == Mode::first_master_setup) {
            require(result.return_pc == 0x8029e5 && regs.rdi == 0x4001 && regs.rsi == mono,
                    "wrong mono mastering setup");
        } else {
            require(result.return_pc == 0x802a25 && regs.rdi == 0x4000 + plays &&
                    regs.rsi == assignment + 16 * plays, "wrong mastering output boundary");
        }
    }
}
}

namespace threading {
constexpr uint64_t slot = outputs::attribute, thread = scratch + 0xe10, name = scratch + 0xe40;
constexpr uint64_t entry = 0x802a78, zero_target = scratch + 0xe80;
constexpr std::array<PlatformCall, 4> calls{{
    {Service::attr_init, first + 76, 0x802a85, 0x7ffeff88, slot},
    {Service::attr_stack, first + 78, 0x802ab5, 0x7ffeff88, slot, 0, 262144},
    {Service::thread_create, first + 80, 0x802af5, 0x7ffeff88, thread, slot, entry, name},
    {Service::attr_destroy, first + 82, 0x802b25, 0x7ffeff88, slot},
}};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::attr_init: return 1;
    case Mode::attr_stack: return 2;
    case Mode::thread_create: return 3;
    case Mode::attr_destroy: return 4;
    default: return 0;
    }
}

void bind_services(unsigned count, loader::NativeDependency& kernel) {
    constexpr std::array ids{"nsYoNRywwNg", "UTXzJbWhhTE", "6UgtwV+0zb4", "62KCwEMmzcM"};
    for (unsigned i = 0; i < count; ++i)
        kernel.exports.push_back({ids[i], loader::SymbolKind::function, calls[i].trap_pc});
}

void prepare(unsigned count, cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    std::array<uint8_t, 112> guard;
    guard.fill(0xa5);
    engine.write(slot - 8, std::span(guard).first(48));
    engine.write(name, std::array<uint8_t, 7>{'w','o','r','k','e','r',0});
    engine.write(zero_target, guard);
    for (unsigned i = 0; i < count; ++i) {
        engine.write(calls[i].trap_pc + 1, std::array<uint8_t, 1>{0xc3});
        sites.push_back(calls[i]);
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    constexpr uint64_t guard = 0xa5a5a5a5a5a5a5a5ull;
    constexpr uint32_t eagain = 0x80020023;
    const bool attempted = returns(mode) >= 3, destroyed = mode == Mode::attr_destroy;
    // Both sides of the attribute and the unused thread output stay guarded.
    // The guest stores only the four-byte create status before destroying the attribute.
    const std::array<uint64_t, 6> expected{guard, destroyed ? 0u : 1u, guard, guard, guard,
                                           attempted ? 0xa5a5a5a500000000ull | eagain : guard};
    std::array<uint8_t, 48> actual{};
    require(result.thread_status.has_value() == attempted && (!attempted || result.thread_status == eagain) &&
            memory.read(slot - 8, actual) == cpu::CopyResult::ok &&
            actual == std::bit_cast<decltype(actual)>(expected), "wrong thread status or output extent");
    const auto& regs = result.exit.state;
    require(result.voice_returns == 9 && result.voice_controls == 19 && result.play_events == 9 &&
            result.exit.reason == cpu::Reason::service && result.target_identity &&
            regs.rip == result.exit.trap_pc + 1, "wrong thread service frame");
    if (destroyed) {
        std::array<uint8_t, 112> destination{};
        require(result.reason == "service_boundary" && result.target == "8zTFvBIAIN8#D#E" &&
                result.target_identity->module == "libc.prx" && result.exit.trap_pc == fill_pc &&
                result.return_pc == 0x802b55 && regs.rax == 0 && regs.rdi == zero_target &&
                regs.rsi == 0 && regs.rdx == 112 && memory.read(zero_target, destination) == cpu::CopyResult::ok &&
                std::ranges::all_of(destination, [](auto b) { return b == 0xa5; }), "wrong post-thread memset");
        return;
    }
    require(result.reason == "unresolved_call" && result.target_identity->module == "libkernel.prx" &&
            result.exit.trap_pc == lazy, "wrong deferred kernel boundary");
    if (mode == Mode::attr_init) {
        require(result.target == "UTXzJbWhhTE#C#D" && result.return_pc == 0x802ab5 &&
                regs.rax == 0 && regs.rdi == slot && regs.rsi == 262144, "wrong stack request");
    } else if (mode == Mode::attr_stack) {
        require(result.target == "6UgtwV+0zb4#C#D" && result.return_pc == 0x802af5 &&
                regs.rax == 0 && regs.rdi == thread && regs.rsi == slot && regs.rdx == entry &&
                regs.rcx == 0 && regs.r8 == name, "wrong create arguments");
    } else {
        require(result.target == "62KCwEMmzcM#C#D" && result.return_pc == 0x802b25 &&
                regs.rax == eagain && regs.rdi == slot, "wrong attribute destroy boundary");
    }
}
}

namespace records {
constexpr uint64_t strlcpy_pc = first + 84;
constexpr uint64_t source = scratch + 0xd80, record = threading::zero_target, second = scratch + 0xf00;
constexpr uint64_t destination = scratch + 0xf40, label = scratch + 0xf80;
constexpr std::array<uint8_t, 8> text{'f','i','x','t','u','r','e',0};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::record_fill: return 1;
    case Mode::record_copy: return 2;
    case Mode::second_fill: return 3;
    case Mode::strlcpy: return 4;
    default: return 0;
    }
}

void prepare(Mode mode, cpu::Engine& engine, std::vector<PlatformCall>& calls) {
    std::array<uint8_t, 112> data;
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i + 1);
    engine.write(source, data);
    std::array<uint8_t, 240> guard;
    guard.fill(0xa5);
    engine.write(record - 8, guard);
    engine.write(label, text);
    calls.push_back({Service::fill, fill_pc, 0x802b55, 0x7ffeff88, record, 0, 112});
    if (mode == Mode::record_fill) return;
    calls.push_back({Service::copy, copy_pc, 0x802b85, 0x7ffeff88, record, source, 112});
    if (mode == Mode::record_copy) return;
    calls.push_back({Service::fill, fill_pc, 0x802bb5, 0x7ffeff88, second, 0, 32});
    if (mode == Mode::second_fill) return;
    engine.write(strlcpy_pc + 1, std::array<uint8_t, 1>{0xc3});
    calls.push_back({Service::strlcpy, strlcpy_pc, 0x802be5, 0x7ffeff88, destination, label, 32});
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    std::array<uint8_t, 240> expected, actual{};
    expected.fill(0xa5);
    for (unsigned i = 0; i < 112; ++i)
        expected[8 + i] = mode == Mode::record_fill ? 0 : static_cast<uint8_t>(i + 1);
    if (returns(mode) >= 3) std::fill_n(expected.begin() + 136, 32, 0);
    if (mode == Mode::strlcpy) std::copy(text.begin(), text.end(), expected.begin() + 200);
    require(memory.read(record - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong post-thread memory contents or write extent");
    const auto& regs = result.exit.state;
    require(result.thread_status == 0x80020023u && result.exit.reason == cpu::Reason::service &&
            result.target_identity && regs.rip == result.exit.trap_pc + 1, "wrong post-thread service frame");
    if (mode == Mode::strlcpy) {
        require(result.reason == "service_boundary" && result.target == "g8cM39EUZ6o#I#J" &&
                result.target_identity->module == "libSceSysmodule.prx" && result.exit.trap_pc == sysmodule_pc &&
                result.return_pc == 0x802c25 && regs.rax == 7 && regs.rdi == 160,
                "wrong Sysmodule load after strlcpy");
        return;
    }
    require(result.target_identity->module == "libc.prx", "wrong post-thread libc provider");
    if (mode == Mode::record_fill) {
        require(result.reason == "service_boundary" && result.target == "Q3VBxCXhUHs#D#E" &&
                result.exit.trap_pc == copy_pc && result.return_pc == 0x802b85 && regs.rax == record &&
                regs.rdi == record && regs.rsi == source && regs.rdx == 112, "wrong record copy boundary");
    } else if (mode == Mode::record_copy) {
        require(result.reason == "service_boundary" && result.target == "8zTFvBIAIN8#D#E" &&
                result.exit.trap_pc == fill_pc && result.return_pc == 0x802bb5 && regs.rax == record &&
                regs.rdi == second && regs.rsi == 0 && regs.rdx == 32, "wrong second memset boundary");
    } else {
        require(result.reason == "unresolved_call" && result.target == "SfQIZcqvvms#D#E" &&
                result.exit.trap_pc == lazy && result.return_pc == 0x802be5 && regs.rax == second &&
                regs.rdi == destination && regs.rsi == label && regs.rdx == 32, "wrong strlcpy boundary");
    }
}
}

namespace dialogs {
constexpr uint64_t second_user = scratch + 0xfa0, destination = scratch + 0x1100;
constexpr std::array<PlatformCall, 5> calls{{
    {Service::sysmodule, sysmodule_pc, 0x802c25, 0x7ffeff88, 160},
    {Service::initial_user, initial_user_pc, 0x802c45, 0x7ffeff88, second_user},
    {Service::save_data, first + 86, 0x802c75, 0x7ffeff88, 0},
    {Service::common_dialog, first + 88, 0x802c95, 0x7ffeff88, 0},
    {Service::save_dialog, first + 90, 0x802cb5, 0x7ffeff88, 0},
}};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::dialog_load: return 1;
    case Mode::second_user: return 2;
    case Mode::save_data: return 3;
    case Mode::common_dialog: return 4;
    case Mode::save_dialog: return 5;
    default: return 0;
    }
}

void add_dependencies(loader::LinkOptions& options, unsigned count) {
    auto add = [&](unsigned index, const char* dependency, const char* module, const char* library,
                   const char* nid) {
        loader::NativeDependency dep{dependency, module, library, 0x101, 1, 0x209,
                                     loader::NativeStartup::stateless, {}};
        if (count > index) dep.exports.push_back({nid, loader::SymbolKind::function, calls[index].trap_pc});
        options.native_dependencies.push_back(std::move(dep));
    };
    add(2, "libSceSaveData.native.prx", "libSceSaveData_native", "libSceSaveData_native", "TywrFKCoLGY");
    add(3, "libSceCommonDialog.prx", "libSceCommonDialog", "libSceCommonDialog", "uoUpLGNkygk");
    add(4, "libSceSaveDataDialog.native.prx", "libSceSaveDataDialog", "libSceSaveDataDialog.native", "s9e3+YpRnzw");
}

void prepare(unsigned count, cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    std::array<uint8_t, 72> guard;
    guard.fill(0xa5);
    engine.write(second_user - 8, guard);
    for (unsigned i = 0; i < count; ++i) {
        if (i >= 2) engine.write(calls[i].trap_pc + 1, std::array<uint8_t, 1>{0xc3});
        sites.push_back(calls[i]);
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto count = returns(mode);
    std::array<uint8_t, 72> expected, actual{};
    expected.fill(0xa5);
    if (count >= 2) {
        std::fill_n(expected.begin() + 8, 4, 0);
        expected[8] = 1;
    }
    require(result.save_dialog_loaded && result.initial_user == 1 &&
            result.save_data_initialized == (count >= 3) && result.common_initialized == (count >= 4) &&
            result.save_dialog_initialized == (count >= 5) &&
            memory.read(second_user - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong dialog state or repeated user lookup extent");
    const auto& regs = result.exit.state;
    require(result.exit.reason == cpu::Reason::service && result.target_identity &&
            regs.rip == result.exit.trap_pc + 1 && regs.rax == 0, "wrong save service frame");
    if (mode == Mode::dialog_load) {
        require(result.reason == "service_boundary" && result.target == "CdWp0oHWGr0#E#F" &&
                result.target_identity->module == "libSceUserService.prx" && result.exit.trap_pc == initial_user_pc &&
                result.return_pc == 0x802c45 && regs.rdi == second_user, "wrong repeated initial user call");
    } else if (mode == Mode::save_dialog) {
        require(result.reason == "service_boundary" && result.target == "8zTFvBIAIN8#D#E" &&
                result.target_identity->module == "libc.prx" && result.exit.trap_pc == fill_pc &&
                result.return_pc == 0x802cd5 && regs.rdi == destination && regs.rsi == 0 && regs.rdx == 80,
                "wrong mount record memset after SaveDataDialog");
    } else {
        constexpr std::array nids{"TywrFKCoLGY#N#O", "uoUpLGNkygk#O#P", "s9e3+YpRnzw#P#Q"};
        constexpr std::array modules{"libSceSaveData.native.prx", "libSceCommonDialog.prx",
                                     "libSceSaveDataDialog.native.prx"};
        require(result.reason == "unresolved_call" && result.exit.trap_pc == lazy &&
                result.return_pc == calls[count].return_pc && result.target == nids[count - 2] &&
                result.target_identity->module == modules[count - 2] &&
                (mode != Mode::second_user || regs.rdi == 0), "wrong deferred save service");
    }
}
}

namespace saves {
constexpr uint64_t input = dialogs::destination, point = scratch + 0x1200, format = scratch + 0x1280;
constexpr uint64_t path = scratch + 0x1300, stat_output = scratch + 0x1400, next = scratch + 0x1500;
constexpr std::array<PlatformCall, 5> calls{{
    {Service::fill, fill_pc, 0x802cd5, 0x7ffeff88, input, 0, 80},
    {Service::save_mount, first + 92, 0x802d45, 0x7ffeff88, point, input},
    {Service::format, first + 94, 0x802d85, 0x7ffeff88, path, format, 64, point},
    {Service::save_stat, first + 96, 0x802db5, 0x7ffeff88, stat_output, path},
    {Service::save_unmount, first + 98, 0x802de5, 0x7ffeff88, point},
}};
constexpr std::array names{"ZP4e7rlzOUk", "eLdDw6l0-bU", "eV9wAD2riIA", "uW4vfTwMQVo"};
constexpr std::array modules{"libSceSaveData.native.prx", "libc.prx", "libkernel.prx", "libSceSaveData.native.prx"};
constexpr std::array suffixes{"#N#O", "#D#E", "#C#D", "#N#O"};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::mount_fill: return 1;
    case Mode::save_mount: return 2;
    case Mode::format_path: return 3;
    case Mode::save_stat: return 4;
    case Mode::save_unmount: return 5;
    default: return 0;
    }
}

void bind_services(unsigned count, loader::LinkOptions& options) {
    for (unsigned i = 1; i < count; ++i) {
        auto& deps = options.native_dependencies;
        auto it = std::find_if(deps.begin(), deps.end(), [&](const auto& dep) {
            return dep.dependency == modules[i - 1];
        });
        require(it != deps.end(), "missing save fixture provider");
        it->exports.push_back({names[i - 1], loader::SymbolKind::function, calls[i].trap_pc});
    }
}

constexpr auto initial_bytes() {
    std::array<uint8_t, next + 40 - (input - 8)> bytes;
    bytes.fill(0xa5);
    constexpr std::array<uint8_t, 6> pattern{'%', 's', '/', '%', 's', 0};
    std::copy(pattern.begin(), pattern.end(), bytes.begin() + (format - input + 8));
    bytes[point - input + 8] = 0; // empty mount point, all other output bytes guarded
    return bytes;
}

void prepare(unsigned count, cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    engine.write(input - 8, initial_bytes());
    for (unsigned i = 0; i < count; ++i) {
        if (i) engine.write(calls[i].trap_pc + 1, std::array<uint8_t, 1>{0xc3});
        sites.push_back(calls[i]);
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    auto expected = initial_bytes();
    constexpr std::array<uint64_t, 10> fields{1, records::destination, 48, 0, 1, UINT32_MAX, 0, 0, 0, 0};
    constexpr auto request = std::bit_cast<std::array<uint8_t, 80>>(fields);
    std::copy(request.begin(), request.end(), expected.begin() + 8);
    if (returns(mode) >= 3) {
        constexpr std::array<uint8_t, 9> formatted{'/', 'f', 'i', 'x', 't', 'u', 'r', 'e', 0};
        std::copy(formatted.begin(), formatted.end(), expected.begin() + (path - input + 8));
    }
    decltype(expected) actual{};
    require(result.save_dialog_initialized && memory.read(input - 8, actual) == cpu::CopyResult::ok &&
            expected == actual, "incorrect mount request, formatted path or unexpected guest write");
    const auto& regs = result.exit.state;
    require(result.exit.reason == cpu::Reason::service && result.target_identity &&
            regs.rip == result.exit.trap_pc + 1, "wrong save filesystem service frame");
    if (mode == Mode::save_unmount) {
        require(result.reason == "service_boundary" && result.target == "g8cM39EUZ6o#I#J" &&
                result.target_identity->module == "libSceSysmodule.prx" && result.exit.trap_pc == sysmodule_pc &&
                result.return_pc == 0x802e15 && regs.rax == 0x809f0004 && regs.rdi == 261,
                "wrong UDS module load after missing save");
        return;
    }
    const auto index = returns(mode) - 1;
    require(result.reason == "unresolved_call" && result.target == std::string(names[index]) + suffixes[index] &&
            result.target_identity->module == modules[index] && result.exit.trap_pc == lazy &&
            result.return_pc == calls[index + 1].return_pc, "wrong deferred save call");
    if (mode == Mode::mount_fill)
        require(regs.rax == input && regs.rdi == input && regs.rsi == point, "wrong mount input");
    else if (mode == Mode::save_mount)
        require(regs.rax == 0 && regs.rdi == path && regs.rsi == 64 && regs.rdx == format &&
                regs.rcx == point && regs.r8 == records::destination, "wrong snprintf arguments");
    else if (mode == Mode::format_path)
        require(regs.rax == 8 && regs.rdi == path && regs.rsi == stat_output, "wrong stat arguments");
    else
        require(regs.rax == 0x80020002 && regs.rdi == 0 && regs.rsi == point, "wrong unmount arguments");
}
}

namespace uds {
constexpr uint64_t config = saves::next, user = scratch + 0x1520, context = scratch + 0x1530;
constexpr uint64_t handle_output = scratch + 0x1540, next = scratch + 0x1560;
constexpr std::array<PlatformCall, 7> calls{{
    {Service::sysmodule, sysmodule_pc, 0x802e15, 0x7ffeff88, 261},
    {Service::fill, fill_pc, 0x802e35, 0x7ffeff88, config, 0, 16},
    {Service::uds_initialize, first + 100, 0x802e65, 0x7ffeff88, config},
    {Service::initial_user, initial_user_pc, 0x802e85, 0x7ffeff88, user},
    {Service::uds_context, first + 102, 0x802eb5, 0x7ffeff88, context},
    {Service::uds_handle, first + 104, 0x802ed5, 0x7ffeff88, handle_output},
    {Service::uds_register, first + 106, 0x802f05, 0x7ffeff88, 0},
}};
constexpr std::array<const char*, 7> names{nullptr, nullptr, "sjaobBgqeB4", nullptr,
                                           "5zBnau1uIEo", "hT0IAEvN+M0", "tpFJ8LIKvPw"};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::uds_load: return 1;
    case Mode::uds_fill: return 2;
    case Mode::uds_init: return 3;
    case Mode::uds_user: return 4;
    case Mode::uds_context: return 5;
    case Mode::uds_handle: return 6;
    case Mode::uds_register: return 7;
    default: return 0;
    }
}

void add_dependency(unsigned count, loader::LinkOptions& options) {
    loader::NativeDependency dep{"libSceNpUniversalDataSystem.prx", "libSceNpUniversalDataSystem",
                                 "libSceNpUniversalDataSystem", 0x101, 1, 0x209,
                                 loader::NativeStartup::stateless, {}};
    for (unsigned i = 0; i < count; ++i)
        if (names[i]) dep.exports.push_back({names[i], loader::SymbolKind::function, calls[i].trap_pc});
    options.native_dependencies.push_back(std::move(dep));
}

void prepare(unsigned count, cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    std::array<uint8_t, 144> guard;
    guard.fill(0xa5);
    engine.write(config - 8, guard);
    for (unsigned i = 0; i < count; ++i) {
        if (names[i]) engine.write(calls[i].trap_pc + 1, std::array<uint8_t, 1>{0xc3});
        sites.push_back(calls[i]);
    }
}

void verify(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto count = returns(mode);
    std::array<uint8_t, 144> expected, actual{};
    expected.fill(0xa5);
    if (count >= 2) {
        constexpr auto fields = std::bit_cast<std::array<uint8_t, 16>>(std::array<uint64_t, 2>{16, 16384});
        std::copy(fields.begin(), fields.end(), expected.begin() + 8);
    }
    for (unsigned i = 3; i < count && i < 6; ++i) {
        auto offset = calls[i].output - config + 8;
        std::fill_n(expected.begin() + offset, 4, 0);
        expected[offset] = 1;
    }
    require(result.save_dialog_initialized && result.uds_registered == (mode == Mode::uds_register) &&
            memory.read(config - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong UDS setup, ID write extent or registration state");
    const auto& regs = result.exit.state;
    require(result.exit.reason == cpu::Reason::service && result.target_identity &&
            regs.rip == result.exit.trap_pc + 1 && regs.rax == (mode == Mode::uds_fill ? config : 0),
            "wrong UDS return status or service frame");
    if (mode == Mode::uds_load || mode == Mode::uds_register) {
        const bool final = mode == Mode::uds_register;
        require(result.reason == "service_boundary" && result.target == "8zTFvBIAIN8#D#E" &&
                result.target_identity->module == "libc.prx" && result.exit.trap_pc == fill_pc &&
                result.return_pc == (final ? 0x802f25 : 0x802e35) && regs.rdi == (final ? next : config) &&
                regs.rsi == 0 && regs.rdx == (final ? 128u : 16u), "wrong UDS memset boundary");
    } else if (mode == Mode::uds_init) {
        require(result.reason == "service_boundary" && result.target == "CdWp0oHWGr0#E#F" &&
                result.target_identity->module == "libSceUserService.prx" && result.exit.trap_pc == initial_user_pc &&
                result.return_pc == 0x802e85 && regs.rdi == user, "wrong UDS user lookup");
    } else {
        require(result.reason == "unresolved_call" && result.target == std::string(names[count]) + "#F#G" &&
                result.target_identity->module == "libSceNpUniversalDataSystem.prx" &&
                result.exit.trap_pc == lazy && result.return_pc == calls[count].return_pc, "wrong UDS boundary");
        if (mode == Mode::uds_fill) require(regs.rdi == config, "wrong UDS parameter address");
        if (mode == Mode::uds_user)
            require(regs.rdi == context && regs.rsi == 1 && !regs.rdx && !regs.rcx, "wrong UDS context arguments");
        if (mode == Mode::uds_context) require(regs.rdi == handle_output, "wrong UDS handle output");
        if (mode == Mode::uds_handle)
            require(regs.rdi == 1 && regs.rsi == 1 && !regs.rdx, "wrong UDS register arguments");
    }
}
}

namespace direct {
constexpr uint64_t physical = scratch + 0x1780, format = scratch + 0x17a0, label = scratch + 0x17c0;
constexpr uint64_t output = scratch + 0x17f0, next = scratch + 0x1800, base = 0x52000000;
constexpr uint64_t size = 4194304, alignment = 65536;
constexpr char pattern[] = "fixture%d_%zuKB", name[] = "fixture0_4096KB";
constexpr uint64_t driver_output = scratch + 0x1a00, driver_tail = 0x803280;
constexpr uint64_t length_output = scratch + 0x1a20, length_tail = 0x8032d0;
constexpr uint64_t second_physical = scratch + 0x1a40, second_label = scratch + 0x1a60;
constexpr uint64_t second_output = scratch + 0x1a90, second_base = 0x52400000, second_size = 65536;
constexpr char second_name[] = "fixture1_64KB";
constexpr uint64_t surface = scratch + 0x1ac0, surface_size = 848;
constexpr uint64_t nested_rsp = 0x7ffeff88 - 0x800, nested_surface = nested_rsp + 24;
constexpr uint64_t third_physical = scratch + 0x1e30, third_label = scratch + 0x1e50;
constexpr uint64_t third_output = scratch + 0x1e80, third_base = 0x52410000, third_size = 510 * alignment;
constexpr char third_name[] = "fixture2_32640KB";
constexpr uint64_t fourth_physical = scratch + 0x1ec0, fourth_label = scratch + 0x1ee0;
constexpr uint64_t fourth_output = scratch + 0x1f10, fourth_base = 0x543f0000;
constexpr char fourth_name[] = "fixture3_32640KB";
constexpr uint64_t attribute = scratch + 0x1f60, attribute_rsp = 0x7ffeff78;
constexpr uint64_t guard_start = scratch + 0x1e88;
constexpr uint64_t descriptors = scratch + 0x1fb8, attribute_pc = first + 130;
using SurfaceGuards = std::array<uint8_t, descriptors + 64 + 8 - guard_start>;
constexpr uint64_t buffers_pc = first + 132, bad_group = scratch + 0x1e20;
constexpr uint64_t extra = scratch + 0x2000, fifth_label = extra + 0x10, fifth_output = extra + 0x40;
constexpr uint64_t fifth_base = 0x563d0000, fifth_size = 2490368;
constexpr char fifth_name[] = "fixture4_2432KB";
constexpr uint64_t sixth_label = extra + 0x140, sixth_output = extra + 0x170;
constexpr uint64_t sixth_base = 0x56630000, sixth_size = 65536;
constexpr char sixth_name[] = "fixture5_64KB";
constexpr uint64_t payload = extra + 0x200, staging = extra + 0x300;
constexpr auto copy_bytes = [] {
    std::array<uint8_t, 192> data{};
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i + 1);
    return data;
}();
constexpr uint64_t compare_pc = first + 134, strings = extra + 0x500;
// Crossing the sign bit distinguishes unsigned byte order. The last
// string differs from the first only after the terminating zero.
constexpr std::array<uint8_t, 12> comparison_data{
    'x', 0x01, 0, 0x42, 'x', 0xff, 0, 0x42, 'x', 0x01, 0, 0x19};
constexpr uint64_t shader_output = extra + 0x5e0, shader_thunk = 0x803e50;
constexpr uint64_t header_label = extra + 0x540, header_slot = extra + 0x570, header_source = extra + 0x600;
constexpr uint64_t code_label = extra + 0x590, code_slot = extra + 0x5c0, code_source = extra + 0x800;
constexpr uint64_t shader_header = 0x56640000, shader_code = 0x56650000;
constexpr uint64_t shader_pc = first + 136, shader_owner = extra + 0x5f0;
// Invented pixel shader metadata. Source references are field-relative,
// while the expected in-place image contains absolute guest addresses.
constexpr auto shader_image(bool relocated) {
    std::array<uint8_t, 376> bytes{};
    auto put = [&](size_t at, auto value) {
        const auto field = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        std::copy(field.begin(), field.end(), bytes.begin() + at);
    };
    auto reference = [&](size_t field, uint64_t target) {
        put(field, relocated ? shader_header + target : target - field);
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    reference(8, 96);
    if (relocated) put(16, shader_code);
    reference(24, 160);
    reference(32, 168);
    reference(40, 184);
    reference(48, 232);
    reference(56, 236);
    put(64, 376u);
    put(68, 800u);
    put(80, 1u);
    bytes[86] = 1;
    bytes[88] = 48;
    bytes[90] = 1;
    bytes[91] = 1;
    bytes[92] = 2;
    reference(96, 240);
    reference(104, 244);
    reference(128, 376);
    bytes[140] = 2;
    bytes[142] = 1;
    put(160, 0x2au);
    put(168, 8u);
    put(172, relocated ? 0x00566502u : 2u); // Entry at code + 512.
    put(176, 9u);
    put(180, 0x12340000u);
    bytes.back() = 0x57;
    return bytes;
}

// Independent opaque bytes. The fixture never executes shader code.
template<size_t N>
constexpr auto generated_bytes(unsigned seed) {
    std::array<uint8_t, N> bytes{};
    for (size_t i = 0; i < N; ++i) bytes[i] = static_cast<uint8_t>(1 + (seed + i * 37) % 255);
    return bytes;
}
constexpr auto header_data = shader_image(false);
constexpr auto code_data = generated_bytes<800>(108);
constexpr PlatformCall create_shader{Service::shader, shader_pc, 0x803e35, attribute_rsp,
                                     shader_output, shader_header, shader_code, shader_thunk};
constexpr uint64_t post_label = extra + 0xbc0, post_output = extra + 0xbf0, post_base = 0x56660000;
constexpr uint64_t small_record = extra + 0xb60, large_record = extra + 0xc40;
constexpr char post_name[] = "fixture8_64KB";
constexpr uint64_t frequency_pc = first + 138, status_output = extra + 0xd80;
constexpr uint64_t status_pc = first + 140, byte_record = extra + 0xe20;
constexpr PlatformCall status_call{Service::system_status, status_pc, 0x8040a5, attribute_rsp, status_output};
constexpr PlatformCall byte_fill{Service::fill, fill_pc, 0x8040e5, attribute_rsp, byte_record, 255, 64};
constexpr uint64_t new_pc = first + 150, new_slot = extra + 0xe70, thread_pad = extra + 0xe80;
constexpr uint64_t construct_pc = first + 152, thread_output = extra + 0xec0;
constexpr uint64_t thread_vtable = 0x804900, child_entry = 0x804920;
constexpr uint64_t launch_pc = first + 154, child_fs = 0x68000000, child_stack = 0x68002000;
constexpr uint64_t child_rsp = 0x68042000 - 8, release_rsp = child_rsp - 16, release_return = 0x804945;
constexpr uint64_t parent_marker = extra + 0xed0, release_pc = first + 156;
constexpr uint64_t child_self = thread_pad + 88, destroy_pc = first + 158;
constexpr PlatformCall construct_call{Service::thread_pad_construct, construct_pc, 0x804135, attribute_rsp, thread_pad};
constexpr PlatformCall launch_call{Service::thread_pad_launch, launch_pc, 0x804185, attribute_rsp,
                                   thread_pad, thread_output, child_entry};
constexpr uint64_t output_stride = 40, worker_stride = 0x50000;
constexpr uint64_t free_pc = first + 160, recycled = 0x5047ca00;
constexpr uint64_t realloc_pc = first + 162, replacement = recycled + 16, realloc_size = 112888;
constexpr uint64_t join_pc = first + 164, self_pc = first + 166, delete_pc = first + 168;
constexpr uint64_t fill_range = extra + 0xf40;
constexpr PlatformCall repeated_fill{Service::fill_run, fill_pc, 0x804ab5, attribute_rsp, fill_range, 15, 32, 6};
using ExtraGuards = std::array<uint8_t, fill_range + 32 + 8 - extra>;
constexpr std::array<PlatformCall, 90> calls{{
    {Service::direct_allocate, first + 120, 0x803115, 0x7ffeff88, physical, alignment, size},
    {Service::direct_label, first + 122, 0x803155, 0x7ffeff88, label, format, 32},
    {Service::direct_map, first + 124, 0x803195, 0x7ffeff88, output, alignment, size, label},
    {Service::fill, fill_pc, 0x8031e5, 0x7ffeff88, next, 0, 96},
    {Service::copy, copy_pc, 0x803205, 0x7ffeff88, next, scratch + 0x1900, 96},
    {Service::fill, fill_pc, 0x803225, 0x7ffeff88, next + 128, 0, 96},
    {Service::copy, copy_pc, 0x803245, 0x7ffeff88, next + 128, scratch + 0x1980, 96},
    {Service::default_owner, first + 126, 0x803265, 0x7ffeff88, driver_output, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x8032b5, 0x7ffeff88, length_output, 0, 0, length_tail},
    {Service::direct_allocate, first + 120, 0x803315, 0x7ffeff88, second_physical, alignment, second_size},
    {Service::direct_label, first + 122, 0x803355, 0x7ffeff88, second_label, format, 32},
    {Service::direct_map, first + 124, 0x803395, 0x7ffeff88, second_output, alignment, second_size, second_label},
    {Service::default_owner, first + 126, 0x8033e5, 0x7ffeff88, scratch + 0x1aa0, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x803415, 0x7ffeff88, scratch + 0x1ab0, 0, 0, length_tail},
    {Service::fill, fill_pc, 0x803455, 0x7ffeff88, surface, 0, surface_size},
    {Service::fill, fill_pc, 0x8034a5, 0x7ffeff88, surface, 0, surface_size},
    {Service::fill, fill_pc, 0x8034d5, nested_rsp, nested_surface, 0, surface_size},
    {Service::direct_allocate, first + 120, 0x803515, nested_rsp, third_physical, alignment, third_size},
    {Service::direct_label, first + 122, 0x803555, nested_rsp, third_label, format, 32},
    {Service::direct_map, first + 124, 0x803595, nested_rsp, third_output, alignment, third_size, third_label},
    {Service::default_owner, first + 126, 0x8035e5, nested_rsp, scratch + 0x1e90, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x803605, nested_rsp, scratch + 0x1ea0, 0, 0, length_tail},
    {Service::direct_allocate, first + 120, 0x803635, nested_rsp, fourth_physical, alignment, third_size},
    {Service::direct_label, first + 122, 0x803675, nested_rsp, fourth_label, format, 32},
    {Service::direct_map, first + 124, 0x8036b5, nested_rsp, fourth_output, alignment, third_size, fourth_label},
    {Service::default_owner, first + 126, 0x8036f5, nested_rsp, scratch + 0x1f20, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x803715, nested_rsp, scratch + 0x1f30, 0, 0, length_tail},
    {Service::video_attribute, attribute_pc, 0x803775, attribute_rsp, attribute},
    {Service::fill, fill_pc, 0x8037a5, attribute_rsp, descriptors, 0, 64},
    {Service::video_buffers, buffers_pc, 0x803825, attribute_rsp, descriptors, attribute},
    {Service::direct_allocate, first + 120, 0x803895, attribute_rsp, attribute_rsp + 8, alignment, fifth_size},
    {Service::direct_label, first + 122, 0x8038d5, attribute_rsp, fifth_label, format, 32},
    {Service::direct_map, first + 124, 0x803915, attribute_rsp, fifth_output, alignment, fifth_size, fifth_label},
    {Service::fill, fill_pc, 0x803955, attribute_rsp, extra + 0x60, 0, 40},
    {Service::fill, fill_pc, 0x803975, attribute_rsp, extra + 0xa0, 0, 40},
    {Service::default_owner, first + 126, 0x803995, attribute_rsp, extra + 0xe0, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x8039b5, attribute_rsp, extra + 0xf0, 0, 0, length_tail},
    {Service::default_owner, first + 126, 0x8039d5, attribute_rsp, extra + 0x100, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x8039f5, attribute_rsp, extra + 0x110, 0, 0, length_tail},
    {Service::copy, copy_pc, 0x803a25, attribute_rsp, staging, payload, 192},
    {Service::direct_allocate, first + 120, 0x803a55, attribute_rsp, attribute_rsp + 8, alignment, sixth_size},
    {Service::direct_label, first + 122, 0x803a95, attribute_rsp, sixth_label, format, 32},
    {Service::direct_map, first + 124, 0x803ad5, attribute_rsp, sixth_output, alignment, sixth_size, sixth_label},
    {Service::fill, fill_pc, 0x803b05, attribute_rsp, extra + 0x410, 0, 40},
    {Service::fill, fill_pc, 0x803b25, attribute_rsp, extra + 0x450, 0, 40},
    {Service::default_owner, first + 126, 0x803b45, attribute_rsp, extra + 0x490, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x803b65, attribute_rsp, extra + 0x4a0, 0, 0, length_tail},
    {Service::default_owner, first + 126, 0x803b85, attribute_rsp, extra + 0x4b0, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x803ba5, attribute_rsp, extra + 0x4c0, 0, 0, length_tail},
    {Service::copy, copy_pc, 0x803bd5, attribute_rsp, sixth_base, staging, 192},
    {Service::copy, copy_pc, 0x803bf5, attribute_rsp, sixth_base + 256, payload, 48},
    {Service::compare, compare_pc, 0x803c15, attribute_rsp, strings, strings + 4},
    {Service::compare, compare_pc, 0x803c35, attribute_rsp, strings + 4, strings},
    {Service::compare, compare_pc, 0x803c55, attribute_rsp, strings, strings + 8},
    {Service::direct_allocate, first + 120, 0x803c75, attribute_rsp, attribute_rsp + 8, alignment, 65536},
    {Service::direct_label, first + 122, 0x803cb5, attribute_rsp, header_label, format, 32},
    {Service::direct_map, first + 124, 0x803cf5, attribute_rsp, header_slot, alignment, 65536, header_label},
    {Service::copy, copy_pc, 0x803d25, attribute_rsp, shader_header, header_source, header_data.size()},
    {Service::direct_allocate, first + 120, 0x803d55, attribute_rsp, attribute_rsp + 8, alignment, 65536},
    {Service::direct_label, first + 122, 0x803d95, attribute_rsp, code_label, format, 32},
    {Service::direct_map, first + 124, 0x803dd5, attribute_rsp, code_slot, alignment, 65536, code_label},
    {Service::copy, copy_pc, 0x803e05, attribute_rsp, shader_code, code_source, code_data.size()},
    create_shader,
    {Service::default_owner, first + 126, 0x803eb5, attribute_rsp, shader_owner, 0, 0, driver_tail},
    {Service::max_name_length, first + 128, 0x803ed5, attribute_rsp, extra + 0xb40, 0, 0, length_tail},
    {Service::fill, fill_pc, 0x803ef5, attribute_rsp, small_record, 0, 64},
    {Service::direct_allocate, first + 120, 0x803f25, attribute_rsp, attribute_rsp + 8, alignment, 65536},
    {Service::direct_label, first + 122, 0x803f65, attribute_rsp, post_label, format, 32},
    {Service::direct_map, first + 124, 0x803fa5, attribute_rsp, post_output, alignment, 65536, post_label},
    {Service::fill, fill_pc, 0x803fd5, attribute_rsp, extra + 0xc10, 0, 8},
    {Service::fill, fill_pc, 0x803ff5, attribute_rsp, large_record, 0, 264},
    {Service::copy, copy_pc, 0x804045, attribute_rsp, post_base, large_record, 264},
    {Service::copy, copy_pc, 0x804065, attribute_rsp, post_base + 512, small_record, 40},
    {Service::counter_frequency, frequency_pc, 0x804085, attribute_rsp, 0, 0, 0, 0, 4096},
    status_call,
    byte_fill,
    {Service::operator_new, new_pc, 0x804105, attribute_rsp, 0, 0, 16},
    construct_call, launch_call,
    {Service::thread_pad_release, release_pc, release_return, release_rsp, thread_pad},
    {Service::thread_pad_destroy, destroy_pc, 0x8041b5, attribute_rsp, thread_pad},
    construct_call,
    {Service::thread_pad_launch, launch_pc, launch_call.return_pc, attribute_rsp,
     thread_pad, thread_output + output_stride, child_entry},
    {Service::thread_pad_release, release_pc, release_return, release_rsp + worker_stride, thread_pad},
    {Service::thread_pad_destroy, destroy_pc, 0x8041b5, attribute_rsp, thread_pad},
    {Service::allocate, malloc_pc, 0x8049c5, attribute_rsp, 0, 0, 16},
    {Service::deallocate, free_pc, 0x8049f5, attribute_rsp, recycled},
    {Service::allocate, malloc_pc, 0x804a25, attribute_rsp, 0, 0, 16},
    {Service::reallocate, realloc_pc, 0x804a55, attribute_rsp, 0, 0, realloc_size},
    repeated_fill,
}};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::direct_allocate: return 1;
    case Mode::direct_label: return 2;
    case Mode::direct_map: return 3;
    case Mode::first_record_fill: return 4;
    case Mode::first_record_copy: return 5;
    case Mode::second_record_fill: return 6;
    case Mode::second_record_copy: return 7;
    case Mode::default_owner: return 8;
    case Mode::max_name_length: return 9;
    case Mode::second_allocate: return 10;
    case Mode::second_label: return 11;
    case Mode::second_map: return 12;
    case Mode::repeat_owner:
    case Mode::wrong_repeat_output: return 13;
    case Mode::repeat_length: return 14;
    case Mode::first_surface_fill:
    case Mode::wrong_surface_length: return 15;
    case Mode::second_surface_fill: return 16;
    case Mode::wrong_shader_thunk:
    case Mode::wrong_callback_slot:
    case Mode::wrong_child_entry:
    case Mode::wrong_fill_extent:
    case Mode::nested_surface_fill: return 17;
    case Mode::wrong_fill_byte: return 17 + 1; // Take status, then reject the fill.
    // Skip the two large allocations. Only the setter and clear return.
    case Mode::wrong_buffer_count: return 17 + 2;
    // Keep both large surface mappings in one session.
    case Mode::surface_map: return calls.size();
    default: return 0;
    }
}

void prepare(unsigned count, cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    std::array<uint8_t, 104> guard;
    guard.fill(0xa5);
    std::copy_n(pattern, sizeof(pattern), guard.begin() + 8);
    std::fill_n(guard.begin() + 88, 8, 0);
    engine.write(format - 8, guard);
    if (count >= 3) {
        std::array<uint8_t, 0x220> records;
        records.fill(0xa5);
        for (unsigned i = 0; i < 96; ++i) {
            records[0x108 + i] = i + 1;
            records[0x188 + i] = 255 - i;
        }
        engine.write(next - 8, records);
    }
    if (count >= 8) {
        std::array<uint8_t, 168> second;
        second.fill(0xa5);
        std::fill_n(second.begin() + 120, 8, 0);
        engine.write(length_output - 8, second);
    }
    if (count >= 14) {
        std::array<uint8_t, surface_size + 16> record;
        record.fill(0xa5);
        engine.write(surface - 8, record);
        engine.write(nested_surface - 8, record);
    }
    if (count >= 17) {
        std::array<uint8_t, 104> third;
        third.fill(0xa5);
        std::fill_n(third.begin() + 88, 8, 0);
        engine.write(third_physical - 8, third);
    }
    for (unsigned i = 0; i < std::min(count, 9u); ++i)
        if (i < 3 || i >= 7) engine.write(calls[i].trap_pc + 1, std::array<uint8_t, 1>{0xc3});
    if (count == returns(Mode::wrong_fill_byte)) {
        // Route straight from the nested clear to the status call. No surface allocations.
        engine.write(bad_group, std::array<uint8_t, 1>{3});
        engine.write(status_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.map(extra, 4096, 6);
        ExtraGuards guards;
        guards.fill(0xa5);
        engine.write(extra, guards);
        sites.insert(sites.end(), calls.begin(), calls.begin() + returns(Mode::nested_surface_fill));
        sites.push_back(status_call);
        sites.push_back(byte_fill);
        return;
    }
    const bool invalid_group = count == returns(Mode::wrong_buffer_count);
    if (count >= 17) engine.write(bad_group, std::array<uint8_t, 1>{uint8_t(invalid_group)});
    if (count == calls.size() || invalid_group) {
        SurfaceGuards fourth;
        fourth.fill(0xa5);
        std::fill_n(fourth.begin() + (fourth_output - guard_start), 8, 0);
        engine.write(guard_start, fourth);
        engine.write(attribute_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(buffers_pc + 1, std::array<uint8_t, 1>{0xc3});
    }
    if (count == calls.size()) {
        ExtraGuards guards;
        guards.fill(0xa5);
        std::fill_n(guards.begin() + (fifth_output - extra), 8, 0);
        std::fill_n(guards.begin() + (sixth_output - extra), 8, 0);
        std::copy(copy_bytes.begin(), copy_bytes.end(), guards.begin() + (payload - extra));
        std::copy(comparison_data.begin(), comparison_data.end(), guards.begin() + (strings - extra));
        for (const auto slot : {header_slot, code_slot, post_output})
            std::fill_n(guards.begin() + (slot - extra), 8, 0);
        std::copy(header_data.begin(), header_data.end(), guards.begin() + (header_source - extra));
        std::copy(code_data.begin(), code_data.end(), guards.begin() + (code_source - extra));
        engine.write(compare_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(shader_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(frequency_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(new_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(construct_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(launch_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(release_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(destroy_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(free_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(realloc_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.write(status_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine.map(extra, 4096, 6);
        engine.write(extra, guards);
    }
    if (invalid_group) {
        sites.insert(sites.end(), calls.begin(), calls.begin() + returns(Mode::nested_surface_fill));
        // Only the setter, descriptor clear and rejected registration.
        sites.insert(sites.end(), calls.begin() + 27, calls.begin() + 30);
    } else {
        sites.insert(sites.end(), calls.begin(), calls.begin() + count);
    }
}

void verify_video_attribute(cpu::GuestMemory& memory) {
    SurfaceGuards expected, actual{};
    expected.fill(0xa5);
    const auto offset = std::bit_cast<std::array<uint8_t, 8>>(size + second_size + third_size);
    const auto address = std::bit_cast<std::array<uint8_t, 8>>(fourth_base);
    std::copy(offset.begin(), offset.end(), expected.begin() + (fourth_physical - guard_start));
    std::copy_n(fourth_name, sizeof(fourth_name), expected.begin() + (fourth_label - guard_start));
    std::copy(address.begin(), address.end(), expected.begin() + (fourth_output - guard_start));
    // The 80-byte setter record stores width at +12, height at +16,
    // zero pitch at +20 and the 64-bit format at +32.
    const auto attr = std::bit_cast<std::array<uint8_t, 80>>(std::array<uint32_t, 20>{
        0, 0, 0, 3840, 2160, 0, 0, 0, 0x22000000, 0x80000000u});
    const auto buffers = std::bit_cast<std::array<uint8_t, 64>>(
        std::array<uint64_t, 8>{third_base, 0, 0, 0, fourth_base, 0, 0, 0});
    std::copy(attr.begin(), attr.end(), expected.begin() + (attribute - guard_start));
    std::copy(buffers.begin(), buffers.end(), expected.begin() + (descriptors - guard_start));
    require(memory.read(guard_start, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong fourth allocation, driver outputs, VideoOut attributes, descriptors or guards");
}

constexpr uint64_t callback_rsp = attribute_rsp - 32, callback_size = 4634048;
constexpr uint64_t callback_result = 0x50011430; // After the five aligned workspace allocations.
constexpr uint64_t heap_guard = 0x1753926408abcefdULL;
constexpr PlatformCall callback_zero{Service::bulk_zero, fill_pc, 0x8048a5, callback_rsp,
                                     callback_result, 0, callback_size};

PlatformCall callback_site(cpu::Engine& engine, const loader::Plan& plan) {
    // The eager import and the existing PLT must resolve to the same trap.
    const auto eager = std::ranges::find_if(plan.bindings, [](const auto& binding) {
        return binding.type == 6 && binding.symbol == "gQX+4GDQjpM#D#E";
    });
    require(eager != plan.bindings.end() && !eager->deferred && eager->value == malloc_pc &&
            eager->decision == loader::BindingDecision::bound, "missing eager callback allocator");
    std::array<uint8_t, 20> code{};
    engine.read(0x804840, code);
    constexpr std::array<uint8_t, 13> suffix{
        0x48, 0x8b, 0x80, 0x88, 0x02, 0, 0, 0x48, 0x8b, 0x7d, 0xf8, 0xff, 0xd0};
    require(code[0] == 0x48 && code[1] == 0x8b && code[2] == 0x05 &&
            std::equal(suffix.begin(), suffix.end(), code.begin() + 7), "wrong callback instruction sequence");
    const auto disp = std::bit_cast<int32_t>(std::array{code[3], code[4], code[5], code[6]});
    const uint64_t global = 0x804847LL + disp;
    return {Service::callback_allocate, malloc_pc, 0x804854, callback_rsp, global, global + 8,
            callback_size, eager->target};
}

void verify_callback(const PlatformCall& site, const Result& result, cpu::GuestMemory& memory,
                     bool rejected) {
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        require(memory.read(address, bytes) == cpu::CopyResult::ok, "unreadable allocator callback word");
        return std::bit_cast<uint64_t>(bytes);
    };
    require(word(site.output) == site.source && word(site.source + 648) == malloc_pc &&
            word(site.options) == malloc_pc, "wrong allocator callback table or eager slot");
    const auto stored = word(site.source + 656);
    if (rejected) {
        const auto& regs = result.exit.state;
        require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call" &&
                result.exit.trap_pc == malloc_pc && regs.rsp == callback_rsp && regs.rdi == callback_size &&
                word(regs.rsp) == site.return_pc && word(regs.rsp + 16) == callback_size &&
                !stored && result.allocation == mastering::workspace, "wrong eager slot rejection");
        return;
    }
    require(stored == callback_result &&
            word(stored - 8) == heap_guard && word(stored + callback_size) == heap_guard &&
            !word(stored) && !word(stored + callback_size / 2) && !word(stored + callback_size - 8),
            "wrong callback allocation, bulk zero or adjacent guards");
}

void prepare_bad_thunk(cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    // Take the same CALL without allocating the large surfaces. Change one
    // immediate that is overwritten before the PLT jump, leaving arguments intact.
    engine.write(bad_group, std::array<uint8_t, 1>{2});
    engine.write(shader_thunk + 1, std::array<uint8_t, 1>{0x0b});
    engine.write(shader_pc + 1, std::array<uint8_t, 1>{0xc3});
    engine.map(extra, 4096, 6);
    engine.write(header_slot, std::bit_cast<std::array<uint8_t, 8>>(shader_header));
    engine.write(code_slot, std::bit_cast<std::array<uint8_t, 8>>(shader_code));
    std::array<uint8_t, 24> guard;
    guard.fill(0xa5);
    engine.write(shader_output - 8, guard);
    sites.push_back(create_shader);
}

void verify_bad_thunk(const Result& result, cpu::Engine& engine) {
    const auto& regs = result.exit.state;
    std::array<uint8_t, 24> guard, actual{};
    guard.fill(0xa5);
    require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call" &&
            result.exit.trap_pc == shader_pc && regs.rip == shader_pc + 1 && regs.rax == 0x8a6c0002u &&
            regs.rdi == shader_output && regs.rsi == shader_header && regs.rdx == shader_code &&
            engine.memory().read(shader_output - 8, actual) == cpu::CopyResult::ok && actual == guard &&
            !engine.gpu_readable(third_base, 1), "wrong malformed shader thunk rejection");
}

void verify_shader_boundary(const Result& result, cpu::Engine& engine) {
    const auto& regs = result.exit.state;
    std::array<uint8_t, 5> call{};
    std::array<uint8_t, 34> thunk{};
    engine.read(0x803e30, call);
    engine.read(shader_thunk, thunk);
    constexpr std::array<uint8_t, 29> prefix{
        0xb8, 0x0a, 0x00, 0x6c, 0x8a,
        0x48, 0x85, 0xff, 0x74, 0x17, 0x48, 0x85, 0xf6, 0x74, 0x12,
        0x48, 0x85, 0xd2, 0x74, 0x0d, 0xb8, 0x02, 0x00, 0x6c, 0x8a,
        0x84, 0xd2, 0x0f, 0x84};
    require(call == std::array<uint8_t, 5>{0xe8, 0x1b, 0, 0, 0} &&
            std::equal(prefix.begin(), prefix.end(), thunk.begin()) && thunk.back() == 0xc3,
            "wrong shader call or guarded thunk");
    const auto displacement = std::bit_cast<int32_t>(std::array{thunk[29], thunk[30], thunk[31], thunk[32]});
    std::array<uint8_t, 2> jump{};
    engine.read(shader_thunk + 33 + displacement, jump);
    require(jump == std::array<uint8_t, 2>{0xff, 0x25}, "wrong shader PLT jump");
    constexpr auto allocated = callback_result + callback_size;
    static_assert(recycled == allocated + 16);
    std::array<uint8_t, 17> block{};
    require(engine.memory().read(recycled - 1, block) == cpu::CopyResult::ok &&
            block[0] == 0x29 && block[1] == 0x37 && block[16] == 0x59,
            "wrong malloc reuse, inaccessible block or overwritten scalar allocation");
    std::array<uint8_t, 1> byte{};
    require(result.allocation == replacement &&
            engine.memory().read(replacement, byte) == cpu::CopyResult::ok && byte[0] == 0x62 &&
            engine.memory().read(replacement + realloc_size - 1, byte) == cpu::CopyResult::ok && byte[0] == 0x94,
            "wrong realloc(nullptr, size) address or writable extent");
    require(result.reason == "service_boundary" && result.exit.trap_pc == new_pc &&
            result.target == "fJnpuVVBbKk#D#E" && result.target_identity->module == "libc.prx" &&
            result.return_pc == 0x8041f5 && regs.rsp == attribute_rsp && regs.rdi == 16 &&
            regs.fs == 0x60000000 && regs.rax == fill_range + 26, "wrong allocation boundary after repeated fills");
    std::array<uint8_t, 8> frame{};
    require(engine.memory().read(attribute_rsp, frame) == cpu::CopyResult::ok &&
            std::bit_cast<uint64_t>(frame) == result.return_pc, "missing parent allocation frame");
}

void prepare_bad_extent(cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    // Skip the surfaces. Keep the whole 32-byte range and both guards writable.
    engine.write(bad_group, std::array<uint8_t, 1>{6});
    engine.map(extra, 4096, 6);
    std::array<uint8_t, 48> guard;
    guard.fill(0xa5);
    engine.write(fill_range - 8, guard);
    sites.push_back(repeated_fill);
}

void verify_bad_extent(const Result& result, cpu::GuestMemory& memory) {
    const auto& regs = result.exit.state;
    std::array<uint8_t, 48> expected, actual{};
    expected.fill(0xa5);
    std::fill_n(expected.begin() + 8, 3, 1);
    require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_fill_run" &&
            result.exit.trap_pc == fill_pc && regs.rip == fill_pc + 1 &&
            regs.rdi == fill_range + 29 && regs.rsi == 2 && regs.rdx == 4 &&
            memory.read(fill_range - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "out-of-range repeated memset changed bytes or lost the first fill");
}

void verify_bad_fill(const Result& result, cpu::GuestMemory& memory) {
    const auto& regs = result.exit.state;
    ExtraGuards expected, actual{};
    expected.fill(0xa5);
    std::fill_n(expected.begin() + (status_output - extra), 136, 0);
    require(result.exit.reason == cpu::Reason::fault && result.reason == "unexpected_main_memset" &&
            result.exit.trap_pc == fill_pc && regs.rip == fill_pc + 1 && !regs.rax &&
            regs.rdi == byte_record && regs.rsi == 254 && regs.rdx == 64 &&
            memory.read(extra, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong pinned-byte rejection or changed output");
}

void verify_post_shader(cpu::Engine& engine, ExtraGuards& expected) {
    const auto address = std::bit_cast<std::array<uint8_t, 8>>(post_base);
    std::copy_n(post_name, sizeof(post_name), expected.begin() + (post_label - extra));
    std::copy(address.begin(), address.end(), expected.begin() + (post_output - extra));
    std::fill_n(expected.begin() + (small_record - extra), 64, 0);
    std::fill_n(expected.begin() + 0xc10, 8, 0);
    // Guest verifies zero endpoints and stamps them before copying the record.
    std::array<uint8_t, 560> mapped{}, wanted{};
    wanted[0] = 0x31;
    wanted[263] = 0x75;
    std::copy_n(wanted.begin(), 264, expected.begin() + (large_record - extra));
    expected[small_record - extra + 39] = 0x61;
    wanted[512 + 39] = 0x61;
    require(engine.gpu_readable(post_base, 65536) &&
            engine.memory().read(post_base, mapped) == cpu::CopyResult::ok && mapped == wanted,
            "wrong mapped 264-byte or 40-byte record extent");
}

void prepare_bad_entry(cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    // Bypass the large allocations and enter the same constructor and launch.
    engine.write(bad_group, std::array<uint8_t, 1>{5});
    engine.map(extra, 4096, 6);
    ExtraGuards guards;
    guards.fill(0xa5);
    engine.write(extra, guards);
    engine.write(construct_pc + 1, std::array<uint8_t, 1>{0xc3});
    engine.write(launch_pc + 1, std::array<uint8_t, 1>{0xc3});
    auto wrong = launch_call;
    wrong.length = release_return; // Valid executable address but not vtable[0].
    sites.push_back(construct_call);
    sites.push_back(wrong);
}

void verify_bad_entry(const Result& result, cpu::Engine& engine) {
    auto& memory = engine.memory();
    const auto& regs = result.exit.state;
    std::array<uint8_t, 48> actual{}, guard;
    guard.fill(0xa5);
    require(result.exit.reason == cpu::Reason::fault && result.reason == "thread_pad_invalid_entry" &&
            result.exit.trap_pc == launch_pc && regs.rdi == thread_pad && regs.rsi == thread_output &&
            memory.read(thread_output - 8, actual) == cpu::CopyResult::ok && actual == guard &&
            !engine.gpu_readable(third_base, 1), "mismatched entry published a child or changed its guards");
    std::array<uint8_t, 16> tokens{};
    require(memory.read(thread_pad + 8, tokens) == cpu::CopyResult::ok,
            "unreadable thread synchronization fields");
    const auto [condition, mutex] = std::bit_cast<std::array<uint64_t, 2>>(tokens);
    constexpr uint64_t untouched = 0xa5a5a5a5a5a5a5a5ULL;
    require(condition && mutex && condition != mutex && condition != untouched && mutex != untouched,
            "missing thread synchronization tokens");
}

void verify_thread_pad(cpu::GuestMemory& memory, ExtraGuards& expected) {
    const auto vptr = std::bit_cast<std::array<uint8_t, 8>>(thread_vtable);
    auto object = expected.begin() + (thread_pad - extra);
    std::copy(vptr.begin(), vptr.end(), object);
    std::fill_n(object + 8, 16, 0);
    object[24] = 1;
    // After each handshake only the parent may execute its marker.
    std::array<uint8_t, 8> slot{};
    for (uint64_t i = 0; i < 2; ++i) {
        const auto output = i * output_stride;
        const auto worker = i * worker_stride;
        expected[parent_marker + output - extra] = 1;
        const auto handle = std::bit_cast<std::array<uint8_t, 8>>(child_fs + worker);
        std::copy(handle.begin(), handle.end(), expected.begin() + (thread_output + output - extra));
        std::copy(handle.begin(), handle.end(), expected.begin() + (child_self + output - extra));
        require(memory.read(child_fs + worker, slot) == cpu::CopyResult::ok && slot == handle &&
                memory.read(release_rsp + worker, slot) == cpu::CopyResult::ok &&
                std::bit_cast<uint64_t>(slot) == release_return &&
                memory.read(release_rsp + worker + 8, slot) == cpu::CopyResult::ok &&
                std::bit_cast<uint64_t>(slot) == child_rsp + worker &&
                memory.read(child_stack + worker, slot) == cpu::CopyResult::ok &&
                memory.read(child_stack + worker - 8, slot) == cpu::CopyResult::unmapped,
                "wrong child TLS, release frame, initial stack or guard");
    }
    std::array<uint8_t, 2> code{};
    require(memory.read(thread_vtable, slot) == cpu::CopyResult::ok &&
            std::bit_cast<uint64_t>(slot) == child_entry &&
            memory.read(child_entry, code) == cpu::CopyResult::ok &&
            code == std::array<uint8_t, 2>{0x54, 0xe8} &&
            memory.write(thread_vtable, slot) == cpu::CopyResult::protected_access &&
            memory.write(child_entry, code) == cpu::CopyResult::protected_access,
            "wrong thread pad vtable or mutable child entry");
}

void verify_post_registration(const Result& result, cpu::Engine& engine) {
    auto& memory = engine.memory();
    ExtraGuards expected, actual{};
    expected.fill(0xa5);
    const auto address = std::bit_cast<std::array<uint8_t, 8>>(fifth_base);
    std::copy_n(fifth_name, sizeof(fifth_name), expected.begin() + (fifth_label - extra));
    std::copy(address.begin(), address.end(), expected.begin() + (fifth_output - extra));
    std::fill_n(expected.begin() + 0x60, 40, 0);
    std::fill_n(expected.begin() + 0xa0, 40, 0);
    const auto sixth = std::bit_cast<std::array<uint8_t, 8>>(sixth_base);
    std::copy_n(sixth_name, sizeof(sixth_name), expected.begin() + (sixth_label - extra));
    std::copy(sixth.begin(), sixth.end(), expected.begin() + (sixth_output - extra));
    for (const auto where : {payload, staging})
        std::copy(copy_bytes.begin(), copy_bytes.end(), expected.begin() + (where - extra));
    std::fill_n(expected.begin() + 0x410, 40, 0);
    std::fill_n(expected.begin() + 0x450, 40, 0);
    std::copy(comparison_data.begin(), comparison_data.end(), expected.begin() + (strings - extra));
    auto check_transfer = [&]<size_t N>(uint64_t label_slot, const char (&text)[14], uint64_t slot,
                                       uint64_t source, uint64_t base_address, const std::array<uint8_t, N>& bytes,
                                       const std::array<uint8_t, N>& final_image) {
        const auto pointer = std::bit_cast<std::array<uint8_t, 8>>(base_address);
        std::copy_n(text, sizeof(text), expected.begin() + (label_slot - extra));
        std::copy(pointer.begin(), pointer.end(), expected.begin() + (slot - extra));
        std::copy(bytes.begin(), bytes.end(), expected.begin() + (source - extra));
        std::array<uint8_t, N + 8> mapped{}, wanted{};
        std::copy(final_image.begin(), final_image.end(), wanted.begin());
        require(engine.gpu_readable(base_address, 65536) &&
                memory.read(base_address, mapped) == cpu::CopyResult::ok && mapped == wanted,
                "wrong generated shader data or copy extent");
    };
    check_transfer(header_label, "fixture6_64KB", header_slot, header_source, shader_header,
                   header_data, shader_image(true));
    check_transfer(code_label, "fixture7_64KB", code_slot, code_source, shader_code, code_data, code_data);
    const auto handle_bytes = std::bit_cast<std::array<uint8_t, 8>>(shader_header);
    std::copy(handle_bytes.begin(), handle_bytes.end(), expected.begin() + (shader_output - extra));
    verify_post_shader(engine, expected);
    std::fill_n(expected.begin() + (status_output - extra), 136, 0);
    std::fill_n(expected.begin() + (byte_record - extra), 64, 0xff);
    const auto allocated = std::bit_cast<std::array<uint8_t, 8>>(callback_result + callback_size);
    std::copy(allocated.begin(), allocated.end(), expected.begin() + (new_slot - extra));
    verify_thread_pad(memory, expected);
    auto range = expected.begin() + (fill_range - extra);
    std::fill_n(range, 3, 1);
    std::fill_n(range + 8, 4, 2);
    std::fill_n(range + 26, 6, 3);
    require(memory.read(extra, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong post-registration mapping, staging copy, clears, driver outputs or guards");
    std::array<uint8_t, 1> byte{};
    require(engine.gpu_readable(fifth_base, fifth_size + sixth_size) &&
            !engine.gpu_readable(post_base, 65536 + 1) &&
            memory.read(fifth_base, byte) == cpu::CopyResult::ok && byte[0] == 0xc9 &&
            memory.read(fifth_base + fifth_size - 1, byte) == cpu::CopyResult::ok && byte[0] == 0xda &&
            memory.read(post_base + 65536, byte) == cpu::CopyResult::unmapped,
            "wrong post-registration mapping extents or guest writes");
    std::array<uint8_t, 312> mapped{}, wanted{};
    std::copy(copy_bytes.begin(), copy_bytes.end(), wanted.begin());
    std::copy_n(copy_bytes.begin(), 48, wanted.begin() + 256);
    require(memory.read(sixth_base, mapped) == cpu::CopyResult::ok && mapped == wanted,
            "wrong mapped 192-byte or 48-byte copy extent");
    verify_shader_boundary(result, engine);
}

void verify_bad_group(const Result& result, cpu::Engine& engine) {
    const auto& regs = result.exit.state;
    require(result.exit.reason == cpu::Reason::fault && result.reason == "unsupported_video_buffer_group" &&
            result.exit.trap_pc == buffers_pc && regs.rip == buffers_pc + 1 &&
            regs.rdi == 1 && !regs.rsi && !regs.rdx && regs.rcx == descriptors &&
            regs.r8 == 3 && regs.r9 == attribute && !engine.gpu_readable(third_base, 1),
            "wrong registration group rejection");
}

void verify_surface_map(Mode mode, const Result& result, cpu::Engine& engine) {
    const auto& regs = result.exit.state;
    auto& memory = engine.memory();
    const bool mapped = mode == Mode::surface_map;
    std::array<uint8_t, 104> expected, actual{};
    expected.fill(0xa5);
    std::fill_n(expected.begin() + 88, 8, 0);
    if (mapped) {
        const auto offset = std::bit_cast<std::array<uint8_t, 8>>(size + second_size);
        const auto address = std::bit_cast<std::array<uint8_t, 8>>(third_base);
        std::copy(offset.begin(), offset.end(), expected.begin() + 8);
        std::copy_n(third_name, sizeof(third_name), expected.begin() + 40);
        std::copy(address.begin(), address.end(), expected.begin() + 88);
    }
    require(memory.read(third_physical - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong third allocation, label, map address or guard");
    require(engine.gpu_readable(third_base, third_size) == mapped &&
            engine.gpu_readable(fourth_base, third_size) == mapped &&
            engine.gpu_readable(fourth_base, third_size + 1) == mapped, "wrong GPU surface extents");
    if (!mapped) {
        require(result.exit.trap_pc == calls[17].trap_pc && result.return_pc == calls[17].return_pc &&
                result.target == "B+vc2AO2Zrc#C#D" && result.target_identity->module == "libkernel.prx" &&
                regs.rax == nested_surface && regs.rdi == third_size && regs.rsi == alignment &&
                regs.rdx == 12 && regs.rcx == third_physical, "wrong third allocation arguments");
        return;
    }
    std::array<uint8_t, 1> byte{};
    require(memory.read(third_base, byte) == cpu::CopyResult::ok && byte[0] == 0x85 &&
            memory.read(third_base + third_size - 1, byte) == cpu::CopyResult::ok && byte[0] == 0x96 &&
            memory.read(fourth_base, byte) == cpu::CopyResult::ok && byte[0] == 0xa7 &&
            memory.read(fourth_base + third_size - 1, byte) == cpu::CopyResult::ok && byte[0] == 0xb8,
            "wrong surface memory bounds or guest writes");
    verify_video_attribute(memory);
    verify_post_registration(result, engine);
}

void verify_surface(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    const auto& regs = result.exit.state;
    const auto count = returns(mode);
    std::array<uint8_t, surface_size + 16> expected, actual{};
    expected.fill(0xa5);
    if (count >= 17) std::fill_n(expected.begin() + 8, surface_size, 0);
    require(memory.read(nested_surface - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong nested record or guard");
    if (count >= 15) std::fill_n(expected.begin() + 8, surface_size, 0);
    if (count == 15) {
        // Guest checks both zeroes before dirtying the endpoints again.
        expected[8] = 0x31;
        expected[8 + surface_size - 1] = 0x42;
    }
    require(memory.read(surface - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong surface record or guard after memset");
    if (count >= 17) return;
    const bool nested = count == 16;
    require(result.exit.trap_pc == fill_pc && regs.rip == fill_pc + 1 &&
            regs.rsp == (nested ? nested_rsp : 0x7ffeff88) &&
            regs.rax == (count == 14 ? 0x8a6c9018u : surface) &&
            regs.rdi == (nested ? nested_surface : surface) && !regs.rsi && regs.rdx == surface_size,
            "wrong surface fill arguments");
    if (mode == Mode::wrong_surface_length) {
        require(result.exit.reason == cpu::Reason::fault && result.reason == "unexpected_main_memset",
                "wrong surface length rejection");
        return;
    }
    require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
            result.target == "8zTFvBIAIN8#D#E" && result.target_identity &&
            result.target_identity->module == "libc.prx" &&
            result.return_pc == (nested ? 0x8034d5 : calls[count].return_pc), "wrong surface memset site");
}

void verify_repeat(Mode mode, const Result& result) {
    const auto& regs = result.exit.state;
    if (mode == Mode::wrong_repeat_output) {
        require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_driver_query" &&
                result.exit.trap_pc == calls[13].trap_pc && regs.rdi == calls[13].output &&
                regs.rax == 0x8a6c9018u, "wrong repeated name length rejection");
    } else {
        const bool owner = mode == Mode::second_map;
        const auto& call = calls[returns(mode)];
        require(result.exit.trap_pc == call.trap_pc && result.return_pc == call.return_pc &&
                result.target == (owner ? "F0ZXt5q0ZTA#A#B" : "uJziRsODk1c#A#B") &&
                result.target_identity->module == "libSceAgcDriver.prx" &&
                regs.rax == (owner ? 0 : 0x8a6c9018u) && regs.rdi == call.output,
                "wrong repeated driver boundary");
    }
}

void verify_second(Mode mode, const Result& result, cpu::Engine& engine) {
    const auto count = returns(mode);
    const auto& regs = result.exit.state;
    auto& memory = engine.memory();
    std::array<uint8_t, 168> expected, actual{};
    expected.fill(0xa5);
    if (count >= 10) {
        const auto offset = std::bit_cast<std::array<uint8_t, 8>>(size);
        std::copy(offset.begin(), offset.end(), expected.begin() + 40);
    }
    if (count >= 11) std::copy_n(second_name, sizeof(second_name), expected.begin() + 72);
    const auto address = std::bit_cast<std::array<uint8_t, 8>>(count >= 12 ? second_base : uint64_t{});
    std::copy(address.begin(), address.end(), expected.begin() + 120);
    require(memory.read(length_output - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong maximum name length output, second allocation, label, address or guard");
    if (count == 8) {
        std::array<uint8_t, 5> call{}, jump{};
        engine.read(0x8032b0, call);
        engine.read(length_tail, jump);
        require(call == std::array<uint8_t, 5>{0xe8, 0x1b, 0, 0, 0} && jump[0] == 0xe9 &&
                result.reason == "unresolved_call" && result.exit.trap_pc == lazy &&
                result.target == "uJziRsODk1c#A#B" && result.target_identity->module == "libSceAgcDriver.prx" &&
                result.return_pc == calls[8].return_pc && regs.rax == 0x8a6c9018u && regs.rdi == length_output,
                "wrong deferred maximum name length query");
        return;
    }
    if (mode != Mode::wrong_repeat_output && mode != Mode::surface_map)
        require(result.reason == "service_boundary", "expected bound call after maximum name length");
    if (count < 12)
        require(result.exit.trap_pc == calls[count].trap_pc && result.return_pc == calls[count].return_pc,
                "wrong second allocation call site");
    if (count == 9) {
        require(result.target == "B+vc2AO2Zrc#C#D" && result.target_identity->module == "libkernel.prx" &&
                regs.rax == 0x8a6c9018u && regs.rdi == second_size && regs.rsi == alignment &&
                regs.rdx == 12 && regs.rcx == second_physical, "wrong second allocation request");
    } else if (count == 10) {
        require(result.target == "xEszJVGpybs#D#E" && result.target_identity->module == "libc.prx" &&
                !regs.rax && regs.rdi == second_label && regs.rsi == 32 && regs.rdx == format &&
                regs.rcx == 1 && regs.r8 == 64, "wrong second label request");
    } else if (count == 11) {
        std::array<uint8_t, 8> slot{};
        require(result.target == "NcaWUxfMNIQ#C#D" && result.target_identity->module == "libkernel.prx" &&
                regs.rax == sizeof(second_name) - 1 && regs.rdi == second_output && regs.rsi == second_size &&
                regs.rdx == 50 && !regs.rcx && regs.r8 == size && regs.r9 == alignment &&
                memory.read(regs.rsp + 8, slot) == cpu::CopyResult::ok &&
                std::bit_cast<uint64_t>(slot) == second_label, "wrong second map request");
    } else {
        if (count >= 14) {
            verify_surface(mode, result, memory);
            if (count >= 17) verify_surface_map(mode, result, engine);
        } else verify_repeat(mode, result);
        std::array<uint8_t, 1> byte{};
        require(engine.gpu_readable(second_base, second_size) &&
                engine.gpu_readable(second_base, second_size + 1) == (count >= 20) &&
                memory.read(second_base, byte) == cpu::CopyResult::ok && byte[0] == 0x63 &&
                memory.read(second_base + second_size - 1, byte) == cpu::CopyResult::ok && byte[0] == 0x74,
                "wrong second direct map permissions or writes");
    }
}

void verify_records(Mode mode, const Result& result, cpu::Engine& engine) {
    const auto count = returns(mode);
    std::array<uint8_t, 0x220> expected, actual{};
    expected.fill(0xa5);
    for (unsigned i = 0; i < 96; ++i) {
        expected[0x108 + i] = i + 1;
        expected[0x188 + i] = 255 - i;
        if (count >= 4) expected[8 + i] = count == 4 ? 0 : i + 1;
        if (count >= 6) expected[0x88 + i] = count == 6 ? 0 : 255 - i;
    }
    require(engine.memory().read(next - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong 96-byte record, source, or guard");
    const auto& regs = result.exit.state;
    if (count >= 8) return verify_second(mode, result, engine);
    require(regs.rax == (count == 3 ? 0 : calls[count - 1].output), "wrong record operation return");
    if (count < 7) {
        const auto& call = calls[count];
        require(result.reason == "service_boundary" && result.exit.trap_pc == call.trap_pc &&
                result.target == (call.trap_pc == fill_pc ? "8zTFvBIAIN8#D#E" : "Q3VBxCXhUHs#D#E") &&
                result.target_identity->module == "libc.prx" && result.return_pc == call.return_pc &&
                regs.rdi == call.output && regs.rsi == call.source && regs.rdx == 96,
                "wrong record memset or memcpy boundary");
        return;
    }
    std::array<uint8_t, 5> call{}, jump{};
    engine.read(0x803260, call);
    engine.read(driver_tail, jump);
    require(call == std::array<uint8_t, 5>{0xe8, 0x1b, 0, 0, 0} && jump[0] == 0xe9 &&
            result.reason == "unresolved_call" && result.exit.trap_pc == lazy &&
            result.target == "F0ZXt5q0ZTA#A#B" && result.target_identity->module == "libSceAgcDriver.prx" &&
            result.return_pc == 0x803265 && regs.rdi == driver_output, "wrong deferred driver tail call");
}

void verify(Mode mode, const Result& result, cpu::Engine& engine) {
    const auto& regs = result.exit.state;
    auto& memory = engine.memory();
    std::array<uint8_t, 104> expected, actual{};
    expected.fill(0xa5);
    std::copy_n(pattern, sizeof(pattern), expected.begin() + 8);
    if (mode != Mode::direct_allocate) std::copy_n(name, sizeof(name), expected.begin() + 40);
    const auto address = std::bit_cast<std::array<uint8_t, 8>>(returns(mode) >= 3 ? base : uint64_t{});
    std::copy(address.begin(), address.end(), expected.begin() + 88);
    require(memory.read(format - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong direct label or address write extent");
    if (mode == Mode::direct_allocate) {
        require(result.reason == "unresolved_call" && result.exit.trap_pc == lazy &&
                result.target == "xEszJVGpybs#D#E" && result.target_identity->module == "libc.prx" &&
                result.return_pc == calls[1].return_pc && !regs.rax && regs.rdi == label && regs.rsi == 32 &&
                regs.rdx == format && !regs.rcx && regs.r8 == 4096, "wrong direct label call");
    } else if (mode == Mode::direct_label) {
        std::array<uint8_t, 8> slot{};
        require(result.reason == "unresolved_call" && result.exit.trap_pc == lazy &&
                result.target == "NcaWUxfMNIQ#C#D" && result.target_identity->module == "libkernel.prx" &&
                result.return_pc == calls[2].return_pc && regs.rax == sizeof(name) - 1 && regs.rdi == output &&
                regs.rsi == size && regs.rdx == 50 && !regs.rcx && !regs.r8 && regs.r9 == alignment &&
                memory.read(regs.rsp + 8, slot) == cpu::CopyResult::ok && std::bit_cast<uint64_t>(slot) == label,
                "wrong named direct map arguments");
    } else {
        verify_records(mode, result, engine);
        std::array<uint8_t, 1> byte{};
        require(engine.gpu_readable(base, size) &&
                engine.gpu_readable(base, size + 1) == (returns(mode) >= 12) &&
                memory.read(base, byte) == cpu::CopyResult::ok && byte[0] == 0x41 &&
                memory.read(base + size - 1, byte) == cpu::CopyResult::ok && byte[0] == 0x52,
                "wrong direct map permissions or guest writes");
        // Rejection cancels the session. Probe execution only while the
        // backend can dispatch. Both successful mapping cases run this.
        if (mode == Mode::wrong_repeat_output) return;
        const auto probe = engine.create({.rip = base});
        const auto exit = engine.run(probe, 1, std::chrono::steady_clock::now() + std::chrono::seconds(1));
        require(exit.reason == cpu::Reason::fault && exit.detail == "execute_protected",
                "direct memory must not be executable");
    }
}
}

namespace protection {
constexpr uint64_t second = scratch + 0x1600, pc = first + 108;
constexpr uint64_t agc_state = scratch + 0x1700, agc_pc = first + 110;
constexpr uint64_t trinity = scratch + 0x1740, registration = scratch + 0x1760;
constexpr uint64_t registration_pc = first + 118, tail = 0x8030d0, direct_output = scratch + 0x1780;
constexpr std::array agc_nids{"23LRUSvYu1M", "2JtWUUiYBXs", "wRbq6ZjNop4", "BfBDZGbti7A"};
constexpr std::array<uint32_t, 10> guarded_state{0xa5a5a5a5, 0,1,0,0,0,0,0,0, 0xa5a5a5a5};
constexpr uint64_t writable = 0x63000000, readonly = 0x63010000, extent = 0x8000;
constexpr std::array<PlatformCall, 9> calls{{
    {Service::fill, fill_pc, 0x802f25, 0x7ffeff88, uds::next, 0, 128},
    {Service::fill, fill_pc, 0x802f55, 0x7ffeff88, second, 0, 128},
    {Service::protect_data, pc, 0x802f85, 0x7ffeff88, writable, 18, 0x4c40},
    {Service::protect_data, pc, 0x802fb5, 0x7ffeff88, readonly, 17, 0x69b0},
    {Service::agc_init, agc_pc, 0x802fe5, 0x7ffeff88, agc_state},
    {Service::agc_defaults, first + 112, 0x802ffd, 0x7ffeff88, 0x51000000},
    {Service::agc_internal, first + 114, 0x803045, 0x7ffeff88, 0x51200000},
    {Service::agc_trinity, first + 116, 0x803085, 0x7ffeff88, trinity},
    {Service::registration_query, registration_pc, 0x8030b5, 0x7ffeff88, registration, 0, 0, tail},
}};

unsigned returns(Mode mode) {
    switch (mode) {
    case Mode::first_gpu_fill: return 1;
    case Mode::second_gpu_fill: return 2;
    case Mode::writable_data: return 3;
    case Mode::readonly_data: return 4;
    case Mode::agc_init: return 5;
    case Mode::agc_defaults: return 6;
    case Mode::agc_internal: return 7;
    case Mode::agc_trinity: return 8;
    case Mode::registration_query: return 9;
    default: return direct::returns(mode) ? 9 : 0;
    }
}

void prepare(unsigned count, cpu::Engine& engine, std::vector<PlatformCall>& sites) {
    std::array<uint8_t, 304> guard;
    guard.fill(0xa5);
    engine.write(uds::next - 8, guard);
    for (auto address : {writable, readonly}) {
        engine.map(address, extent, 6);
        require(!engine.gpu_readable(address, extent) &&
                engine.memory().write(address + extent - 1, std::array<uint8_t, 1>{0x52}) == cpu::CopyResult::ok,
                "unexpected initial data access");
    }
    if (count >= 3) engine.write(pc + 1, std::array<uint8_t, 1>{0xc3});
    if (count >= 4) engine.write(agc_state - 4, std::bit_cast<std::array<uint8_t, 40>>(guarded_state));
    for (unsigned i = 4; i < count; ++i)
        engine.write(calls[i].trap_pc + 1, std::array<uint8_t, 1>{0xc3});
    engine.write(trinity - 1, std::array<uint8_t, 3>{0xa5, 0xa5, 0xa5});
    if (count >= 8) {
        std::array<uint8_t, 56> sentinels;
        sentinels.fill(0xa5);
        engine.write(registration - 8, sentinels);
        std::array<uint8_t, 5> call{}, jump{};
        engine.read(0x8030b0, call);
        engine.read(tail, jump);
        require(call == std::array<uint8_t, 5>{0xe8, 0x1b, 0, 0, 0} && jump[0] == 0xe9,
                "unexpected registration CALL or tail jump");
    }
    sites.insert(sites.end(), calls.begin(), calls.begin() + count);
}

void verify(Mode mode, const Result& result, cpu::Engine& engine) {
    const auto count = returns(mode);
    auto& memory = engine.memory();
    std::array<uint8_t, 304> expected, actual{};
    expected.fill(0xa5);
    std::fill_n(expected.begin() + 8, 128, 0);
    if (count >= 2) std::fill_n(expected.begin() + 168, 128, 0);
    require(result.uds_registered && memory.read(uds::next - 8, actual) == cpu::CopyResult::ok &&
            expected == actual, "wrong 128-byte data fills");

    // Both requests span two 16 KiB pages. Verify the last rounded byte
    // through guest access checks as well as the GPU permission query.
    for (unsigned i = 2; i < 4; ++i) {
        const auto& request = calls[i];
        const bool changed = count > i;
        const bool denied = changed && request.output == readonly;
        const uint64_t end = request.output + extent - 1;
        std::array<uint8_t, 1> byte{};
        require(engine.gpu_readable(request.output, request.length) == changed &&
                engine.gpu_readable(request.output, extent) == changed &&
                engine.gpu_readable(end, 1) == changed && !engine.gpu_readable(request.output, extent + 1),
                "wrong GPU data range");
        require(memory.read(end, byte) == cpu::CopyResult::ok &&
                byte[0] == (changed && !denied ? 0x31 : 0x52), "wrong guest data byte");
        const auto status = denied ? cpu::CopyResult::protected_access : cpu::CopyResult::ok;
        require(memory.write(end, std::array<uint8_t, 1>{0x73}) == status &&
                memory.read(end, byte) == cpu::CopyResult::ok && byte[0] == (denied ? 0x52 : 0x73),
                "incorrect CPU write access at rounded end");
    }
    const auto& regs = result.exit.state;
    const bool valid_frame = mode == Mode::wrong_repeat_output ? result.exit.reason == cpu::Reason::fault :
                             result.exit.reason == cpu::Reason::service && result.target_identity;
    require(valid_frame && regs.rip == result.exit.trap_pc + 1, "wrong data protection frame");
    if (count >= 4) {
        std::array<uint8_t, 40> state{};
        require(memory.read(agc_state - 4, state) == cpu::CopyResult::ok &&
                state == std::bit_cast<decltype(state)>(guarded_state), "AGC changed the version 13 record");
        std::array<uint8_t, 3> mode_byte{};
        require(memory.read(trinity - 1, mode_byte) == cpu::CopyResult::ok && mode_byte.front() == 0xa5 &&
                mode_byte.back() == 0xa5 && mode_byte[1] == (count >= 8 ? 0 : 0xa5),
                "wrong AGC console mode write extent");
        if (count >= 8) {
            std::array<uint8_t, 56> guarded, actual_bytes{};
            guarded.fill(0xa5);
            if (count >= 9) std::fill_n(guarded.begin() + 8, 8, 0);
            if (direct::returns(mode)) std::fill_n(guarded.begin() + 40, 8, 0);
            require(memory.read(registration - 8, actual_bytes) == cpu::CopyResult::ok &&
                    actual_bytes == guarded, "wrong registration or physical offset write extent");
            if (direct::returns(mode)) return direct::verify(mode, result, engine);
            require(result.reason == "unresolved_call" && result.exit.trap_pc == lazy,
                    "wrong deferred boundary after console mode");
            if (mode == Mode::agc_trinity) {
                require(result.target == "AOLcoIkQDgM#A#B" && result.target_identity->module == "libSceAgcDriver.prx" &&
                        result.return_pc == 0x8030b5 && regs.rax == 0 && regs.rdi == registration &&
                        regs.rsi == 128 && regs.rdx == 64, "wrong registration query boundary");
            } else {
                require(result.target == "B+vc2AO2Zrc#C#D" && result.target_identity->module == "libkernel.prx" &&
                        result.return_pc == 0x803115 && regs.rax == 0x8a6c9018u && regs.rdi == 4194304 &&
                        regs.rsi == 65536 && regs.rdx == 12 && regs.rcx == direct_output,
                        "wrong kernel call after unavailable registration");
            }
            return;
        }
        require(result.reason == "unresolved_call" && result.target_identity->module == "libSceAgc.prx" &&
                result.exit.trap_pc == lazy && result.target == std::string(agc_nids[count - 4]) + "#B#C" &&
                result.return_pc == calls[count].return_pc, "wrong AGC boundary");
        if (mode == Mode::readonly_data)
            require(regs.rax == 0 && regs.rdi == agc_state && regs.rsi == 13, "wrong AGC initialization arguments");
        else if (mode == Mode::agc_internal)
            require(regs.rax == 0x51200000 && regs.rdi == trinity, "wrong AGC internal defaults return");
        else
            require(regs.rax == (mode == Mode::agc_init ? 0 : 0x51000000) && regs.rdi == 13,
                    "wrong AGC defaults request");
    } else if (count == 1) {
        require(result.reason == "service_boundary" && result.target == "8zTFvBIAIN8#D#E" &&
                result.target_identity->module == "libc.prx" && result.exit.trap_pc == fill_pc &&
                result.return_pc == 0x802f55 && regs.rax == uds::next &&
                regs.rdi == second && regs.rsi == 0 && regs.rdx == 128, "wrong second data fill");
    } else {
        const auto& request = calls[count];
        require(result.reason == (count == 2 ? "unresolved_call" : "service_boundary") &&
                result.target == "vSMAm3cxYTY#C#D" && result.target_identity->module == "libkernel.prx" &&
                result.exit.trap_pc == (count == 2 ? lazy : pc) && result.return_pc == request.return_pc &&
                regs.rax == (count == 2 ? second : 0) && regs.rdi == request.output &&
                regs.rsi == request.length && regs.rdx == request.source, "wrong sceKernelMprotect boundary");
    }
}
}

void verify_sampler(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    if (uds::returns(mode)) return uds::verify(mode, result, memory);
    if (saves::returns(mode)) return saves::verify(mode, result, memory);
    if (dialogs::returns(mode)) return dialogs::verify(mode, result, memory);
    if (records::returns(mode)) return records::verify(mode, result, memory);
    if (threading::returns(mode)) return threading::verify(mode, result, memory);
    if (outputs::returns(mode)) return outputs::verify(mode, result, memory);
    if (mastering::returns(mode)) return mastering::verify(mode, result, memory);
    if (reverb::returns(mode)) return reverb::verify(mode, result, memory);
    if (submixer::returns(mode)) return submixer::verify(mode, result, memory);
    const auto& regs = result.exit.state;
    const bool allocated = mode != Mode::sampler_query;
    const bool created = mode == Mode::sampler_create;
    // Query reuses the context record. The caller stores the second
    // aligned heap address in it only after consuming the returned size.
    constexpr uint64_t guard = 0xa5a5a5a5a5a5a5a5ull;
    const std::array<uint64_t, 9> context{
        guard, allocated ? sampler_workspace : 0, 4278, 0, 0, 0, 0, 0, guard};
    std::array<uint8_t, 72> bytes{};
    require(result.allocation == (allocated ? sampler_workspace : 0x50000000) &&
            memory.read(ngs2_output - 8, bytes) == cpu::CopyResult::ok &&
            bytes == std::bit_cast<decltype(bytes)>(context), "wrong sampler workspace");
    const std::array<uint64_t, 5> handles{guard, 1, guard, created ? uint64_t{2} : guard, guard};
    std::array<uint8_t, 40> actual{};
    require(result.ngs2_handle == 1 && memory.read(ngs2_handle - 8, actual) == cpu::CopyResult::ok &&
            actual == std::bit_cast<decltype(actual)>(handles), "wrong system or sampler handle extent");
    if (mode == Mode::sampler_query) {
        require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                result.target == "gQX+4GDQjpM#D#E" && result.target_identity &&
                result.target_identity->module == "libc.prx" && result.return_pc == 0x802365 &&
                result.exit.trap_pc == malloc_pc && regs.rip == malloc_pc + 1 &&
                regs.rax == 0 && regs.rdi == 4278, "wrong sampler malloc boundary");
    } else if (created) {
        require(result.sampler_handle == 2 && result.exit.reason == cpu::Reason::service &&
                result.reason == "service_boundary" && result.target == "Q3VBxCXhUHs#D#E" &&
                result.target_identity && result.target_identity->module == "libc.prx" &&
                result.return_pc == 0x8023d5 && result.exit.trap_pc == copy_pc && regs.rip == copy_pc + 1 &&
                regs.rax == 0 && regs.rdi == scratch + 0x500 && regs.rsi == scratch + 0x400 && regs.rdx == 200,
                "wrong memcpy boundary after sampler creation");
    } else {
        require(regs.rax == sampler_workspace && regs.rdi == 1 && regs.rsi == 4096 &&
                regs.rdx == 0 && regs.rcx == ngs2_output && regs.r8 == sampler_output,
                "wrong sampler create arguments");
        if (mode == Mode::wrong_sampler_output) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call" &&
                    result.exit.trap_pc == rack_create_pc && regs.rip == rack_create_pc + 1,
                    "wrong sampler output rejection");
        } else {
            require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                    result.target == "cLV4aiT9JpA#G#H" && result.target_identity &&
                    result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x8023a5 &&
                    result.exit.trap_pc == lazy && regs.rip == lazy + 1, "wrong sampler create boundary");
        }
    }
}

void verify_ngs2(Mode mode, const Result& result, cpu::GuestMemory& memory) {
    if (result.sampler_queried) return verify_sampler(mode, result, memory);
    const auto& regs = result.exit.state;
    std::array<uint8_t, 72> expected, actual;
    expected.fill(0xa5);
    if (result.ngs2_queried) {
        std::fill_n(expected.begin() + 8, 56, 0);
        if (result.allocation) expected[11] = 0x50; // guest stored 0x50000000
        expected[16] = 0x92; // little-endian 65682 at record offset 8
        expected[18] = 1;
    }
    require(memory.read(ngs2_output - 8, actual) == cpu::CopyResult::ok && actual == expected,
            "wrong NGS2 query contents or extent");
    if (mode == Mode::bad_sysmodule_id) {
        require(result.exit.reason == cpu::Reason::fault && result.reason == "unsupported_sysmodule_id" &&
                result.exit.trap_pc == sysmodule_pc && regs.rip == sysmodule_pc + 1 &&
                regs.rdi == 12 && regs.rax == copy_output, "wrong Sysmodule rejection");
    } else if (mode == Mode::sysmodule) {
        require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                result.target == "pgFAiLR5qT4#G#H" && result.target_identity &&
                result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x8022ad &&
                result.exit.trap_pc == lazy && regs.rip == lazy + 1 && regs.rax == 0 &&
                regs.rdi == 0 && regs.rsi == ngs2_output, "wrong NGS2 query boundary");
    } else if (mode == Mode::ngs2_create || mode == Mode::wrong_handle_output) {
        std::array<uint8_t, 24> handle_bytes, guard;
        guard.fill(0xa5);
        if (mode == Mode::ngs2_create) {
            std::fill_n(guard.begin() + 8, 8, 0);
            guard[8] = 1;
            require(result.ngs2_handle == 1 && result.exit.reason == cpu::Reason::service &&
                    result.reason == "unresolved_call" && result.target == "0eFLVCfWVds#G#H" &&
                    result.target_identity && result.target_identity->module == "libSceNgs2.prx" &&
                    result.return_pc == 0x802335 && result.exit.trap_pc == lazy && regs.rip == lazy + 1 &&
                    regs.rax == 0 && regs.rdi == 4096 && regs.rsi == 0 && regs.rdx == ngs2_output,
                    "wrong NGS2 rack query boundary");
        } else {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call" &&
                    result.exit.trap_pc == ngs2_create_pc && regs.rip == ngs2_create_pc + 1 &&
                    regs.rax == 0x50000000 && regs.rdi == 0 && regs.rsi == ngs2_output && regs.rdx == ngs2_handle,
                    "wrong NGS2 create rejection");
        }
        require(result.allocation == 0x50000000 &&
                memory.read(ngs2_handle - 8, handle_bytes) == cpu::CopyResult::ok && handle_bytes == guard,
                "wrong NGS2 handle output extent or workspace");
    } else if (mode == Mode::allocate) {
        std::array<uint8_t, 1> last{};
        require(result.allocation == 0x50000000 &&
                memory.read(*result.allocation + 65681, last) == cpu::CopyResult::ok && last[0] == 0x5a,
                "wrong malloc address or inaccessible workspace");
        require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                result.target == "koBbCMvOKWw#G#H" && result.target_identity &&
                result.target_identity->module == "libSceNgs2.prx" && result.return_pc == 0x802305 &&
                result.exit.trap_pc == lazy && regs.rip == lazy + 1 && regs.rax == *result.allocation &&
                regs.rdi == 0 && regs.rsi == ngs2_output && regs.rdx == ngs2_handle,
                "wrong NGS2 create boundary");
    } else if (mode == Mode::wrong_allocation_length) {
        require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_platform_call" &&
                result.exit.trap_pc == malloc_pc && regs.rip == malloc_pc + 1 &&
                regs.rax == 0 && regs.rdi == 65682, "wrong malloc rejection");
    } else if (mode == Mode::ngs2_query) {
        require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                result.target == "gQX+4GDQjpM#D#E" && result.target_identity &&
                result.target_identity->module == "libc.prx" && result.return_pc == 0x8022d5 &&
                result.exit.trap_pc == malloc_pc && regs.rip == malloc_pc + 1 &&
                regs.rax == 0 && regs.rdi == 65682, "wrong malloc boundary after NGS2 query");
    } else {
        const bool options = mode == Mode::bad_ngs2_options;
        require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == ngs2_pc &&
                result.reason == (options ? "unsupported_ngs2_options" : "invalid_platform_call") &&
                regs.rip == ngs2_pc + 1 && regs.rdi == unsigned(options) && regs.rsi == ngs2_output &&
                regs.rax == 0, "wrong NGS2 query rejection");
    }
}

// Replace the pad fixture's unscripted tail. Keep the real linked PLT slots,
// service stubs and guest RETs, but give each allocation a fresh CALL site.
void scalar_allocations(cpu::Engine& engine, MainCall& main, Mode mode) {
    constexpr uint64_t start = 0x802215; // Return from PadOpen.
    require(main.calls.back().return_pc == start, "unexpected pad return");
    main.continuation = LibcContinuation{0x802000, 0x805000, 0x7ffee000, 0x7fff0000, services::Heap::base};
    engine.map(services::Heap::base, services::Heap::capacity, 6);
    for (auto pc : {direct::new_pc, direct::delete_pc})
        engine.write(pc + 1, std::array<uint8_t, 1>{0xc3});
    const auto plt = [&](uint64_t call) {
        std::array<uint8_t, 5> bytes;
        engine.read(call, bytes);
        require(bytes[0] == 0xe8, "missing allocator CALL");
        const std::array<uint8_t, 4> rel{bytes[1], bytes[2], bytes[3], bytes[4]};
        return call + 5 + std::bit_cast<int32_t>(rel);
    };
    const auto allocate = mode == Mode::bypass_new_plt ? direct::new_pc : plt(0x8041f0);
    const auto release = plt(0x804b80);
    std::vector<uint8_t> code;
    auto emit32 = [&](uint32_t value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(value);
        code.insert(code.end(), bytes.begin(), bytes.end());
    };
    auto call = [&](uint64_t target) {
        code.push_back(0xe8);
        emit32(uint32_t(target - (start + code.size() + 4)));
    };
    auto request = [&](uint32_t size, unsigned index) {
        code.push_back(0xbf); // MOV EDI, size
        emit32(size);
        call(allocate);
        code.insert(code.end(), {0x48, 0x89, 0x04, 0x25}); // MOV [output], RAX
        emit32(uint32_t(info_output + index * 8));
    };
    request(8, 0);
    code.insert(code.end(), {0xc6, 0x40, 7, 0x5a}); // Write the last requested byte.
    request(mode == Mode::exhausted_new ? services::Heap::capacity : 0, 1);
    for (unsigned i : {2u, 3u}) {
        request(17, i);
        code.insert(code.end(), {0xc6, 0x40, 16, 0xa5, 0x48, 0x89, 0xc7}); // Write tail, MOV RDI, RAX.
        call(release);
    }
    code.insert(code.end(), {0x31, 0xff}); // DELETE nullptr
    call(release);
    code.insert(code.end(), {0x31, 0xc0, 0x48, 0x83, 0xc4, 8, 0xc3}); // Return zero from main.
    engine.write(start, code);
}

unsigned check(const std::vector<uint8_t>& bytes, Mode mode, Limits limits = {}, bool continue_libc = false,
               bool pinned_return = false) {
    const bool scalar = mode == Mode::scalar_new || mode == Mode::exhausted_new || mode == Mode::bypass_new_plt;
    const bool decoder_budget = mode == Mode::decoder_budget;
    if (decoder_budget) mode = Mode::join;
    const bool bad_join_stack = mode == Mode::bad_join_stack;
    const bool bad_join_free = mode == Mode::bad_join_free;
    const bool missing_delete = mode == Mode::missing_delete;
    const bool tracked = mode == Mode::join_payload || missing_delete;
    const bool join = mode == Mode::join || bad_join_stack || bad_join_free || tracked;
    if (join) mode = Mode::surface_map;
    const bool provide = mode != Mode::unresolved;
    const auto direct_calls = direct::returns(mode);
    const auto protection_calls = protection::returns(mode);
    const auto uds_calls = uds::returns(protection_calls ? Mode::uds_register : mode);
    const auto save_calls = saves::returns(uds_calls ? Mode::save_unmount : mode);
    const auto dialog_calls = dialogs::returns(save_calls ? Mode::save_dialog : mode);
    const auto record_mode = dialog_calls ? Mode::strlcpy : mode;
    const auto record_calls = records::returns(record_mode) + dialog_calls + save_calls + uds_calls +
                              protection_calls + direct_calls + (mode == Mode::surface_map ? 2 : 0) +
                              (mode == Mode::wrong_child_entry || mode == Mode::wrong_fill_extent ? 1 : 0);
    const auto thread_calls = threading::returns(record_calls ? Mode::attr_destroy : mode);
    const auto output_mode = thread_calls ? Mode::all_outputs : mode;
    const auto output_calls = outputs::returns(output_mode) + thread_calls + record_calls;
    const auto mastering_mode = output_calls ? Mode::all_routes : mode;
    const auto mastering_calls = mastering::returns(mastering_mode);
    const auto reverb_mode = mastering_calls ? Mode::reverb_run : mode;
    const auto reverb_calls = reverb::returns(reverb_mode);
    const auto submixer_mode = reverb_calls ? Mode::all_voices : mode;
    const auto submixer_calls = submixer::returns(submixer_mode);
    const bool rack_create = submixer_calls || mode == Mode::sampler_create || mode == Mode::wrong_sampler_output;
    const bool rack_allocate = rack_create || mode == Mode::sampler_allocate;
    const bool rack_query = rack_allocate || mode == Mode::sampler_query;
    const bool create = rack_query || mode == Mode::ngs2_create || mode == Mode::wrong_handle_output;
    const bool allocate = create || mode == Mode::allocate || mode == Mode::wrong_allocation_length;
    const bool ngs2 = allocate || mode == Mode::ngs2_query ||
                      mode == Mode::bad_ngs2_options || mode == Mode::wrong_ngs2_output;
    const bool sysmodule = ngs2 || mode == Mode::sysmodule || mode == Mode::bad_sysmodule_id;
    const bool copy = sysmodule || mode == Mode::copy || mode == Mode::wrong_copy_source ||
                      mode == Mode::wrong_copy_length || mode == Mode::protected_copy;
    const bool info = copy || mode == Mode::pad_info || mode == Mode::wrong_info_output ||
                      mode == Mode::protected_info || mode == Mode::info_budget;
    const bool pad = scalar || info || mode == Mode::pad || mode == Mode::wrong_pad_site ||
                     mode == Mode::wrong_user_output || mode == Mode::protected_output ||
                     mode == Mode::bad_pad_config || mode == Mode::pad_budget;
    const bool user = pad || mode == Mode::user || mode == Mode::bad_priority ||
                      mode == Mode::wrong_user_site || mode == Mode::user_budget || mode == Mode::terminal_fill;
    const bool video = user || mode == Mode::video || mode == Mode::bad_video ||
                       mode == Mode::wrong_video_site || mode == Mode::video_budget;
    const bool intent = video || mode == Mode::intent || mode == Mode::null_intent ||
                        mode == Mode::intent_budget || mode == Mode::bad_reserved || mode == Mode::wrong_intent_site;
    const uint32_t expected_status = mode == Mode::null_intent ? 0x80553804u : 0;
    const bool fills = intent || mode == Mode::main_fills || mode == Mode::wrong_fill;
    const bool constructors = fills || mode == Mode::constructors || mode == Mode::wrong_target ||
                              mode == Mode::constructor_budget;
    const bool corrupt = mode == Mode::bad_argc || mode == Mode::bad_argv || mode == Mode::bad_terminator;
    const bool returning = mode == Mode::main_return || mode == Mode::main_bad_return;
    const bool run_main = fills || mode == Mode::guest_main || mode == Mode::main_budget ||
                          corrupt || returning;
    const bool run_init = constructors || run_main || mode == Mode::dt_init ||
                          mode == Mode::init_budget || mode == Mode::init_fault ||
                          mode == Mode::init_bad_return;
    const bool bind_exit = run_init || mode == Mode::register_callbacks;
    const bool resume = bind_exit || mode == Mode::init_env;
    loader::NativeDependency libc{"libc.prx", "libc", "libc", 0x101, 1, 0x209,
                                  loader::NativeStartup::stateless, {}};
    if (provide) libc.exports.push_back({"bzQExy189ZI", loader::SymbolKind::function, first});
    if (bind_exit) libc.exports.push_back({"8G2LB+A3rzg", loader::SymbolKind::function, on_exit_pc});
    if (constructors) libc.exports.push_back({"8zTFvBIAIN8", loader::SymbolKind::function, fill_pc});
    if (copy) libc.exports.push_back({"Q3VBxCXhUHs", loader::SymbolKind::function, copy_pc});
    if (pad) libc.exports.push_back({"gQX+4GDQjpM", loader::SymbolKind::function, malloc_pc});
    if (scalar) {
        libc.exports.push_back({services::operator_new_nid, loader::SymbolKind::function, direct::new_pc});
        libc.exports.push_back({services::operator_delete_nid, loader::SymbolKind::function, direct::delete_pc});
    }
    if (mode == Mode::surface_map) {
        libc.exports.push_back({"Ovb2dSJOAuE", loader::SymbolKind::function, direct::compare_pc});
        libc.exports.push_back({"fJnpuVVBbKk", loader::SymbolKind::function, direct::new_pc});
        libc.exports.push_back({"a-z7wxuYO2E", loader::SymbolKind::function, direct::release_pc});
        libc.exports.push_back({"gjLRZgfb3i0", loader::SymbolKind::function, direct::destroy_pc});
        if (tracked) libc.exports.push_back({"z+P+xCnWLBk", loader::SymbolKind::function, direct::delete_pc});
        if (join) {
            libc.exports.push_back({"YvmY5Jf0VYU", loader::SymbolKind::function, direct::join_pc});
            libc.exports.push_back({"np6xXcXEnXE", loader::SymbolKind::function, direct::self_pc});
        }
        libc.exports.push_back({"tIhsqj0qsFE", loader::SymbolKind::function, direct::free_pc});
        libc.exports.push_back({"Y7aJ1uydPMo", loader::SymbolKind::function, direct::realloc_pc});
    }
    if (mode == Mode::surface_map || mode == Mode::wrong_child_entry) {
        libc.exports.push_back({"dGYo9mE8K2A", loader::SymbolKind::function, direct::construct_pc});
        libc.exports.push_back({"xZqiZvmcp9k", loader::SymbolKind::function, direct::launch_pc});
    }
    if (direct_calls >= 2)
        libc.exports.push_back({"xEszJVGpybs", loader::SymbolKind::function, direct::calls[1].trap_pc});
    if (record_mode == Mode::strlcpy)
        libc.exports.push_back({"SfQIZcqvvms", loader::SymbolKind::function, records::strlcpy_pc});
    auto read = [&](std::string_view name) -> std::optional<std::vector<uint8_t>> {
        if (name == "eboot.bin") return bytes;
        return {};
    };
    loader::LinkOptions options{.native_dependencies = {libc}};
    if (intent) {
        options.native_dependencies.push_back({"libSceNpGameIntent.prx", "libSceNpGameIntent",
            "libSceNpGameIntent", 0x101, 1, 0x209, loader::NativeStartup::stateless,
            {{"m87BHxt-H60", loader::SymbolKind::function, intent_pc}}});
        options.native_dependencies.push_back({"libSceVideoOut.prx", "libSceVideoOut", "libSceVideoOut",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
    }
    if (video) {
        options.native_dependencies.back().exports.push_back({"Up36PTk687E", loader::SymbolKind::function, video_pc});
        if (mode == Mode::surface_map || mode == Mode::wrong_buffer_count) {
            options.native_dependencies.back().exports.push_back({"PjS5uASwcV8", loader::SymbolKind::function,
                                                                    direct::attribute_pc});
            options.native_dependencies.back().exports.push_back({"rKBUtgRrtbk", loader::SymbolKind::function,
                                                                    direct::buffers_pc});
        }
        options.native_dependencies.push_back({"libSceUserService.prx", "libSceUserService", "libSceUserService",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
    }
    if (user) {
        options.native_dependencies.back().exports.push_back({"j3YMu1MVNNo", loader::SymbolKind::function, user_pc});
        if (pad)
            options.native_dependencies.back().exports.push_back({"CdWp0oHWGr0", loader::SymbolKind::function,
                                                                    initial_user_pc});
        options.native_dependencies.push_back({"libScePad.prx", "libScePad", "libScePad",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
    }
    if (pad) {
        options.native_dependencies.back().exports = {
            {"hv1luiJrqQM", loader::SymbolKind::function, pad_init_pc},
            {"xk0AcarP3V4", loader::SymbolKind::function, pad_open_pc}};
        if (info)
            options.native_dependencies.back().exports.push_back({"gjP9-KQzoUk", loader::SymbolKind::function,
                                                                    pad_info_pc});
        options.native_dependencies.push_back({"libSceSysmodule.prx", "libSceSysmodule", "libSceSysmodule",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        if (sysmodule)
            options.native_dependencies.back().exports.push_back({"g8cM39EUZ6o", loader::SymbolKind::function,
                                                                    sysmodule_pc});
        options.native_dependencies.push_back({"libSceNgs2.prx", "libSceNgs2", "libSceNgs2",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        if (ngs2)
            options.native_dependencies.back().exports.push_back({"pgFAiLR5qT4", loader::SymbolKind::function,
                                                                    ngs2_pc});
        if (create)
            options.native_dependencies.back().exports.push_back({"koBbCMvOKWw", loader::SymbolKind::function,
                                                                    ngs2_create_pc});
        if (rack_query)
            options.native_dependencies.back().exports.push_back({"0eFLVCfWVds", loader::SymbolKind::function,
                                                                    rack_query_pc});
        if (rack_create)
            options.native_dependencies.back().exports.push_back({"cLV4aiT9JpA", loader::SymbolKind::function,
                                                                    rack_create_pc});
        if (submixer_calls >= 5)
            options.native_dependencies.back().exports.push_back({"M4LYATRhRUE", loader::SymbolKind::function,
                                                                    submixer::info_pc});
        if (submixer_calls >= 6 || mode == Mode::wrong_voice_output)
            options.native_dependencies.back().exports.push_back({"MwmHz8pAdAo", loader::SymbolKind::function,
                                                                    submixer::voice_pc});
        if (submixer::controls(submixer_mode) || mode == Mode::bad_voice_command)
            options.native_dependencies.back().exports.push_back({"uu94irFOGpA", loader::SymbolKind::function,
                                                                    submixer::control_pc});
        if (reverb_mode == Mode::reverb_run || mode == Mode::bad_reverb_event)
            options.native_dependencies.back().exports.push_back({"AbYvTOZ8Pts", loader::SymbolKind::function,
                                                                    reverb::run_pc});
        options.native_dependencies.push_back({"libkernel.prx", "libkernel", "libkernel",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        threading::bind_services(thread_calls, options.native_dependencies.back());
        if (protection_calls >= 3)
            options.native_dependencies.back().exports.push_back({"vSMAm3cxYTY", loader::SymbolKind::function,
                                                                    protection::pc});
        if (direct_calls)
            options.native_dependencies.back().exports.push_back({"B+vc2AO2Zrc", loader::SymbolKind::function,
                                                                    direct::calls[0].trap_pc});
        if (direct_calls >= 3)
            options.native_dependencies.back().exports.push_back({"NcaWUxfMNIQ", loader::SymbolKind::function,
                                                                    direct::calls[2].trap_pc});
        if (mode == Mode::surface_map)
            options.native_dependencies.back().exports.push_back({"BNowx2l588E", loader::SymbolKind::function,
                                                                    direct::frequency_pc});
        dialogs::add_dependencies(options, dialog_calls);
        saves::bind_services(save_calls, options);
        uds::add_dependency(uds_calls, options);
        options.native_dependencies.push_back({"libSceAgc.prx", "libSceAgc", "libSceAgc",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        for (unsigned i = 4; i < std::min(protection_calls, 8u); ++i)
            options.native_dependencies.back().exports.push_back({protection::agc_nids[i - 4],
                loader::SymbolKind::function, protection::calls[i].trap_pc});
        if (mode == Mode::surface_map || mode == Mode::wrong_shader_thunk)
            options.native_dependencies.back().exports.push_back({"f3dg2CSgRKY", loader::SymbolKind::function,
                                                                    direct::shader_pc});
        options.native_dependencies.push_back({"libSceAgcDriver.prx", "libSceAgcDriver", "libSceAgcDriver",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        if (protection_calls == 9)
            options.native_dependencies.back().exports.push_back({"AOLcoIkQDgM", loader::SymbolKind::function,
                                                                    protection::registration_pc});
        if (direct_calls >= 8)
            options.native_dependencies.back().exports.push_back({"F0ZXt5q0ZTA", loader::SymbolKind::function,
                                                                    direct::calls[7].trap_pc});
        if (direct_calls >= 9)
            options.native_dependencies.back().exports.push_back({"uJziRsODk1c", loader::SymbolKind::function,
                                                                    direct::calls[8].trap_pc});
        options.native_dependencies.push_back({"libSceSystemService.prx", "libSceSystemService", "libSceSystemService",
            0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        if (mode == Mode::surface_map || mode == Mode::wrong_fill_byte)
            options.native_dependencies.back().exports.push_back({"rPo6tV8D9bM", loader::SymbolKind::function,
                                                                    direct::status_pc});
    }
    auto plan = loader::plan_typed("eboot.bin", read, options);
    const auto process = verify_native_process(plan, bytes);
    const auto prefix = process.environment;
    // Independent LLD map and disassembly of the --libc variant in native.py.
    if (!constructors) require(prefix.slot == 0x8062d0, "wrong first slot");
    const auto entry_binding = std::ranges::find(plan.bindings, prefix.slot, &loader::Binding::target);
    const auto exit_binding = std::ranges::find(plan.bindings, prefix.slot + 8, &loader::Binding::target);
    require(prefix.resume_pc == 0x802019 && plan.bindings.size() == (pad ? 66 : user ? 7 : video ? 6 : intent ? 5 : constructors ? 3 : 2) &&
            entry_binding != plan.bindings.end() && exit_binding != plan.bindings.end() &&
            entry_binding->deferred == !provide && exit_binding->deferred == !bind_exit &&
            exit_binding->symbol == "8G2LB+A3rzg#D#E",
            "unexpected native imports");

    auto engine = cpu::unicorn();
    if (protection_calls >= 6) services::Defaults::map(*engine);
    const auto& main = plan.modules.front();
    if (mode == Mode::surface_map)
        require(std::ranges::any_of(main.module.segments, [&](const auto& segment) {
            const auto start = main.bias + segment.vaddr;
            return (segment.flags & 7) == 5 && start <= direct::thread_vtable &&
                   direct::release_return < start + segment.filesz;
        }), "thread vtable and child must be in readable executable text");
    for (const auto& s : main.module.segments) {
        auto address = main.bias + s.vaddr;
        const auto page_start = address & ~4095ull;
        const auto page_end = (address + s.memsz + 4095) & ~4095ull;
        engine->map(page_start, page_end - page_start, s.flags);
        engine->write(address, std::span(bytes).subspan(s.offset, s.filesz));
    }
    PreparedStartup startup;
    relocate(*engine, plan, startup);
    install_native_process(*engine, process, 0x7fff0000, 8192, callbacks, startup);
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> data;
        require(engine->memory().read(address, data) == cpu::CopyResult::ok, "unreadable word");
        return std::bit_cast<uint64_t>(data);
    };
    if (resume) {
        startup.entry.rax = 0x5678;
        startup.init_env = InitEnv{first, prefix.resume_pc};
        engine->write(first + 1, std::array<uint8_t, 1>{0xc3});
    }
    if (bind_exit) {
        require(plan.blockers.empty() && exit_binding->decision == loader::BindingDecision::bound,
                "expected a bound callback import");
        const auto verified = verify_atexit_prefix(plan, bytes);
        require(verified.slot == prefix.slot + 8 && verified.callback == 0x802069 &&
                verified.first_return == 0x802021 && verified.init_pc == 0x80202d, "wrong atexit prefix");
        // A padded DT_INIT call has a different PC from the registration return.
        auto padded = bytes;
        padded[0x102d] = 0x90;
        padded[0x102e] = 0xe8;
        auto delta = std::bit_cast<std::array<uint8_t, 4>>(uint32_t(*main.module.init - 0x2033));
        std::copy(delta.begin(), delta.end(), padded.begin() + 0x102f);
        const auto aligned = verify_atexit_prefix(plan, padded);
        require(aligned.registration_return == 0x80202d && aligned.init_pc == 0x80202e,
                "lost registration return before aligned DT_INIT");
        // Entry starts at file offset 0x1000. Change one displacement at a time.
        auto bad = bytes;
        // Subtract from the full CALL displacement. The extended fixture
        // can place consecutive PLT entries across a 256-byte boundary.
        std::array<uint8_t, 4> displacement{};
        std::copy_n(bad.begin() + 0x1029, 4, displacement.begin());
        displacement = std::bit_cast<decltype(displacement)>(std::bit_cast<uint32_t>(displacement) - 16u);
        std::copy(displacement.begin(), displacement.end(), bad.begin() + 0x1029);
        reject(verify_atexit_prefix, plan, bad, "native_atexit_slot_mismatch");
        bad = bytes;
        // The writable import table moves when the generated text grows.
        displacement = std::bit_cast<decltype(displacement)>(uint32_t(prefix.slot - 0x802028));
        std::copy(displacement.begin(), displacement.end(), bad.begin() + 0x1024);
        reject(verify_atexit_prefix, plan, bad, "native_text_unverified");
        try {
            verify_callback_prefix(plan, bytes);
            throw std::runtime_error("accepted bound callback import");
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) != "native_callback_not_deferred") throw;
        }
        startup.atexit = AtexitSite{on_exit_pc, {{verified.first_return, callbacks + 1},
                                                 {verified.registration_return, verified.callback}},
                                    verified.init_pc};
        // INT3, mov %r11d,%eax, ret
        engine->write(on_exit_pc, std::array<uint8_t, 5>{0xcc, 0x44, 0x89, 0xd8, 0xc3});
    }
    if (run_init) {
        const auto init = main.bias + main.module.init.value();
        require(init == 0x80206a && startup.constructors.empty(), "wrong DT_INIT ownership");
        startup.dt_init = DtInit{init, startup.entry.rip + 50};
    }
    if (run_main) {
        startup.main_call = verify_main_call(plan, bytes);
        if (corrupt) {
            const auto offset = mode == Mode::bad_argc ? 0 : mode == Mode::bad_argv ? 8 : 16;
            engine->write(startup.entry.rdi + offset,
                          std::bit_cast<std::array<uint8_t, 8>>(uint64_t(offset == 16)));
        }
        require(startup.main_call->address == 0x802041 && startup.main_call->return_pc == 0x80203f,
                "wrong main transfer");
        auto bad = bytes;
        // Preserve argc/argv in R12/R13 and set up main in reverse order.
        bad.at(0x1005) = 0x55;
        bad.at(0x1007) = 0x54;
        bad.at(0x100c) = 0x27;
        bad.at(0x1012) = 0x6f;
        constexpr uint8_t alternate[]{0x33, 0xd2, 0x49, 0x8b, 0xf5, 0x41, 0x8b, 0xfc};
        std::copy(std::begin(alternate), std::end(alternate), bad.begin() + 0x1032);
        const auto reordered = verify_main_call(plan, bad);
        require(reordered.address == startup.main_call->address &&
                reordered.return_pc == startup.main_call->return_pc, "wrong reordered main transfer");
        bad = bytes;
        bad.at(0x1034) ^= 8; // Change the register supplying argc.
        reject(verify_main_call, plan, bad, "native_main_unverified");
        bad = bytes;
        const auto offset = std::bit_cast<std::array<uint8_t, 4>>(uint32_t(prefix.slot - 0x80203f));
        std::copy(offset.begin(), offset.end(), bad.begin() + 0x103b);
        reject(verify_main_call, plan, bad, "native_text_unverified");
    }
    if (constructors) {
        // Fixed .org offsets in the extended fixture. The PLT lives on a
        // separate executable page above the constructor bodies.
        engine->map(scratch, pad ? 8192 : 4096, 6);
        engine->write(fill_pc + 1, std::array<uint8_t, 1>{0xc3});
        auto& init = *startup.dt_init;
        init.indirect_call = 0x802090;
        init.text_begin = 0x802000;
        init.text_end = init.text_begin;
        for (const auto& segment : main.module.segments)
            if ((segment.flags & 3) == 1)
                init.text_end = std::max(init.text_end, main.bias + segment.vaddr + segment.filesz);
        if (mode == Mode::surface_map)
            require(init.text_begin <= direct::child_entry && direct::release_return < init.text_end,
                    "child entry or release site outside constructor text");
        init.targets = {0x8020b0, 0x8020e0};
        if (mode == Mode::wrong_target) init.targets[1] = init.targets[0];
        init.services = {fill_pc};
        if (fills) {
            std::array<uint8_t, 16> sentinels;
            sentinels.fill(0xa5);
            engine->write(scratch + 16, sentinels);
            startup.main_call->zero_fills = {{0x802115, scratch + 17, 3}, {0x802126, scratch + 26, 5}};
        }
    }
    if (intent) {
        engine->write(intent_pc + 1, std::array<uint8_t, 1>{0xc3});
        // The guest writes only the size. Test the final byte of the reserved range.
        if (mode == Mode::bad_reserved) engine->write(params + 39, std::array<uint8_t, 1>{1});
        startup.main_call->intent = GameIntentCall{intent_pc, 0x80213d, 0x7ffeff88, params};
        if (mode == Mode::wrong_intent_site) ++startup.main_call->intent->return_pc;
        if (mode == Mode::null_intent) {
            startup.main_call->intent->parameter = 0;
            engine->write(scratch + 0x70, std::bit_cast<std::array<uint8_t, 4>>(expected_status));
        }
    }
    if (video) {
        engine->write(video_pc + 1, std::array<uint8_t, 1>{0xc3});
        std::array<uint8_t, 8> guard;
        guard.fill(0xa5);
        engine->write(priority, guard);
        startup.main_call->video = VideoOutCall{video_pc, 0x802165, 0x7ffeff88, {0x80218d, priority, 4}};
        if (mode == Mode::wrong_video_site) ++startup.main_call->video->return_pc;
    }
    if (user) {
        engine->write(user_pc + 1, std::array<uint8_t, 1>{0xc3});
        startup.main_call->user_service = UserServiceCall{user_pc, 0x8021b5, 0x7ffeff88};
        if (mode == Mode::wrong_user_site) ++startup.main_call->user_service->return_pc;
        if (mode == Mode::terminal_fill) {
            auto& ranges = startup.main_call->continuation.emplace(
                LibcContinuation{0x802000, 0x803000, 0x7ffee000, 0x7fff0000, direct::recycled});
            ranges.stack_fill_run = PlatformCall{Service::fill_run, fill_pc, 0x8021f5, 0x7ffeff88,
                                                0x7ffeff90, 7, 8, 8};
        }
    }
    if (pad) {
        for (auto pc : {pad_init_pc, initial_user_pc, pad_open_pc})
            engine->write(pc + 1, std::array<uint8_t, 1>{0xc3});
        engine->write(user_output, std::bit_cast<std::array<uint8_t, 8>>(0xa5a5a5a5a5a5a5a5ull));
        const auto output = mode == Mode::protected_output ? 0x802000 : user_output;
        auto& calls = startup.main_call->calls;
        calls = {{Service::pad_init, pad_init_pc, 0x8021d5, 0x7ffeff88, 0},
                 {Service::initial_user, initial_user_pc, 0x8021ea, 0x7ffeff88, output},
                 {Service::pad_open, pad_open_pc, 0x802215, 0x7ffeff88, 0}};
        if (mode == Mode::wrong_pad_site) ++calls.front().return_pc;
        if (info) {
            engine->write(pad_info_pc + 1, std::array<uint8_t, 1>{0xc3});
            std::array<uint8_t, 32> guard;
            guard.fill(0xa5);
            engine->write(info_output - 2, guard);
            const auto address = mode == Mode::protected_info ? 0x802000 : info_output;
            calls.push_back({Service::pad_info, pad_info_pc, 0x802235, 0x7ffeff88, address});
            if (mode == Mode::wrong_info_output) ++calls.back().output;
            if (copy) {
                engine->write(copy_pc + 1, std::array<uint8_t, 1>{0xc3});
                engine->write(copy_output - 2, guard);
                const auto dst = mode == Mode::protected_copy ? 0x802000 : copy_output;
                const auto src = info_output + (mode == Mode::wrong_copy_source);
                const uint64_t length = mode == Mode::wrong_copy_length ? 27 : 28;
                calls.push_back({Service::copy, copy_pc, 0x802265, 0x7ffeff88, dst, src, length});
            }
        }
    }
    if (sysmodule) {
        auto& calls = startup.main_call->calls;
        engine->write(sysmodule_pc + 1, std::array<uint8_t, 1>{0xc3});
        calls.push_back({Service::sysmodule, sysmodule_pc, 0x80228d, 0x7ffeff88, 0});
        std::array<uint8_t, 72> guard;
        guard.fill(0xa5);
        engine->write(ngs2_output - 8, guard);
        if (ngs2) {
            engine->write(ngs2_pc + 1, std::array<uint8_t, 1>{0xc3});
            calls.push_back({Service::ngs2_query, ngs2_pc, 0x8022ad, 0x7ffeff88, ngs2_output});
            if (mode == Mode::wrong_ngs2_output) ++calls.back().output;
        }
    }
    if (allocate) {
        engine->map(services::Heap::base, services::Heap::capacity, 6);
        engine->write(malloc_pc + 1, std::array<uint8_t, 1>{0xc3});
        auto& calls = startup.main_call->calls;
        calls.push_back({Service::allocate, malloc_pc, 0x8022d5, 0x7ffeff88, 0, 0, 65682});
        if (mode == Mode::wrong_allocation_length) ++calls.back().length;
    }
    if (create) {
        engine->write(ngs2_create_pc + 1, std::array<uint8_t, 1>{0xc3});
        std::array<uint8_t, 24> guard;
        guard.fill(0xa5);
        engine->write(ngs2_handle - 8, guard);
        auto& calls = startup.main_call->calls;
        calls.push_back({Service::ngs2_create, ngs2_create_pc, 0x802305, 0x7ffeff88, ngs2_handle, ngs2_output});
        if (mode == Mode::wrong_handle_output) ++calls.back().output;
    }
    if (rack_query) {
        std::array<uint8_t, 16> guard;
        guard.fill(0xa5);
        engine->write(sampler_output, guard);
        engine->write(rack_query_pc + 1, std::array<uint8_t, 1>{0xc3});
        auto& calls = startup.main_call->calls;
        calls.push_back({Service::rack_query, rack_query_pc, 0x802335, 0x7ffeff88, ngs2_output, 4096});
        if (rack_allocate)
            calls.push_back({Service::allocate, malloc_pc, 0x802365, 0x7ffeff88, 0, 0, 4278});
        if (rack_create) {
            engine->write(rack_create_pc + 1, std::array<uint8_t, 1>{0xc3});
            calls.push_back({Service::rack_create, rack_create_pc, 0x8023a5, 0x7ffeff88,
                             sampler_output, ngs2_output, 4096});
            if (mode == Mode::wrong_sampler_output) ++calls.back().output;
        }
    }
    if (submixer_calls) submixer::prepare(submixer_mode, *engine, startup.main_call->calls);
    if (reverb_calls) reverb::prepare(reverb_mode, *engine, startup.main_call->calls);
    if (mastering_calls) mastering::prepare(mastering_mode, *engine, startup.main_call->calls);
    if (output_calls) outputs::prepare(output_mode, *engine, startup.main_call->calls);
    if (thread_calls) threading::prepare(thread_calls, *engine, startup.main_call->calls);
    if (record_calls) records::prepare(record_mode, *engine, startup.main_call->calls);
    if (dialog_calls) dialogs::prepare(dialog_calls, *engine, startup.main_call->calls);
    if (save_calls) saves::prepare(save_calls, *engine, startup.main_call->calls);
    if (uds_calls) uds::prepare(uds_calls, *engine, startup.main_call->calls);
    if (protection_calls) protection::prepare(protection_calls, *engine, startup.main_call->calls);
    if (direct_calls) {
        auto& calls = startup.main_call->calls;
        direct::prepare(direct_calls, *engine, calls);
        // The generated guest calls frequency before status. Supply the
        // opposite registration order and retain both exact caller frames.
        if (direct_calls == direct::calls.size()) {
            auto frequency = std::ranges::find(calls, direct::frequency_pc, &PlatformCall::trap_pc);
            require(frequency != calls.end() && frequency + 1 != calls.end() &&
                    (frequency + 1)->trap_pc == direct::status_pc, "missing independent imports");
            std::iter_swap(frequency, frequency + 1);
        }
    }
    std::optional<PlatformCall> callback;
    if (mode == Mode::surface_map || mode == Mode::wrong_callback_slot) {
        callback = direct::callback_site(*engine, plan);
        auto& sites = startup.main_call->calls;
        if (mode == Mode::wrong_callback_slot) {
            // Skip the two full-size surfaces and reject a mismatched eager slot.
            engine->write(direct::bad_group, std::array<uint8_t, 1>{4});
            auto wrong = *callback;
            wrong.options += 8;
            sites.push_back(wrong);
        } else {
            const auto fill = std::ranges::find(sites, direct::byte_fill.return_pc, &PlatformCall::return_pc);
            require(fill != sites.end(), "missing callback predecessor");
            // The preceding 230-byte workspace has ten bytes of alignment padding.
            const auto guard = std::bit_cast<std::array<uint8_t, 8>>(direct::heap_guard);
            engine->write(direct::callback_result - 8, guard);
            engine->write(direct::callback_result + direct::callback_size, guard);
            sites.insert(fill + 1, {*callback, direct::callback_zero});
        }
    }
    if (mode == Mode::wrong_fill_extent) direct::prepare_bad_extent(*engine, startup.main_call->calls);
    if (mode == Mode::wrong_child_entry) direct::prepare_bad_entry(*engine, startup.main_call->calls);
    if (mode == Mode::wrong_shader_thunk) direct::prepare_bad_thunk(*engine, startup.main_call->calls);
    if (mode == Mode::wrong_repeat_output || mode == Mode::wrong_surface_length) {
        auto rejected = direct::calls[direct_calls];
        if (mode == Mode::wrong_repeat_output) rejected.output += 4;
        else --rejected.length;
        startup.main_call->calls.push_back(rejected);
    }
    if (join) {
        auto& entry = *startup.main_call;
        if (decoder_budget)
            entry.decoder = decltype(entry.decoder)::value_type{SampleDecoder{0x804b40, 0, 0, 0, 0, {}}};
        const auto slot = std::ranges::find(entry.calls, direct::free_pc, &PlatformCall::trap_pc);
        require(slot != entry.calls.end(), "missing join slot");
        engine->write(direct::join_pc + 1, std::array<uint8_t, 1>{0xc3});
        engine->write(direct::self_pc + 1, std::array<uint8_t, 1>{0xc3});
        entry.join = PlatformCall{Service::thread_join, direct::join_pc, 0x804b15, slot->rsp, 0};
        if (tracked) {
            // One worker owns the existing 16-byte operator new result.
            // Both paths reach the sentinel with exactly the same stack.
            engine->write(direct::extra + 0xf78, std::array<uint8_t, 1>{uint8_t(missing_delete ? 2 : 1)});
            engine->write(direct::delete_pc + 1, std::array<uint8_t, 1>{0xc3});
            entry.worker_delete = PlatformCall{Service::operator_delete, direct::delete_pc, 0x804b85,
                                              88, direct::recycled - 16, direct::child_entry, 16};
            auto destroy = std::ranges::find(entry.calls, direct::destroy_pc, &PlatformCall::trap_pc);
            require(destroy != entry.calls.end(), "missing first worker");
            entry.calls.erase(destroy + 1, entry.calls.end());
        } else entry.calls.erase(slot, entry.calls.end());
        entry.continuation = LibcContinuation{0x800000, 0x805000, 0x7ffec000, 0x7fff0000, direct::recycled};
    }
    if (continue_libc) {
        auto& main = *startup.main_call;
        auto release = std::ranges::find(main.calls, direct::free_pc, &PlatformCall::trap_pc);
        require(release != main.calls.end(), "missing generated free");
        release->before_free = [](cpu::Engine&, uint64_t address, uint64_t size) {
            return address == direct::recycled && size == 16;
        };
        main.texture.emplace().release = *release;
        if (pinned_return) main.launch_calls.push_back(*(release + 2));
        main.calls.erase(release + 1, main.calls.end());
        main.continuation = LibcContinuation{0x800000, 0x805000, 0x7ffec000, 0x7fff0000, direct::recycled};
    }
    if (scalar) scalar_allocations(*engine, *startup.main_call, mode);
    if (mode == Mode::pad || mode == Mode::wrong_user_output || mode == Mode::pad_budget) {
        // The ordinary linked CALL/PLT path should validate the frame itself.
        // Wrong arguments and budget stops must retain their original behavior.
        startup.main_call->stack_begin = 0x7ffee000;
        for (auto& call : startup.main_call->calls)
            call = ordered_import(call.service, call.trap_pc, call.output, call.source, call.length, call.options);
    }
    Result result;
    run_prepared(*engine, startup, result, limits,
                 std::chrono::steady_clock::now() + std::chrono::seconds(1));
    if (scalar) {
        constexpr auto base = services::Heap::base;
        const auto& r = result.exit.state;
        if (!limits.dynamic_agc || mode == Mode::bypass_new_plt) {
            require(result.exit.reason == cpu::Reason::service && result.reason == "service_boundary" &&
                    result.exit.trap_pc == direct::new_pc && result.return_pc == 0x80221f &&
                    r.rdi == 8 && r.rsp == 0x7ffeff88 && !result.continued_libc_calls &&
                    !result.allocation && !word(info_output), "unchecked scalar new returned");
        } else if (mode == Mode::exhausted_new) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "operator_new_exhausted" &&
                    result.continued_libc_calls == 1 && result.allocation == base &&
                    word(info_output) == base && !word(info_output + 8), "exhausted scalar new returned");
        } else {
            require(result.exit.reason == cpu::Reason::stopped && result.reason == "main_returned" &&
                    r.rip == 0x80203f && r.rsp == 0x7ffeffa0 && r.fs == main_thread_fs && !r.rax &&
                    result.continued_libc_calls == 7 && !result.continued_platform_calls && !result.allocation &&
                    word(info_output) == base && word(info_output + 8) == base + 16 &&
                    word(info_output + 16) == base + 32 && word(info_output + 24) == base + 32 &&
                    (word(base) >> 56) == 0x5a && (word(base + 48) & 0xff) == 0xa5,
                    "wrong scalar allocation, reuse or main return");
        }
        return result.dispatches;
    }
    if (join) {
        if (decoder_budget) {
            require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                    result.exit.state.rip == 0x804b40 && result.exit.state.fs == direct::child_fs &&
                    result.dispatches == limits.max_dispatches && result.continued_libc_calls == 1 &&
                    !result.joined_workers && !result.decoded_streams && !result.continued_platform_calls,
                    "decoder stop on final dispatch did not preserve worker and budget");
            return result.dispatches;
        }
        // After _Launch the parent writes byte 16. Only the joined child may
        // reach the write to byte 17 immediately following its _Release RET.
        require((word(direct::parent_marker) & 0xffff) == 0x0101 &&
                (word(direct::parent_marker + direct::output_stride) & 0xffff) == (tracked ? 0xa5a5 : 0xa501),
                "join did not resume exactly the selected worker");
        require(result.joined_workers == unsigned(!bad_join_stack && !bad_join_free && !missing_delete) && !result.decoded_streams,
                "worker progress counted before the parent returned");
        const auto& r = result.exit.state;
        if (missing_delete) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_join_return" &&
                    r.fs == direct::child_fs && r.rsp == direct::child_rsp + 8 && r.rip == 0x80203f &&
                    result.continued_libc_calls == 3 && !result.continued_platform_calls,
                    "resumed parent without callable cleanup");
        } else if (bad_join_stack) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_join_return" &&
                    !result.continued_platform_calls && r.fs == direct::child_fs,
                    "accepted wrong worker return stack");
        } else if (bad_join_free) {
            require(result.exit.reason == cpu::Reason::service && result.exit.trap_pc == direct::free_pc &&
                    result.continued_libc_calls == 1 && !result.continued_platform_calls &&
                    r.fs == direct::child_fs && r.rdi == direct::recycled, "accepted parent allocation in worker free");
        } else {
            if (tracked) require(!result.allocation, "deleted callable still reported live");
            require(result.continued_libc_calls == (tracked ? 4u : 3u) && word(direct::child_rsp - 8) == UINT64_MAX &&
                    (tracked || word(direct::child_rsp + direct::worker_stride - 8) == direct::child_rsp + direct::worker_stride),
                    "joined worker did not fill its own stack");
            require(result.exit.reason == cpu::Reason::stopped && result.reason == "main_returned" &&
                    result.continued_platform_calls == 1 && r.rip == 0x80203f &&
                    r.rsp == 0x7ffeffa0 && r.fs == main_thread_fs && !r.rax,
                    "join did not resume parent with success");
        }
        return result.dispatches;
    }
    if (continue_libc) {
        require(result.execution_slices == (limits.upload_slices ? 2 : 1) &&
                result.verified_releases == 1 && result.continued_libc_calls == (pinned_return ? 1u : 2u) &&
                result.continued_platform_calls == unsigned(pinned_return) &&
                result.allocation == direct::replacement && result.reason == "service_boundary" &&
                result.exit.trap_pc == fill_pc && result.return_pc == 0x804ab5,
                "expected checked release, resumed malloc, fresh realloc and unsupported fill");
        return result.dispatches;
    }
    if (mode == Mode::terminal_fill) {
        require(result.exit.reason == cpu::Reason::stopped && result.reason == "main_returned" &&
                result.exit.state.rip == 0x80203f && result.exit.state.rsp == 0x7ffeffa0 &&
                result.main_services == 7 && result.continued_libc_calls == 1 &&
                !result.extra_fills && !result.verified_releases && word(0x7ffeff90) == 0x0707070707070707,
                "continued fill did not preserve main return or exact service counts");
        return result.dispatches;
    }
    require(!result.verified_releases && !result.continued_libc_calls, "unexpected continuation");
    if (callback) direct::verify_callback(*callback, result, engine->memory(), mode == Mode::wrong_callback_slot);
    if (constructors) {
        const bool both = fills || mode == Mode::constructors;
        require(result.dt_init_entered && result.dt_init_returned == both &&
                result.constructors_returned == (both ? 2 : 1) && result.constructor_services == 1 &&
                word(scratch) == (both ? 0x2211 : 0x11), "wrong constructor order or service count");
        if (video) {
            const auto& regs = result.exit.state;
            const bool outer_frame = mode == Mode::surface_map || mode == Mode::wrong_buffer_count ||
                                     mode == Mode::wrong_shader_thunk || mode == Mode::wrong_fill_byte ||
                                     mode == Mode::wrong_child_entry || mode == Mode::wrong_fill_extent;
            const auto expected_rsp = mode == Mode::wrong_callback_slot ? direct::callback_rsp :
                                      outer_frame ? direct::attribute_rsp :
                                      direct_calls >= 16 ? direct::nested_rsp : 0x7ffeff88;
            require(result.main_entered && result.game_intent_returned && regs.rsp == expected_rsp,
                    "wrong VideoOut frame");
            if (pad) {
                const bool initialized = mode != Mode::wrong_pad_site;
                const bool opened = info || mode == Mode::pad;
                const bool queried = opened || mode == Mode::pad_budget || mode == Mode::bad_pad_config;
                const bool returned = copy || mode == Mode::pad_info;
                const bool copied = sysmodule || mode == Mode::copy;
                const bool loaded = ngs2 || mode == Mode::sysmodule;
                const bool sized = allocate || mode == Mode::ngs2_query;
                const bool allocated = create || mode == Mode::allocate;
                const bool created = rack_query || mode == Mode::ngs2_create;
                const bool sampler = submixer_calls || mode == Mode::sampler_create;
                const unsigned extra_fills = mode == Mode::surface_map ? 2 : 0;
                const unsigned count = 6 + initialized + queried + opened + returned +
                                       copied + loaded + sized + allocated + created +
                                       rack_query + rack_allocate + sampler + submixer_calls + reverb_calls +
                                       mastering_calls + output_calls;
                if (result.main_services != count)
                    std::cerr << "case " << unsigned(mode) << " returned " << result.main_services
                              << " of " << count << ", stop " << result.reason << " at "
                              << result.return_pc.value_or(result.exit.state.rip) << '\n';
                require(result.user_service_priority == 700 && result.pad_initialized == initialized &&
                        result.pad_info_returned == returned && result.copied == copied &&
                        result.ngs2_loaded == loaded && result.ngs2_queried == sized &&
                        result.allocation.has_value() == allocated && result.ngs2_handle.has_value() == created &&
                        result.sampler_queried == rack_query && result.sampler_handle.has_value() == sampler &&
                        result.extra_fills == extra_fills && result.main_services == count + extra_fills &&
                        word(user_output) == (queried ? 0xa5a5a5a500000001ull : 0xa5a5a5a5a5a5a5a5ull),
                        "wrong platform state or user output extent");
                if (info) {
                    std::array<uint8_t, 32> expected, actual;
                    expected.fill(0xa5);
                    if (returned) {
                        constexpr std::array<uint8_t, 28> record{
                            0xa4, 0x70, 0x33, 0x42, 0x80, 7, 0x38, 4, 13, 13, 0, 1, 1};
                        std::copy(record.begin(), record.end(), expected.begin() + 2);
                    }
                    require(result.initial_user == 1 && result.pad_handle == 1 &&
                            engine->memory().read(info_output - 2, actual) == cpu::CopyResult::ok &&
                            actual == expected, "wrong controller information extent or contents");
                    if (copy) {
                        if (!copied) expected.fill(0xa5);
                        require(engine->memory().read(copy_output - 2, actual) == cpu::CopyResult::ok &&
                                actual == expected, "wrong memcpy extent or contents");
                        if (sysmodule) {
                            if (mode == Mode::wrong_callback_slot) direct::verify_surface(mode, result, engine->memory());
                            else if (mode == Mode::wrong_fill_extent) direct::verify_bad_extent(result, engine->memory());
                            else if (mode == Mode::wrong_child_entry) direct::verify_bad_entry(result, *engine);
                            else if (mode == Mode::wrong_fill_byte) direct::verify_bad_fill(result, engine->memory());
                            else if (mode == Mode::wrong_shader_thunk) direct::verify_bad_thunk(result, *engine);
                            else if (mode == Mode::wrong_buffer_count) direct::verify_bad_group(result, *engine);
                            else if (mode == Mode::wrong_surface_length) direct::verify_surface(mode, result, engine->memory());
                            else if (protection_calls) protection::verify(mode, result, *engine);
                            else verify_ngs2(mode, result, engine->memory());
                        } else if (copied) {
                            require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                                    result.target == "g8cM39EUZ6o#I#J" && result.target_identity &&
                                    result.target_identity->module == "libSceSysmodule.prx" &&
                                    result.return_pc == 0x80228d && result.exit.trap_pc == lazy &&
                                    regs.rip == lazy + 1 && regs.rax == copy_output && regs.rdi == 11,
                                    "wrong sysmodule boundary after memcpy");
                        } else {
                            const bool denied = mode == Mode::protected_copy;
                            require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == copy_pc &&
                                    result.reason == (denied ? "memcpy_write_denied" : "invalid_platform_call") &&
                                    regs.rip == copy_pc + 1 && word(regs.rsp) == 0x802265 && regs.rax == 0 &&
                                    regs.rdi == (denied ? 0x802000 : copy_output) && regs.rsi == info_output &&
                                    regs.rdx == 28, "wrong memcpy rejection");
                        }
                    } else if (returned) {
                        require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                                result.target == "Q3VBxCXhUHs#D#E" && result.target_identity &&
                                result.target_identity->module == "libc.prx" && result.return_pc == 0x802265 &&
                                result.exit.trap_pc == lazy && regs.rip == lazy + 1 && regs.rax == 0 &&
                                regs.rdi == copy_output && regs.rsi == info_output && regs.rdx == 28 &&
                                word(regs.rdi) == 0, "wrong memcpy boundary after controller information");
                    } else {
                        require(regs.rip == pad_info_pc + 1 && word(regs.rsp) == 0x802235 &&
                                regs.rax == 1 && regs.rdi == 1 &&
                                regs.rsi == (mode == Mode::protected_info ? 0x802000 : info_output),
                                "wrong rejected controller information frame");
                        if (mode == Mode::info_budget) {
                            require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                                    result.dispatches == limits.max_dispatches, "controller information budget reset");
                        } else {
                            const auto reason = mode == Mode::protected_info ? "pad_output_unwritable" :
                                                                              "invalid_platform_call";
                            require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == pad_info_pc &&
                                    result.reason == reason, "wrong controller information rejection");
                        }
                    }
                } else if (opened) {
                    require(result.initial_user == 1 && result.pad_handle == 1 &&
                            result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                            result.target == "gjP9-KQzoUk#M#N" && result.target_identity &&
                            result.target_identity->module == "libScePad.prx" && result.return_pc == 0x802235 &&
                            result.exit.trap_pc == lazy && regs.rip == lazy + 1 &&
                            regs.rax == 1 && regs.rdi == 1 && regs.rsi == scratch + 0x100,
                            "wrong controller information boundary");
                } else {
                    const auto pc = !initialized ? pad_init_pc : queried ? pad_open_pc : initial_user_pc;
                    require(!result.pad_handle && regs.rip == pc + 1 &&
                            word(regs.rsp) == (!initialized ? 0x8021d5 : queried ? 0x802215 : 0x8021ea),
                            "wrong rejected platform frame");
                    if (mode == Mode::pad_budget) {
                        require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                                result.dispatches == limits.max_dispatches, "pad budget reset");
                    } else {
                        const auto reason = mode == Mode::bad_pad_config ? "unsupported_pad_configuration" :
                                            mode == Mode::protected_output ? "initial_user_write_denied" :
                                                                             "invalid_platform_call";
                        require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == pc &&
                                result.reason == reason, "wrong platform rejection");
                    }
                }
            } else if (user) {
                const bool returned = mode == Mode::user;
                const auto expected = mode == Mode::bad_priority ? 701 : 700;
                require(result.video_out_handle == 1 && word(handle) == 1 &&
                        result.main_services == (returned ? 6 : 5) &&
                        word(priority) == 0xa5a5a5a500000000ull + expected, "wrong user service effects");
                if (returned) {
                    require(result.user_service_priority == 700 && regs.rax == 0 &&
                            result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                            result.target == "hv1luiJrqQM#M#N" && result.target_identity &&
                            result.target_identity->module == "libScePad.prx" && result.return_pc == 0x8021d5 &&
                            result.exit.trap_pc == lazy && regs.rip == lazy + 1, "wrong pad boundary");
                } else {
                    require(!result.user_service_priority && regs.rip == user_pc + 1 &&
                            regs.rdi == priority && word(regs.rsp) == 0x8021b5, "wrong user service frame");
                    if (mode == Mode::user_budget) {
                        require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                                result.dispatches == limits.max_dispatches, "user service budget reset");
                    } else {
                        require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == user_pc &&
                                result.reason == (mode == Mode::bad_priority ? "unsupported_user_service_priority"
                                                                            : "invalid_user_service_call"),
                                "wrong user service rejection");
                    }
                }
            } else if (mode == Mode::video) {
                require(result.video_out_handle == 1 && result.main_services == 5 && word(handle) == 1 &&
                        word(priority) == 0xa5a5a5a5000002bc, "wrong VideoOut handle or priority");
                require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                        result.target == "j3YMu1MVNNo#E#F" && result.target_identity &&
                        result.target_identity->module == "libSceUserService.prx" &&
                        result.return_pc == 0x8021b5 && regs.rdi == priority &&
                        result.exit.trap_pc == lazy && regs.rip == lazy + 1, "wrong user service boundary");
            } else {
                require(!result.video_out_handle && result.main_services == 3 && !word(handle) &&
                        word(priority) == 0xa5a5a5a5a5a5a5a5 && word(regs.rsp) == 0x802165 &&
                        regs.rip == video_pc + 1, "unexpected VideoOut effects");
                if (mode == Mode::video_budget) {
                    require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                            result.dispatches == limits.max_dispatches, "VideoOut budget reset");
                } else {
                    require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == video_pc &&
                            regs.rdi == 255 && !regs.rsi && !regs.rdx && regs.rcx == (mode == Mode::bad_video) &&
                            result.reason == (mode == Mode::bad_video ? "unsupported_video_out_configuration"
                                                                      : "invalid_video_out_call"),
                            "wrong VideoOut rejection");
                }
            }
        } else if (intent) {
            const auto& regs = result.exit.state;
            const bool returned = mode == Mode::intent || mode == Mode::null_intent;
            require(result.main_entered && result.game_intent_returned == returned &&
                    result.main_services == (returned ? 3 : 2) && regs.rsp == 0x7ffeff88 &&
                    word(params) == 40, "wrong game-intent progress");
            if (mode == Mode::intent_budget) {
                require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                        result.dispatches == limits.max_dispatches && regs.rip == intent_pc + 1,
                        "game-intent budget reset");
            } else if (returned) {
                require(result.exit.reason == cpu::Reason::service && result.reason == "unresolved_call" &&
                        result.target == "Up36PTk687E#K#L" && result.target_identity &&
                        result.target_identity->module == "libSceVideoOut.prx" &&
                        result.return_pc == 0x802165 && regs.rax == expected_status &&
                        regs.rdi == 255 && !regs.rsi && !regs.rdx && !regs.rcx &&
                        result.exit.trap_pc == lazy && regs.rip == lazy + 1, "wrong video boundary");
            } else {
                require(result.exit.reason == cpu::Reason::fault && result.exit.trap_pc == intent_pc &&
                        regs.rdi == params && word(regs.rsp) == 0x80213d &&
                        result.reason == (mode == Mode::bad_reserved ? "unsupported_game_intent_parameters"
                                                                     : "invalid_game_intent_call"),
                        "unexpected game-intent rejection");
            }
        } else if (fills) {
            const bool valid = mode == Mode::main_fills;
            require(result.main_entered && result.main_services == (valid ? 2 : 1) &&
                    result.exit.reason == (valid ? cpu::Reason::stopped : cpu::Reason::fault) &&
                    result.reason == (valid ? "main_returned" : "unexpected_main_memset"),
                    "wrong main fill dispatch");
            // Check every byte, including the guards on each side of both destinations.
            require(word(scratch + 16) == 0xa5a5a5a5000000a5 &&
                    word(scratch + 24) == (valid ? 0xa50000000000a5a5 : 0xa5a5a5a5a5a5a5a5),
                    "wrong main fill range");
            const auto& regs = result.exit.state;
            require(valid ? regs.rax == scratch + 26 :
                    (result.exit.trap_pc == fill_pc && regs.rdi == scratch + 27 && regs.rdx == 5 &&
                     word(regs.rsp) == 0x802126), "wrong main fill return or fault state");
        } else if (mode == Mode::wrong_target) {
            require(result.reason == "unexpected_constructor" && result.exit.state.rip == 0x802090 &&
                    result.exit.state.rax == 0x8020e0, "wrong constructor mismatch state");
        } else if (mode == Mode::constructor_budget) {
            require(result.reason == "dispatch_limit" && result.dispatches == limits.max_dispatches,
                    "constructor dispatch budget reset");
        } else {
            require(result.reason == "dt_init_returned", "constructors did not return");
        }
        return result.dispatches;
    }
    const bool initialized = (mode == Mode::dt_init || run_main) && !limits.cancel.stop_requested();
    const bool entered = (mode == Mode::guest_main || returning) && !limits.cancel.stop_requested();
    require(result.dt_init_returned == initialized && result.main_entered == entered &&
            word(0x8062b0) == unsigned(initialized) + unsigned(entered && !returning), "wrong guest progress");
    const auto exit_slot = bind_exit ? on_exit_pc : lazy + !provide;
    require(word(prefix.slot) == (provide ? first : lazy) && word(0x8062d8) == exit_slot,
            "wrong PLT slots");
    if (!limits.max_dispatches || limits.cancel.stop_requested()) {
        require(!result.executed && !result.dispatches && !result.target_identity &&
                result.reason == (limits.cancel.stop_requested() ? "cancelled" : "dispatch_limit"),
                "interrupted startup ran");
        return result.dispatches;
    }

    const auto& regs = result.exit.state;
    require(result.init_env_returned == resume, "unexpected init_env return state");
    if (run_init) {
        require(result.atexit_returns == 2 && !result.callbacks_returned,
                "wrong registration count before DT_INIT");
        if (mode == Mode::init_budget || mode == Mode::main_budget) {
            require(result.exit.reason == cpu::Reason::cancelled && result.reason == "dispatch_limit" &&
                    result.dispatches == limits.max_dispatches, "startup reset dispatch budget");
        } else if (corrupt) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_main_frame" &&
                    regs.rip == 0x802041 && regs.rsp == 0x7ffeff98, "accepted corrupt arguments");
        } else if (returning) {
            const bool valid = mode == Mode::main_return;
            require(result.exit.reason == (valid ? cpu::Reason::stopped : cpu::Reason::fault) &&
                    result.reason == (valid ? "main_returned" : "invalid_main_return") &&
                    regs.rip == 0x80203f && regs.rsp == (valid ? 0x7ffeffa0 : 0x7ffeffa8),
                    "wrong main return frame");
        } else if (mode == Mode::guest_main) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_instruction" &&
                    regs.rip == 0x80205f && regs.rsp == 0x7ffeff98 && word(regs.rsp) == 0x80203f &&
                    regs.rdi == 1 && regs.rsi == 0x7ffeffd8 && !regs.rdx && regs.fs == 0x60000000,
                    "wrong guest main fault or call frame");
        } else if (mode == Mode::init_bad_return) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "invalid_init_return" &&
                    regs.rip == 0x802032 && regs.rsp == 0x7ffeffa8 && regs.fs == 0x60000000,
                    "lost unbalanced DT_INIT frame");
        } else if (mode == Mode::init_fault) {
            require(result.exit.reason == cpu::Reason::fault && result.reason == "unknown_service" &&
                    result.exit.trap_pc == 0x80206a, "unexpected DT_INIT fault");
        } else {
            // RET must restore the same caller frame before the next MOV executes.
            require(result.exit.reason == cpu::Reason::stopped && result.reason == "dt_init_returned" &&
                    regs.rip == 0x802032 && regs.rsp == 0x7ffeffa0 && regs.fs == 0x60000000 &&
                    regs.rax == 0 && word(regs.rsp - 8) == regs.rip && word(regs.rsp) == 0x5678 &&
                    word(startup.entry.rsp) == callbacks, "wrong DT_INIT return frame");
        }
        return result.dispatches;
    }
    if (bind_exit) {
        require(result.atexit_returns == 2 && result.reason == "before_dt_init" &&
                regs.rip == 0x80202d && regs.rsp == 0x7ffeffa0 && regs.rax == 0,
                "wrong state after atexit returns");
        return result.dispatches;
    }
    require(result.atexit_returns == 0, "unexpected atexit return");
    if (resume) {
        reject(verify_atexit_prefix, plan, bytes, "native_atexit_unbound");
        const auto next = verify_callback_prefix(plan, bytes);
        require(next.slot == 0x8062d8 && next.resume_pc == 0x802021 &&
                result.reason == "unresolved_call" && result.target == "8G2LB+A3rzg#D#E" &&
                result.exit.trap_pc == lazy && regs.rip == lazy + 1 &&
                result.return_pc == next.resume_pc && result.caller_word == 0x5678 &&
                regs.rsp == 0x7ffeff98 && regs.rdi == callbacks + 1 && regs.rax == 0x5678,
                "wrong callback boundary");
        return result.dispatches;
    }
    auto pc = provide ? first : lazy;
    require(result.executed && result.stage == "boundary" && result.module == main.name &&
            result.reason == (provide ? "service_boundary" : "unresolved_call") &&
            result.exit.reason == cpu::Reason::service && result.exit.trap_pc == pc &&
            regs.rip == pc + 1 && result.return_pc == prefix.resume_pc && result.caller_word == 0,
            "wrong call boundary");
    require(result.target == "bzQExy189ZI#D#E" && result.target_identity &&
            result.target_identity->identifier == result.target &&
            result.target_identity->module == "libc.prx" && result.target_identity->abi == 0x209 &&
            result.target_identity->version == "257/1" &&
            result.target_identity->kind == loader::SymbolKind::function, "wrong typed identity");
    require(regs.rsp == 0x7ffeff98 && regs.rsi == callbacks + 1 && regs.fs == 0x60000000 &&
            regs.rdi == 0x7ffeffd0 && word(regs.rdi) == 1 && word(regs.rdi + 8) == 0x7ffefff6 &&
            !word(regs.rdi + 16) && word(regs.rdi - 8) == callbacks, "wrong call frame");
    return result.dispatches;
}
}

int main(int argc, char** argv) try {
    if (argc != 2 && argc != 3) return 2;
    context_diagnostics();
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    if (argc == 3 && std::string_view(argv[2]) == "--pad") {
        check(bytes, Mode::pad);
        check(bytes, Mode::scalar_new);
        check(bytes, Mode::scalar_new, {.dynamic_agc = true});
        check(bytes, Mode::exhausted_new, {.dynamic_agc = true});
        check(bytes, Mode::bypass_new_plt, {.dynamic_agc = true});
        check(bytes, Mode::wrong_pad_site);
        auto bad = bytes;
        ++bad.at(0x11e1); // Change the guest output address without changing the verified site.
        check(bad, Mode::wrong_user_output);
        bad = bytes;
        const auto text = std::bit_cast<std::array<uint8_t, 4>>(uint32_t{0x802000});
        std::copy(text.begin(), text.end(), bad.begin() + 0x11e1);
        check(bad, Mode::protected_output);
        bad = bytes;
        bad.at(0x120e) = 0xff; // INC ECX in the padding before PadOpen.
        bad.at(0x120f) = 0xc1;
        const auto at_call = check(bad, Mode::bad_pad_config);
        check(bytes, Mode::pad_budget, {.max_dispatches = at_call});
        check(bytes, Mode::pad_info);
        const auto at_info = check(bytes, Mode::wrong_info_output);
        check(bytes, Mode::info_budget, {.max_dispatches = at_info});
        bad = bytes;
        std::copy(text.begin(), text.end(), bad.begin() + 0x1225); // MOV ESI, text address
        check(bad, Mode::protected_info);
        check(bytes, Mode::copy);
        check(bytes, Mode::wrong_copy_source);
        check(bytes, Mode::wrong_copy_length);
        bad = bytes;
        std::copy(text.begin(), text.end(), bad.begin() + 0x1251); // MOV EDI, text address
        check(bad, Mode::protected_copy);
        check(bytes, Mode::sysmodule);
        bad = bytes;
        ++bad.at(0x1281); // Load module 12 instead of 11.
        check(bad, Mode::bad_sysmodule_id);
        check(bytes, Mode::ngs2_query);
        bad = bytes;
        ++bad.at(0x1299); // Non-null options.
        check(bad, Mode::bad_ngs2_options);
        check(bytes, Mode::wrong_ngs2_output);
        check(bytes, Mode::allocate);
        check(bytes, Mode::wrong_allocation_length);
        check(bytes, Mode::ngs2_create);
        check(bytes, Mode::wrong_handle_output);
        check(bytes, Mode::sampler_query);
        check(bytes, Mode::sampler_allocate);
        check(bytes, Mode::sampler_create);
        check(bytes, Mode::wrong_sampler_output);
        check(bytes, Mode::submixer_copy);
        check(bytes, Mode::submixer_query);
        check(bytes, Mode::submixer_allocate);
        check(bytes, Mode::submixer_create);
        check(bytes, Mode::wrong_submixer_options);
        check(bytes, Mode::rack_info);
        check(bytes, Mode::voice_handle);
        check(bytes, Mode::wrong_voice_output);
        check(bytes, Mode::first_voice);
        check(bytes, Mode::all_voices);
        check(bytes, Mode::bad_voice_command);
        check(bytes, Mode::reverb_query);
        check(bytes, Mode::reverb_allocate);
        check(bytes, Mode::reverb_create);
        check(bytes, Mode::reverb_voice);
        check(bytes, Mode::reverb_setup);
        check(bytes, Mode::reverb_copy);
        check(bytes, Mode::reverb_params);
        check(bytes, Mode::reverb_run);
        check(bytes, Mode::bad_reverb_event);
        check(bytes, Mode::mastering_copy);
        check(bytes, Mode::mastering_query);
        check(bytes, Mode::mastering_allocate);
        check(bytes, Mode::mastering_create);
        check(bytes, Mode::mastering_voices);
        check(bytes, Mode::first_route);
        check(bytes, Mode::first_play);
        check(bytes, Mode::all_routes);
        check(bytes, Mode::first_master_setup);
        check(bytes, Mode::master_setups);
        check(bytes, Mode::first_output);
        check(bytes, Mode::first_master_play);
        check(bytes, Mode::all_outputs);
        check(bytes, Mode::attr_init);
        check(bytes, Mode::attr_stack);
        check(bytes, Mode::thread_create);
        check(bytes, Mode::attr_destroy);
        check(bytes, Mode::record_fill);
        check(bytes, Mode::record_copy);
        check(bytes, Mode::second_fill);
        check(bytes, Mode::strlcpy);
        check(bytes, Mode::dialog_load);
        check(bytes, Mode::second_user);
        check(bytes, Mode::save_data);
        check(bytes, Mode::common_dialog);
        check(bytes, Mode::save_dialog);
        check(bytes, Mode::mount_fill);
        check(bytes, Mode::save_mount);
        check(bytes, Mode::format_path);
        check(bytes, Mode::save_stat);
        check(bytes, Mode::save_unmount);
        check(bytes, Mode::uds_load);
        check(bytes, Mode::uds_fill);
        check(bytes, Mode::uds_init);
        check(bytes, Mode::uds_user);
        check(bytes, Mode::uds_context);
        check(bytes, Mode::uds_handle);
        check(bytes, Mode::uds_register);
        check(bytes, Mode::first_gpu_fill);
        check(bytes, Mode::second_gpu_fill);
        check(bytes, Mode::writable_data);
        check(bytes, Mode::readonly_data);
        check(bytes, Mode::agc_init);
        check(bytes, Mode::agc_defaults);
        check(bytes, Mode::agc_internal);
        check(bytes, Mode::agc_trinity);
        check(bytes, Mode::registration_query);
        check(bytes, Mode::direct_allocate);
        check(bytes, Mode::direct_label);
        check(bytes, Mode::direct_map);
        check(bytes, Mode::first_record_fill);
        check(bytes, Mode::first_record_copy);
        check(bytes, Mode::second_record_fill);
        check(bytes, Mode::second_record_copy);
        check(bytes, Mode::default_owner);
        check(bytes, Mode::max_name_length);
        check(bytes, Mode::second_allocate);
        check(bytes, Mode::second_label);
        check(bytes, Mode::second_map);
        check(bytes, Mode::repeat_owner);
        check(bytes, Mode::repeat_length);
        check(bytes, Mode::wrong_repeat_output);
        check(bytes, Mode::first_surface_fill);
        check(bytes, Mode::wrong_surface_length);
        check(bytes, Mode::second_surface_fill);
        check(bytes, Mode::nested_surface_fill);
        check(bytes, Mode::wrong_buffer_count);
        check(bytes, Mode::wrong_shader_thunk);
        check(bytes, Mode::wrong_fill_byte);
        check(bytes, Mode::wrong_callback_slot);
        check(bytes, Mode::wrong_child_entry);
        check(bytes, Mode::wrong_fill_extent);
        check(bytes, Mode::surface_map);

        check(bytes, Mode::missing_delete);
        check(bytes, Mode::join_payload);
        // After the parent allocates 16 bytes, branch from 0x39c5 to join_first.
        auto joined = bytes;
        const uint8_t jump[]{0xe9, 0x36, 0x01, 0, 0}; // 0x39ca + 0x136 = 0x3b00
        std::copy_n(jump, sizeof(jump), joined.begin() + 0x39c5);
        check(joined, Mode::join);
        auto foreign = joined;
        require(foreign.at(0x3b40) == 0xbf, "missing worker free argument");
        const auto ptr = std::bit_cast<std::array<uint8_t, 4>>(uint32_t(direct::recycled));
        std::copy(ptr.begin(), ptr.end(), foreign.begin() + 0x3b41);
        const auto worker_ticks = check(foreign, Mode::bad_join_free);
        // The move at 0x804b40 and the subsequent free trap share a dispatch.
        // Stop on that move with no dispatch remaining for the guest RET.
        check(foreign, Mode::decoder_budget, {.max_dispatches = worker_ticks});
        // Pop the saved RSP and return to the correct sentinel, but consume
        // an extra stack word. The parent must remain suspended.
        const uint8_t wrong_ret[]{0x59, 0x31, 0xc0, 0xc2, 8, 0};
        std::copy_n(wrong_ret, sizeof(wrong_ret), joined.begin() + 0x3949);
        check(joined, Mode::bad_join_stack);
        const auto ticks = check(bytes, Mode::surface_map, {}, true);
        require(check(bytes, Mode::surface_map, {}, true, true) == ticks,
                "pinned platform continuation changed guest execution");
        require(check(bytes, Mode::surface_map, {.max_dispatches = ticks - 1,
                .timeout = std::chrono::seconds(1), .upload_slices = true}, true) == ticks,
                "verified release did not preserve total dispatches across slices");
        check(bytes, Mode::reverb_run);
        check(bytes, Mode::all_voices);
        check(bytes, Mode::voice_handle);
        check(bytes, Mode::submixer_create);
        check(bytes, Mode::sampler_create);
        check(bytes, Mode::ngs2_create);
        check(bytes, Mode::allocate);
        check(bytes, Mode::ngs2_query);
        check(bytes, Mode::copy);
        check(bytes, Mode::pad_info);
        check(bytes, Mode::pad);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[2]) == "--user") {
        check(bytes, Mode::user);
        auto bad = bytes;
        ++bad.at(0x11ac); // MOV immediate at .org 0x1aa, change 700 to 701.
        check(bad, Mode::bad_priority);
        const auto at_call = check(bytes, Mode::wrong_user_site);
        check(bytes, Mode::user_budget, {.max_dispatches = at_call});
        auto terminal = bytes;
        terminal.at(0x11b5) = 0xeb; // Jump from the user service return to terminal_fill.
        terminal.at(0x11b6) = 0x1e0 - 0x1b7;
        check(terminal, Mode::terminal_fill);
        check(bytes, Mode::user);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[2]) == "--video") {
        check(bytes, Mode::video);
        auto bad = bytes;
        bad.at(0x115e) = 0xff; // inc ecx in the padding before CALL
        bad.at(0x115f) = 0xc1;
        check(bad, Mode::bad_video);
        const auto at_call = check(bytes, Mode::wrong_video_site);
        check(bytes, Mode::video_budget, {.max_dispatches = at_call});
        check(bytes, Mode::video);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[2]) == "--intent") {
        check(bytes, Mode::bad_reserved);
        const auto at_call = check(bytes, Mode::wrong_intent_site);
        check(bytes, Mode::intent_budget, {.max_dispatches = at_call});
        auto null_argument = bytes;
        null_argument.at(0x1136) = 0x31; // xor edi,edi in the padding before CALL
        null_argument.at(0x1137) = 0xff;
        check(null_argument, Mode::null_intent);
        check(bytes, Mode::intent);
        return 0;
    }
    if (argc == 3) {
        if (std::string_view(argv[2]) != "--constructors") return 2;
        const auto before_second = check(bytes, Mode::wrong_target);
        check(bytes, Mode::constructor_budget, {.max_dispatches = before_second});
        check(bytes, Mode::constructors);
        auto bad = bytes;
        ++bad.at(0x1116); // Shift only the second MOV destination by one byte.
        check(bad, Mode::wrong_fill);
        check(bytes, Mode::main_fills);
        return 0;
    }
    check(bytes, Mode::boundary, {.max_dispatches = 0});
    check(bytes, Mode::boundary);
    check(bytes, Mode::init_env);
    const auto prefix_ticks = check(bytes, Mode::register_callbacks);
    const auto init_ticks = check(bytes, Mode::dt_init);
    check(bytes, Mode::guest_main);
    check(bytes, Mode::bad_argc);
    check(bytes, Mode::bad_argv);
    check(bytes, Mode::bad_terminator);
    auto returning = bytes;
    returning.at(0x1041) = 0xc3; // RET
    check(returning, Mode::main_return);
    returning.at(0x1041) = 0xc2; // RET 8
    returning.at(0x1042) = 8;
    returning.at(0x1043) = 0;
    check(returning, Mode::main_bad_return);
    check(bytes, Mode::main_budget, {.max_dispatches = init_ticks});
    check(bytes, Mode::init_budget, {.max_dispatches = prefix_ticks});
    auto fault = bytes;
    fault.at(0x106a) = 0xcc; // Unregistered INT3 instead of the first initializer instruction.
    check(fault, Mode::init_fault);
    fault.at(0x106a) = 0xc2; // RET 8 instead of the initializer body.
    fault.at(0x106b) = 8;
    fault.at(0x106c) = 0;
    check(fault, Mode::init_bad_return);
    check(bytes, Mode::unresolved);
    std::stop_source stop;
    stop.request_stop();
    check(bytes, Mode::boundary, {.cancel = stop.get_token()});
    check(bytes, Mode::register_callbacks, {.cancel = stop.get_token()});
    check(bytes, Mode::dt_init, {.cancel = stop.get_token()});
    check(bytes, Mode::guest_main, {.cancel = stop.get_token()});
    check(bytes, Mode::init_env);
    check(bytes, Mode::register_callbacks);
    check(bytes, Mode::dt_init);
    check(bytes, Mode::guest_main);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
