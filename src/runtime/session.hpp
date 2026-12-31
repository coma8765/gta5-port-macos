#pragma once
#include "runtime/post_join.hpp"
#include "runtime/worker_evidence.hpp"
#include "runtime/thread_waits.hpp"
#include "runtime/bounded.hpp"
#include "gpu/capture.hpp"
#include "gpu/submission.hpp"
#include "ps5/cpu.hpp"
#include "runtime/restore_checks.hpp"
#include "runtime/sampler_handoff_checks.hpp"
#include "runtime/upload_slices.hpp"
#include "runtime/agc_dynamic.hpp"
#include "runtime/draw_timeline.hpp"
#include "runtime/agc_dynamic_capture.hpp"
#include "runtime/agc_vertices.hpp"
#include "services/read.hpp"
#include "services/constructors.hpp"
#include "services/game_intent.hpp"
#include "services/video_out.hpp"
#include "services/video_buffers.hpp"
#include "services/shader.hpp"
#include "services/counter.hpp"
#include "services/system_status.hpp"
#include "services/thread_pad.hpp"
#include "services/user_service.hpp"
#include "services/pad.hpp"
#include "services/sysmodule.hpp"
#include "services/threads.hpp"
#include "services/dialogs.hpp"
#include "services/uds.hpp"
#include "services/agc.hpp"
#include "services/direct_memory.hpp"
#include "services/heap.hpp"
#include "services/ngs2.hpp"
#include "services/atexit.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <utility>
#include <optional>
#include <stop_token>
#include <vector>
#include <unordered_map>

namespace ps5::runtime {
// Memoize only immutable command reduction. The key is the complete
// preflight snapshot, compared again after fresh authority is established.
class DynamicFrameCache {
    struct Entry {
        gpu::WordBuffer commands;
        std::vector<gpu::Resource> resources;
        gpu::FrameCommands frame;
    };
    std::array<std::optional<Entry>, 2> entries;
    std::size_t next{};
public:
    const gpu::FrameCommands* find(const gpu::SubmissionCapture&) const;
    void remember(const gpu::SubmissionCapture&, const gpu::FrameCommands&);
};

struct DynamicCaptureStatus {
    std::optional<gpu::FrameCommands> paused_frame;
    bool attempted{};
    bool verified{}; // Command/resource provenance for legacy enrichment and frame metadata.
    const char* authority_reason{};
    const char* geometry_reason{};
    const char* first_draw_scalar_reason{};
    const char* fragment_phase_prefix_reason{};
    const char* frame_descriptor_reason{};
    std::optional<std::size_t> frame_descriptor_ranges;
};
// A successful synthetic submit returns only after the renderer signals the fence.
using Submit = std::function<int(const gpu::Triangle&, const gpu::ShaderPair&)>;
using Flip = std::function<int(unsigned)>;
// Only supply this callback when a confirmed drawable presentation is available.
using PresentFrame = std::function<int(unsigned)>;

struct PreparedStartup;
struct DrawInputRecording;
class NativeScalarCalls;
DynamicCaptureStatus capture_dynamic_draw_resources(cpu::Engine&, const services::DirectMemory&,
        const services::Shader&, gpu::SubmissionCapture&, const DynamicAgcState&, DrawInputRecording*,
        bool after_suspend = false, std::optional<LinearTextureUpload> linear_upload = {},
        LiveCpuTiming* timing = nullptr, bool optimize_capture = false,
        DynamicFrameCache* frame_cache = nullptr);
struct AtexitSite;

// Borrowed only while the guest is paused at the submission boundary.
struct PausedRegisterCapture {
    cpu::Engine& engine;
    uint64_t command_buffer, command_base;
    const PublishedDraws& published_draws;
    const AgcVertices& vertex_capture;
    const services::Shader& shaders;
    const services::DirectMemory& direct_memory;

    bool append(gpu::SubmissionCapture&, DrawInputRecording*) const;
};

// The owner supplies the mapped engine and runnable contexts. Dispatch rotates
// through them until a validated service, stop, fault or cancellation.
class Session {
    cpu::Engine& engine;
    const std::atomic_bool* interrupted{};
    bool cancelled() const { return interrupted && interrupted->load(); }
    std::vector<unsigned> runnable;
    uint64_t quantum;
    uint64_t scoped_slice_sequence{}; // Diagnostic only. Never checkpointed.
    unsigned max_ticks;
    UploadSlices slices;
    PostJoinTiming post_join;
    std::chrono::steady_clock::time_point deadline;
    std::size_t next{};
    std::optional<unsigned> previous;
    cpu::Registers last_state{};
    unsigned changes{};
    unsigned elapsed{};
    bool fast_service_ret{};
    unsigned fast_service_returns{};
    std::vector<Trap> read_traps;
    services::Files files;
    gpu::FrameQueue draw_queue;
    gpu::Word submission_count{};
    unsigned returned_dcbs{}, suspended_dcbs{}, frame_dispatches{}, frame_budget_renewals{};
    std::optional<std::array<uint32_t, 2>> last_continuing_save_mount;
    std::chrono::milliseconds frame_timeout{};
    bool clockless_frames{};
    std::chrono::steady_clock::duration* measured_engine_time{};
    std::optional<gpu::Word> extended_cpu_after_submission;
    uint64_t submitted_counter{}, next_frame_counter_delta{}, submission_backend_us{};
    std::optional<gpu::Capture> recording;
    std::optional<gpu::SubmissionCapture> latest_submission;
    DynamicFrameCache dynamic_frame_cache;
    struct InitEnvSite { uint64_t pc, slot, return_pc; };
    std::optional<InitEnvSite> init_env;
    bool returned{};
    services::ExitHandlers handlers;
    services::ConstructorServices constructor_services;
    services::Heap heap;
    services::Ngs2 ngs2;
    std::optional<uint64_t> last_allocation, returned_system;
    bool returned_info{};
    services::Threads guest_threads;
    services::Dialogs dialogs;
    services::Uds uds;
    services::Agc agc;
    DynamicAgcState dynamic_agc_state;
    bool dynamic_agc{};
    bool headless_audio{};
    unsigned headless_audio_calls{};
    unsigned pad_feedback_calls{};
    const char* rejected_pixel_writer{};
    const char* rejected_event_caller{};
    std::optional<SamplerHandoffChecks> sampler_handoff;
    std::optional<PostSamplerCopyChecks> post_sampler_copy;
    const char* rejected_uc_copy{};
    RestoreChecks rejected_restore{};
    services::DirectMemory direct_memory;
    std::optional<uint32_t> thread_result;
    bool playing{};
    unsigned play_count{};
    unsigned looked_up{}, configured{};
    struct RackStatus {
        uint64_t id, size, handle;
        bool queried{};
        std::optional<uint64_t> returned{};
    };
    using Audio = services::Ngs2;
    std::array<RackStatus, 4> racks{{
        {Audio::sampler_id, Audio::sampler_buffer_size, Audio::sampler_handle},
        {Audio::submixer_id, Audio::submixer_buffer_size, Audio::submixer_handle},
        {Audio::reverb_id, Audio::reverb_buffer_size, Audio::reverb_handle},
        {Audio::mastering_id, Audio::mastering_buffer_size, Audio::mastering_handle},
    }};
    RackStatus& rack(uint64_t id) {
        for (auto& item : racks) if (item.id == id) return item;
        throw std::runtime_error("unsupported_ngs2_rack");
    }
    uint64_t allocation_size{};
    services::Sysmodule modules;
    bool returned_load{}, returned_query{};
    services::Pad pad;
    bool returned_pad_init{}, returned_pad_info{}, returned_copy{};
    std::optional<uint32_t> returned_user, returned_pad;
    services::UserService user_service;
    bool returned_user_service{};
    services::VideoOut video_out;
    services::VideoBuffers video_buffers;
    services::Shader shaders;
    // Only a DCB that returned from the checked queue reset is eligible.
    uint64_t command_buffer{}, command_base{};
    AgcVertices vertex_capture;
    std::optional<LinearTextureUpload> linear_upload;
    PublishedDraws published_draws;
    services::Counter counter;
    services::SystemStatus system_status;
    services::ThreadPad thread_pad;
    friend class ThreadWaits;
    Event dispatch_impl(std::span<const Trap>, uint64_t stop, const Event* checked_return,
                        class ServiceIndex*, NativeScalarCalls*, ThreadWaits* timed,
                        cpu::NativeScalarService* scoped = nullptr);
    void suspend(unsigned thread);
    void replace_thread(unsigned from, unsigned to);
    bool launching() const { return !joined_worker && waits.handoff_child.has_value(); }
    void handoff(const Event&, uint64_t caller, unsigned child);
    Event resume_parent(const Event&, bool finished);
    struct Worker {
        unsigned thread;
        cpu::Registers state;
        uint64_t sentinel;
        uint64_t payload{};
    };
    // Bounded cooperative pool. A slot is never recycled within a launch.
    std::array<Worker, 16> parked{};
    static constexpr uint64_t worker_stack_offset = 0x2000;
    static constexpr uint64_t worker_stack_top = worker_stack_offset + 0x40000;
    size_t parked_count{};
    Worker* joined_worker{};
    std::optional<uint32_t> returned_video_handle;
    services::GameIntent game_intent;
    bool returned_intent{};
    bool entered_main{};
    unsigned main_services{}, repeated_fills{}, continued_calls{}, guarded_releases{};
    unsigned decoded_streams{}, joined_workers{};
    unsigned texture_calls{}, texture_rows{}, texture_uploads{}, pixel_shaders{}, shader_calls{}, platform_calls{};
    bool entered_init{}, finished_init{};
    unsigned completed_ctors{}, completed_services{};
    Event run_dt_init(Event, std::span<const Trap>, const PreparedStartup&, std::stop_token);
    unsigned registrations{}, completed_callbacks{};
    Event finish_exit(Event, const AtexitSite&, std::stop_token);
    Event run_init_env(std::span<const Trap>);

public:
    ThreadWaits waits{*this};
    // Optional per-slot attribution of the existing measured engine intervals.
    std::function<void(unsigned, std::chrono::steady_clock::duration)> engine_interval;
    WorkerEvidence* worker_evidence{}; // Borrowed for one validation pass only.
    bool runnable_thread(unsigned id) const { return std::ranges::find(runnable, id) != runnable.end(); }
    // The launch owns this flag through the last dispatch. Never archive it.
    void bind_cancellation(const std::atomic_bool& stop) { interrupted = &stop; }
    void enable_scoped_slice_trace() { scoped_slice_sequence = 1; }

    // Serialized pad contexts have no archive representation. A restored
    // scheduler always uses the new launch's deadline and cancellation.
    template<class A> void checkpoint_dispatch(A& ar) {
        if (parked_count || waits.handoff_child) throw std::runtime_error("checkpoint_active_thread_pad");
        auto saved_quantum = quantum;
        auto saved_limit = max_ticks;
        ar(saved_quantum, saved_limit, runnable, next, previous, last_state, changes, elapsed);
        if (saved_quantum != quantum || saved_limit != max_ticks || elapsed > max_ticks ||
            (runnable.empty() ? next != 0 : next >= runnable.size()) || fast_service_ret)
            throw std::runtime_error("checkpoint_dispatch_state");
    }

    Session(cpu::Engine&, std::span<const unsigned> threads, uint64_t quantum,
            unsigned max_ticks, std::chrono::steady_clock::time_point deadline,
            bool requires_parallel = false, bool dynamic_agc = false);
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Event dispatch(std::span<const Trap> allowed = {}, uint64_t stop = 0,
                   const Event* checked_return = nullptr, class ServiceIndex* index = nullptr,
                   NativeScalarCalls* scalar = nullptr);
    // Optional per-session counters for validated service entries.
    std::unordered_map<uint64_t, uint64_t> trace_counts;
    void enable_fast_service_ret() { fast_service_ret = true; }
    void measure_engine_time(std::chrono::steady_clock::duration& elapsed) { measured_engine_time = &elapsed; }
    // Opt in before first dispatch. Only successfully retired draws are visible.
    void start_capture(gpu::Word queue_id);
    const gpu::Capture& capture() const;
    // While recording, retain the latest complete copy even if decoding failed.
    const auto& last_submission() const { return latest_submission; }
    int dispatch_draw(Trap submit_site, Trap flip_site, const Submit&, const Flip&,
                      const PresentFrame& = {});
    void register_read(Trap);
    void register_init_env(const PreparedStartup&);
    Event run_entry(std::span<const Trap>, const PreparedStartup&, std::stop_token);
    std::optional<DrawTimeline> draw_timeline;
    void report_draw_timeline(const gpu::SubmissionCapture& capture, uint64_t begin) {
        draw_timeline->emit(capture, begin, dynamic_agc_state.generation(), dynamic_agc_state.baseline());
    }
    // This hook is owned by launch() and invoked only at a checked live
    // SubmitDcb trap. It retains the Engine and Session for the real RET.
    std::function<bool(const Event&, gpu::Word)> on_dcb;
    std::function<bool(gpu::Word)> stop_after_dcb_return;
    void set_frame_budget(unsigned dispatches, std::chrono::milliseconds timeout,
                          std::optional<gpu::Word> extended_after = {}, bool clockless = false) {
        if (elapsed || !dispatches || timeout <= std::chrono::milliseconds::zero() || extended_after == 0u)
            throw std::invalid_argument("invalid_live_frame_budget");
        frame_dispatches = dispatches;
        frame_timeout = timeout;
        extended_cpu_after_submission = extended_after;
        clockless_frames = clockless;
    }
    // Called only after a verified live submission agrees to continue.
    void renew_frame_budget(std::chrono::steady_clock::time_point completed, gpu::Word sequence);
    void enable_headless_audio() { headless_audio = true; }
    void pump_audio(const services::AudioSink& sink) {
        sink.pump(ngs2, engine.memory(), direct_memory);
    }
    unsigned headless_audio_returns() const { return headless_audio_calls; }
    unsigned pad_feedback_returns() const { return pad_feedback_calls; }
    unsigned submissions_returned() const { return returned_dcbs; }
    unsigned submission_budget_renewals() const { return frame_budget_renewals; }
    auto continuing_save_mount_result() const { return last_continuing_save_mount; }
    unsigned prior_suspend() const { return suspended_dcbs; }
    uint64_t frame_counter_delta() const { return next_frame_counter_delta; }
    uint64_t gpu_backend_us() const { return submission_backend_us; }
    std::optional<uint64_t> allocation() const { return last_allocation; }
    std::optional<uint64_t> ngs2_handle() const { return returned_system; }
    std::optional<uint64_t> sampler_handle() const { return racks[0].returned; }
    std::optional<uint64_t> submixer_handle() const { return racks[1].returned; }
    bool submixer_queried() const { return racks[1].queried; }
    bool mastering_queried() const { return racks[3].queried; }
    std::optional<uint64_t> mastering_handle() const { return racks[3].returned; }
    bool reverb_queried() const { return racks[2].queried; }
    std::optional<uint64_t> reverb_handle() const { return racks[2].returned; }
    bool rack_info_returned() const { return returned_info; }
    unsigned play_events() const { return play_count; }
    std::optional<uint32_t> thread_status() const { return thread_result; }
    bool voice_playing() const { return playing; }
    unsigned voice_returns() const { return looked_up; }
    unsigned voice_controls() const { return configured; }
    bool sampler_queried() const { return racks[0].queried; }
    const services::VideoBuffers::Registration* video_registration() const {
        return returned_video_handle ? video_buffers.lookup(*returned_video_handle) : nullptr;
    }
    bool video_buffers_registered() const { return video_registration() != nullptr; }
    const char* pixel_writer_rejection() const { return rejected_pixel_writer; }
    const char* event_caller_check() const { return rejected_event_caller; }
    auto sampler_handoff_checks() const { return sampler_handoff; }
    auto post_sampler_copy_checks() const { return post_sampler_copy; }
    RestoreChecks restore_checks() const { return rejected_restore; }
    const char* uc_copy_contract() const { return rejected_uc_copy; }
    bool agc_initialized() const { return agc.initialized(); }
    bool uds_registered() const { return uds.registered(); }
    bool save_data_initialized() const { return dialogs.save_data_initialized(); }
    bool common_initialized() const { return dialogs.common_initialized(); }
    bool save_dialog_initialized() const { return dialogs.save_dialog_initialized(); }
    bool save_dialog_loaded() const { return modules.save_dialog_loaded(); }
    bool ngs2_loaded() const { return returned_load && modules.ngs2_loaded(); }
    bool ngs2_queried() const { return returned_query; }
    ScalarTrace scalar_trace{};
    void bind_pad(services::Pad::Source source) { pad.bind(std::move(source)); }
    bool pad_info_returned() const { return returned_pad_info; }
    bool copied() const { return returned_copy; }
    bool pad_initialized() const { return returned_pad_init; }
    std::optional<uint32_t> initial_user() const { return returned_user; }
    std::optional<uint32_t> pad_handle() const { return returned_pad; }
    std::optional<uint32_t> user_service_priority() const {
        return returned_user_service ? user_service.priority() : std::nullopt;
    }
    std::optional<uint32_t> video_out_handle() const { return returned_video_handle; }
    bool game_intent_returned() const { return returned_intent; }
    bool main_entered() const { return entered_main; }
    unsigned extra_fills() const { return repeated_fills; }
    unsigned main_returns() const { return main_services; }
    unsigned continued_libc_calls() const { return continued_calls; }
    unsigned verified_releases() const { return guarded_releases; }
    unsigned continued_shader_calls() const { return shader_calls; }
    unsigned continued_platform_calls() const { return platform_calls; }
    unsigned created_pixel_shaders() const { return pixel_shaders; }
    const services::DirectMemory& submission_mappings() const { return direct_memory; }
    DynamicCaptureStatus capture_register_resources(gpu::SubmissionCapture&, DrawInputRecording* = nullptr,
                                                   LiveCpuTiming* timing = nullptr,
                                                   bool optimize_capture = false);
    unsigned continued_texture_calls() const { return texture_calls; }
    unsigned continued_texture_rows() const { return texture_rows; }
    unsigned completed_decodes() const { return decoded_streams; }
    unsigned completed_joins() const { return joined_workers; }
    unsigned continued_texture_uploads() const { return texture_uploads; }
    bool dt_init_entered() const { return entered_init; }
    bool dt_init_returned() const { return finished_init; }
    unsigned constructors_returned() const { return completed_ctors; }
    unsigned service_returns() const { return completed_services; }
    unsigned atexit_returns() const { return registrations; }
    unsigned callbacks_returned() const { return completed_callbacks; }
    bool init_env_returned() const { return returned; }
    void preopen(uint64_t handle, std::vector<uint8_t> data);
    Event run_services(uint64_t stop = 0);
    // Cooperative _Pad operations after the caller validates the import,
    // executable entry and guest layout. Mapping failures abort the session.
    void construct_pad(uint64_t pad) { thread_pad.construct(engine.memory(), pad); }
    void destroy_pad(uint64_t pad) { thread_pad.destroy(engine.memory(), pad); }
    void launch_worker(const Event&, uint64_t entry, uint64_t tls, uint64_t sentinel);
    void signal_worker(const Event&);
    Event resume_launch(const Event&, uint64_t pad, uint64_t payload = 0);
    bool schedule_worker(const Event&);
    uint64_t worker_call(std::string_view nid, const Event&);
    void join_worker(const Event&);
    Event resume_join(const Event&);
    void enqueue(unsigned thread);
    void retire(unsigned thread);
    bool has_runnable() const { return !runnable.empty(); }
    unsigned switches() const { return changes; }
    unsigned ticks() const { return elapsed; }
    // Scoped execution resets its dispatch budget on each completed flip.
    // Only an opt-in watchdog renews the deadline, and never after expiry.
    // The checkpoint stores this interval's ticks. Lifetime call and event
    // counts belong to the scoped dispatcher and continue monotonically.
    void begin_scoped_flip_interval(std::chrono::seconds watchdog = {}) {
        elapsed = 0;
        if (watchdog <= std::chrono::seconds::zero() || cancelled()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < deadline) deadline = now + watchdog;
    }
    unsigned fast_service_ret_count() const { return fast_service_returns; }
    void enable_upload_slices(unsigned dispatches, std::chrono::milliseconds timeout,
                              bool preserve_join_time, bool live_progression) {
        if (elapsed) throw std::logic_error("session_already_running");
        slices = {dispatches, timeout};
        slices.preserve_join_time = preserve_join_time;
        slices.live_progression = live_progression;
    }
    PostJoinTiming post_join_timing() const { return post_join; }
    unsigned execution_slices() const { return slices.count; }
    auto current_deadline() const { return deadline; }
    bool deadline_expired() const {
        using Clock = std::chrono::steady_clock;
        return deadline != Clock::time_point::max() && Clock::now() >= deadline;
    }

};
}
