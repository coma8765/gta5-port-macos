#pragma once
#include "runtime/post_join.hpp"
#include "runtime/native_crt.hpp"
#include "runtime/native_tls.hpp"

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"
#include "runtime/agc_pair.hpp"
#include "runtime/agc_sampler_profile.hpp"
#include "runtime/agc_sampler_site.hpp"
#include "runtime/agc_post_sampler_uc_profile.hpp"
#include "runtime/agc_viewport.hpp"
#include <functional>
#include <map>

namespace ps5::runtime {
// Each verifier qualifies a specific prefix of the entry stub. Main DT_INIT
// belongs to the entry stub, never to the runtime's constructor dispatch.
struct NativePrefix {
    uint64_t slot;      // Absolute guest address of the selected import slot.
    uint64_t resume_pc; // Caller return address, distinct from INT3 resume RIP.
};

// Borrow the same mappings through relocation and initial thread setup.
struct NativeProcess {
    std::span<const loader::Mapping> images;
    NativePrefix environment;
    uint64_t entry_pc, init_return;
    NativeTls tls;
    unsigned frame_bytes; // Stack consumed before a CRT call.
    std::vector<loader::ModuleStartup> initializers; // Dependency-first, entry-owned main last.
};

// Only the scoped startup path supplies the original PRX bytes retained at
// planning time. Other launchers keep the single-image contract.
using NativeDependencies = std::map<std::string, std::vector<uint8_t>, std::less<>>;
NativeProcess verify_native_process(const loader::Plan&, std::span<const uint8_t> file,
                                    crt::Capabilities = {}, const NativeDependencies* = nullptr);

// Require the callback forwarding call to use its own lazy import.
NativePrefix verify_callback_prefix(const loader::Plan&, std::span<const uint8_t> file);

struct AtexitPrefix {
    uint64_t slot, callback, init_pc, first_return, registration_return;
};
AtexitPrefix verify_atexit_prefix(const loader::Plan&, std::span<const uint8_t> file);

inline constexpr size_t native_argument_limit = 128;

struct MainZeroFill {
    uint64_t return_pc, destination, length;
};
struct GameIntentCall {
    uint64_t trap_pc, return_pc, rsp, parameter;
};
struct VideoOutCall {
    uint64_t trap_pc, return_pc, rsp;
    MainZeroFill priority_fill;
};
struct UserServiceCall {
    uint64_t trap_pc, return_pc, rsp;
};
enum class Service { pad_init, initial_user, pad_open, pad_info, copy, bulk_copy, bulk_zero, sysmodule, ngs2_query, allocate, deallocate, reallocate, callback_allocate, operator_new, operator_delete, thread_pad_construct, thread_pad_launch, thread_pad_release, thread_pad_destroy, ngs2_create, rack_query, rack_create, rack_info, voice_handle, voice_control, voice_run,
                     attr_init, attr_stack, thread_create, attr_destroy, fill, fill_run, strlcpy, save_data, common_dialog, save_dialog,
                     save_mount, save_create, format, save_stat, save_unmount,
                     uds_initialize, uds_context, uds_handle, uds_register, protect_data, agc_init, agc_defaults, agc_internal, agc_trinity, registration_query,
                     direct_allocate, direct_label, direct_map, cpu_map, default_owner, max_name_length,
                     video_attribute, video_buffers, compare, shader, counter_frequency, system_status, language, mutex_lock, mutex_unlock, thread_id, thread_join, sort_u32, scalar_math, float_math, ldexp, memcmp, powf, fmodf, remainderf, sampler_gain, mixer_gain, sampler_pitch, sampler_block, sampler_play, pad_light_bar, pad_reset_light_bar, hide_splash, counter_read, pad_read, dialog_update, reset_queue, set_flip,
                     cx_indirect, cx_address, cx_copy, cx_add, sh_indirect, sh_address, sh_copy, sh_add,
                     uc_indirect, uc_address, uc_copy, uc_add, prim, interpolant, sh_direct, pixel_direct, payload, guard_acquire, guard_release, random, sinf, cosf, port_info, voice_state_flags, voice_query, pan_init, pan_matrix, audio_render, pad_vibration, event_write, scratch, scratch_copy, scratch_patch, acquire, embedded_shader, register_owner, sh_upload, compute_list, compute_dispatch, draw_auto, wait_safe, seed_random, wide_format, wide_copy, progression_fallback };
struct PlatformCall {
    Service service;
    uint64_t trap_pc, return_pc, rsp, output;
    uint64_t source{}, length{}, options{};
    // Opt-in only after the service and its guest RET have been verified.
    unsigned batch_after_return{};
    // Optional live profile invariant checked while the allocation is still owned.
    bool (*before_free)(cpu::Engine&, uint64_t pointer, uint64_t size){};
    // Pin two frame-pointer callers when several sites share one import wrapper.
    struct Callers {
        uint64_t rbp, parent, resume, parent_resume;
        bool matches(const cpu::Registers& r, auto word) const {
            return matches(r, word, [](uint64_t) {});
        }
        bool matches(const cpu::Registers& r, auto&& word, auto on_parent_mismatch) const {
            if (r.rbp != rbp || rbp > UINT64_MAX - 15 || parent > UINT64_MAX - 15 ||
                word(rbp) != parent || word(rbp + 8) != resume) return false;
            const auto observed = word(parent + 8);
            if (observed == parent_resume) return true;
            on_parent_mismatch(observed);
            return false;
        }
    };
    std::optional<Callers> callers{};
    bool surface_sync{};
    // Outer continuation shared by every service in this generated sequence,
    // including scratch calls whose immediate caller is the inner builder.
    uint64_t sync_profile{};
    uint64_t parent_return{};
    uint32_t embedded_header_bytes{}, embedded_code_bytes{};
    uint8_t embedded_type{};
    // Exact image-resident descriptor for a profiled update buffer.
    uint64_t image_descriptor{};
    StatePhase state_phase{StatePhase::none};
    // Only ordered, main-thread imports may obtain a frame at dispatch.
    // Worker hand-offs, continuations and register callbacks stay pinned.
    bool observe_frame{};
};

inline PlatformCall ordered_import(Service service, uint64_t trap, uint64_t output,
                                   uint64_t source = 0, uint64_t length = 0,
                                   uint64_t options = 0, unsigned batch = 0) {
    PlatformCall site{service, trap, 0, 0, output, source, length, options, batch};
    site.observe_frame = true;
    return site;
}

struct PostPixelSurfaceSyncSite {
    std::vector<PlatformCall> calls;
    uint64_t update_frame, update_return;
    std::optional<IndexedSamplerSite> sampler_successor{};
};
struct PostSamplerUcSites {
    PostSamplerUcProfile profile;
    PlatformCall copy, add;
    uint64_t copy_wrapper_return{}, add_wrapper_return{};
};
struct TextureSites {
    PlatformCall allocate, label, map, clear, copy, release;
    uint64_t row_pitch;
    // A registered texture can borrow pixels from persistent guest storage.
    struct Registration {
        PlatformCall owner, limit;
        uint64_t pixels, width, rows;
        PlatformCall view_owner{}, view_limit{};
    };
    std::optional<Registration> registration{};
    bool capture_linear_upload{};
    bool buffer_only() const { return registration && !registration->owner.trap_pc; }
};
struct LibcContinuation {
    uint64_t image_begin, image_end, stack_begin, stack_end, temporary_begin;
    std::optional<PlatformCall> allocator{}, resize{}, stack_fill_run{};
    uint64_t nested_decoder_depth{};
    std::optional<PlatformCall> section_name{}, buffer_copy{};
    uint64_t static_storage_begin{}, static_storage_end{};
};
struct SampleDecoder {
    uint64_t entry, ret, caller, source_begin, source_end;
    std::function<bool(cpu::Engine&, uint64_t, uint64_t)> verified;
};
struct MainCall {
    uint64_t address, return_pc;
    std::vector<MainZeroFill> zero_fills{};
    std::optional<GameIntentCall> intent{};
    std::optional<VideoOutCall> video{};
    std::optional<UserServiceCall> user_service{};
    std::vector<PlatformCall> calls{};
    std::optional<LibcContinuation> continuation{};
    std::optional<TextureSites> texture{};
    std::vector<TextureSites> alternate_textures{};
    std::vector<PlatformCall> shader_upload{};
    uint64_t shader_image_slot{};
    std::vector<PlatformCall> launch_calls{}, sampler_setup{}, sample_upload{}, decoded_upload{};
    std::vector<uint64_t> sampler_depths{}, update_sampler_depths{};
    std::vector<PlatformCall> update_buffers{};
    struct StreamLayout { uint64_t root, pool_offset; };
    StreamLayout stream_layout{};
    std::optional<PlatformCall> stream_upload{}, vertex_copy{}, primitive_copy{}, tail_copy{}, stream_views{};
    std::vector<PlatformCall> rebind_calls{}, stream_rebind{}, prim_update{}, topology_update{}, stream_prim{}, nested_prim{}, nested_topology{};
    std::vector<PlatformCall> target_topology{}, direct_topology{};
    std::vector<PlatformCall> stream_topology{};
    std::vector<PlatformCall> stream_topology_prim{};
    std::optional<PostPixelSurfaceSyncSite> post_pixel_surface_sync{};
    std::optional<PostPixelSurfaceSyncSite> post_surface_sampler_sync{};
    std::optional<PostSamplerUcSites> post_sampler_uc{};
    uint64_t topology_bias{};
    uint64_t viewport_template{}, uc_template{}, surface_template{};
    struct ContextPair { uint64_t id, wrapper, caller; bool byte; };
    std::vector<ContextPair> context_pairs{};
    uint64_t context_return{};
    // Matched state callback and the following surface bind.
    uint64_t vertex_config_template{};
    NestedSurface nested_surface{};
    NestedContext nested_context{};
    struct SurfacePass {
        uint64_t state_return{}, surface_return{};
        uint64_t target{}, slot{};
        PostDrawContext context{};
    };
    SurfacePass post_pass{}, stream_pass{}, restored_pass{}, following_pass{};
    std::array<SurfacePass, 3> third_draw_passes{};
    SurfacePass later_lines{}, later_restore{}, repeated_lines{}, sampler_pass{};
    SamplerRestore sampler_restore{}, pixel_sampler{};
    SurfacePass compute_lines{}, compute_restore{}, repeated_triangles{};
    SurfacePass input_restore{}, after_stream{}, stream_restore{}, next_state{}, pixel_restore{}, pixel_follow{}, after_six{}, after_tiles{}, after_sample{}, after_clear{};

    std::array<SamplerRestore, 3> direct_samplers{};
    uint64_t direct_sample_return{};
    NestedSurface direct_surface{}, sampled_surface{}, post_clear_surface{};
    NestedContext direct_context{}, sampled_context{}, post_clear_context{};

    NestedSurface after_static{}, after_inputs{};
    SamplerProfile samplers{};
    PixelWriterSite inputs_writer{};
    NestedContext static_context{}, inputs_context{};
    uint64_t stack_begin{};

    // The next selector reuses the same target without the sampler sync
    // used by earlier static draws. It has a distinct update return.
    bool static_restart(uint64_t sp, uint64_t dcb, auto word, bool syncing = false) const {
        const auto& prior = post_clear_surface;
        const auto& next = after_static;
        const auto bias = topology_bias;
        return bias && bias <= UINT64_MAX - 0x2d76134 && dcb == bias + 0x2d74368 &&
               sp && sp <= UINT64_MAX - 0x218 && next.sp == sp && prior.sp == sp &&
               prior.resume == bias + 0x261d85 && next.resume == prior.resume &&
               prior.parent_resume == bias + 0x262ac2 && next.parent_resume == bias + 0x262b4e &&
               prior.target == bias + 0x2d76134 && next.target == prior.target &&
               prior.storage && prior.storage <= UINT64_MAX - 0x6df && next.storage == prior.storage &&
               word(next.storage + 0x6d8) == next.target && (word(sp + 0x108) >> 32) == 0x1f &&
               word(sp + 0x178) == next.storage && word(sp + 0x180) == next.storage &&
               word(sp + 0x198) == sp + 0x218 && word(sp + 0x1a0) == bias + 0x263b32 &&
               word(sp + 0x110) == next.target && word(sp + 0x118) == next.storage &&
               word(sp + 0xf8) == sp + 0x128 && word(sp + 0x100) == next.resume &&
               word(sp + 0x128) == sp + 0x198 && word(sp + 0x130) == next.parent_resume &&
               // The copy helper has returned before the first event.
               // Only the outer frames remain live through global acquire.
               (syncing || (word(sp + 0xd8) == sp + 0xf8 && word(sp + 0xe8) == dcb &&
                            word(sp + 0xf0) == next.target));
    }

    bool post_clear_pair(const PlatformCall& call, uint64_t count, bool pending) const {
        if (context_pairs.size() != 2 || count < 164 || count >= 166 ||
            !post_clear_context.sp || post_clear_context.selector != 0x1d ||
            call.rsp != post_clear_context.sp || call.output != 1 ||
            call.service != (pending ? Service::cx_add : Service::cx_copy)) return false;
        const auto& pair = context_pairs[count - 164];
        return pair.byte == (count == 165) && pair.wrapper && pair.wrapper == call.length;
    }

    // Only the caller after draw five restores the earlier pixel target.
    // The two nested sites share the inner helper and storage object.
    bool sampled_owner(const NestedSurface* previous, auto word) const {
        const auto& next = sampled_surface;
        const auto& prior = direct_surface;
        return previous == &prior && prior.sp && prior.sp == next.sp &&
               prior.storage && prior.storage == next.storage &&
               prior.resume && prior.resume == next.resume &&
               prior.parent_resume && next.parent_resume && prior.parent_resume != next.parent_resume &&
               next.parent_resume != nested_surface.parent_resume &&
               prior.target && next.target && next.target != prior.target &&
               next.target == next_state.target && next_state.slot == 0x6e8 &&
               next.storage <= UINT64_MAX - next_state.slot - 7 &&
               word(next.storage + next_state.slot) == next.target;
    }

    // The fourth draw samples the last pixel target after a compute
    // dispatch. Its caller no longer keeps the earlier state in +0xe0.
    bool after_direct_sample(uint64_t sp, uint64_t dcb, auto word) const {
        const auto owner = nested_surface.storage;
        const auto target = next_state.target;
        return sp && sp == pixel_sampler.sp && sp <= UINT64_MAX - 0x198 && dcb && target &&
               next_state.slot == 0x6e8 && owner && owner <= UINT64_MAX - next_state.slot - 7 &&
               pixel_sampler.wrapper && direct_sample_return && direct_sample_return != pixel_sampler.resume &&
               word(owner + next_state.slot) == target && word(sp + 0xa0) == dcb &&
               word(sp + 0xa8) == target && word(sp + 0xb8) == target &&
               word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xe8) == target &&
               word(sp + 0xf8) == sp + 0x128 && word(sp + 0x100) == pixel_sampler.wrapper &&
               word(sp + 0x110) == target && word(sp + 0x128) == sp + 0x198 &&
               word(sp + 0x130) == direct_sample_return && word(sp + 0x178) == owner;
    }

    bool direct_sampler(size_t index, uint64_t sp, uint64_t dcb, auto word) const {
        const SurfacePass* sources[]{&sampler_pass, &post_pass, &third_draw_passes.back()};
        if (index >= direct_samplers.size()) return false;
        const auto& source = *sources[index];
        return direct_samplers[index].matches(sp, dcb, nested_surface.storage, source.slot, source.target,
                                              pixel_follow.context, word);
    }

    const SurfacePass* after_pixel(const SurfacePass* active) const {
        const auto& prior = repeated_triangles.context;
        const auto& pixel = next_state.context;
        const auto& restore = pixel_restore.context;
        const auto& follow = pixel_follow.context;
        if (!prior.sp || prior.sp != pixel.sp || pixel.sp != restore.sp ||
            prior.selector != 0x20 || pixel.selector != 0x31 || restore.selector != 0x20 ||
            !prior.state || restore.state != prior.state || !pixel.state || pixel.state == prior.state ||
            !restore.resume || restore.resume != pixel_restore.state_return ||
            restore.resume == prior.resume || restore.resume == pixel.resume) return nullptr;
        if (active == &next_state) return &pixel_restore;
        if (active != &pixel_restore || follow.sp != restore.sp || follow.selector != 0x32 ||
            !follow.state || follow.state == pixel.state || follow.state == restore.state ||
            !follow.resume || follow.resume != pixel_follow.state_return ||
            follow.resume == pixel.resume || follow.resume == restore.resume || follow.resume == prior.resume)
            return nullptr;
        return &pixel_follow;
    }

    const SurfacePass* triangle_restore(const SurfacePass* active) const {
        const auto checked = [&](const SurfacePass& prior, const SurfacePass& next) {
            return next.state_return == next.context.resume &&
                   next.context.restores(active->context, prior.context) ? &next : nullptr;
        };
        if (active == &stream_pass) return checked(post_pass, restored_pass);
        if (active == &later_lines) return checked(third_draw_passes.back(), later_restore);
        if (active == &compute_lines) return checked(sampler_pass, compute_restore);
        return nullptr;
    }

    std::vector<SurfacePass> surface_passes{};
    std::vector<PlatformCall> embedded_shaders{};
    uint64_t worker_lock_depth{};
    std::optional<std::array<SampleDecoder, 7>> decoder{};
    PlatformCall viewport_restart{}, outer_config_restart{};
    std::array<PlatformCall, 2> outer_viewport{}, stream_viewport{}, outer_config{};
    std::vector<PlatformCall> outer_sync{}, stream_surface_sync{};
    std::vector<std::vector<PlatformCall>> stream_cycle_sync{};
    std::optional<PlatformCall> pad_history_copy;
    std::optional<PlatformCall> continuing_save_mount;
    std::optional<std::array<PlatformCall, 2>> continuing_save_lookup;
    std::vector<PlatformCall> frame_calls{}, update_gains{}, update_upload{}, update_calls{};
    std::optional<PlatformCall> gain{}, post_join_gain{}, nested_gain{}, nested_mixer{}, mixer_gain{}, master_gain{}, pitch{}, join{}, worker_sort{}, stack_sort{}, worker_delete{};
    bool (*unsigned_comparator)(cpu::Engine&, uint64_t, uint64_t, bool){};
};

inline const std::vector<PlatformCall>* select_primitive_group(const MainCall& main, uint64_t sp) {
    for (const auto* group : {&main.prim_update, &main.topology_update, &main.nested_prim, &main.stream_prim,
                              &main.nested_topology, &main.target_topology, &main.direct_topology})
        if (group->size() == 4 && group->front().rsp == sp) return group;
    return nullptr;
}

inline uint64_t first_decoder_entry(const SampleDecoder& decoder) { return decoder.entry; }

MainCall verify_main_call(const loader::Plan&, std::span<const uint8_t> file);

// After relocation, install the callback stops, relocated TLS and initial stack.
struct PreparedStartup;
void install_native_process(cpu::Engine&, const NativeProcess&,
                            uint64_t stack_top, uint64_t stack_size, uint64_t callbacks,
                            PreparedStartup&);

// Caller owns the immutable file, mapped and relocated plan, two writable
// stack pages below stack_top and distinct RX stop traps for both callbacks.
// This function prepares registers only. No context is created or dispatched.
cpu::Registers native_entry(cpu::Engine&, const NativeProcess&,
                            std::span<const std::string> argv, uint64_t stack_top, uint64_t fs,
                            uint64_t return_trap, uint64_t exit_callback,
                            std::vector<uint64_t>* argument_record = nullptr);
}
