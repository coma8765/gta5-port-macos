#include "checkpoint/archive.hpp"
#include "rolling_checkpoint.hpp"
#include "arm_launch.hpp"
#include "scoped_live.hpp"
#include "runtime/selected_executable.hpp"
#include "service_timer.hpp"
#include "callback_profile.hpp"
#include "cpu/native_threads.hpp"
#include "window_frame.hpp"
#include "scoped_validation.hpp"
#include "scoped_compare_progress.hpp"
#include "scoped_cpu_timing.hpp"
#include "scoped_frame_timing.hpp"
#include "runtime/additional_services.hpp"
#include "scoped_stream.hpp"
#include "scoped_submit.hpp"
#include "runtime/auxiliary_submit.hpp"
#include "live_reuse.hpp"
#include "scoped_sync.hpp"
#include "scoped_record.hpp"
#include "scoped_growth.hpp"
#include "scoped_signal.hpp"
#include "scoped_catch.hpp"
#include "scoped_bsearch.hpp"
#include "scoped_finalize.hpp"
#include "scoped_once.hpp"
#include "scoped_qsort.hpp"
#include "scoped_np_callbacks.hpp"
#include "scoped_json_init.hpp"
#include "scoped_event_op.hpp"
#include "scoped_acb.hpp"
#include "scoped_packets.hpp"
#include "scoped_dma.hpp"
#include "scoped_patch.hpp"
#include "scoped_video.hpp"
#include "queue_completion.hpp"
#include "scoped_driver.hpp"
#include "scoped_shader_image.hpp"
#include "scoped_capture.hpp"
#include "scoped_compute_diagnostic.hpp"
#include "scoped_graphics.hpp"
#include "scoped_chain_draw.hpp"
#include "scoped_chain_sync.hpp"
#include "scoped_readback.hpp"
#include "scoped_indexed.hpp"
#include "scoped_image_copy.hpp"
#include "scoped_queue.hpp"
#include "scoped_compute_submission.hpp"
#include "scoped_automatic.hpp"
#include "../gpu/save.hpp"
#include "scoped_entry.hpp"
#include "scoped_initializers.hpp"
#include "scoped_plugins.hpp"
#include "session_heap.hpp"
#include "services/allocation_trace.hpp"
#include "services/scoped_batch.hpp"
#include "services/batch11.hpp"
#include "services/scoped_query.hpp"
#include "services/scoped_shader.hpp"
#include "services/scoped_fusion.hpp"
#include "services/scoped_fusion_storage.hpp"
#include "scoped_schedule.hpp"
#include "cpu/native_service_text.hpp"
#ifdef PS5_ARM_NATIVE_SERVICES
#include "scoped_scalar.hpp"
#endif
#include "services/scoped_equeue.hpp"
#include "services/guest_clock.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/module_read.hpp"
#include "runtime/service_index.hpp"
#include "runtime/service_registry.hpp"
#include "runtime/session.hpp"
#include "services/init_env.hpp"
#include "services/game_intent.hpp"
#include "services/mount.hpp"
#include "services/save_stat.hpp"
#include "services/guest_files.hpp"
#include "services/scalar_math.hpp"

#include <iostream>
#include <mach-o/dyld.h>
#include <thread>
#include <type_traits>
#include <unordered_map>

namespace ps5::runtime::live_profile {
void renderer_identity(checkpoint::Hash&, const uint8_t*);
namespace {
using ServiceTimer = BasicServiceTimer<[] { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }>;

using CallbackStep = CallbackProfile::Step<ServiceTimer>;
using Route = CallbackProfile::Route;
static_assert(ScopedWorkers::max_workers + 1 <= CallbackProfile::capacity);

// Static owners may be linked after the common CPU archive was built.
// Bind the exact running image, including its generated native program.
void native_identity(checkpoint::Hash& hash, const Checkpoints& options) {
    const auto* header = _dyld_get_image_header(0);
    if (!header || header->magic != MH_MAGIC_64) throw std::runtime_error("checkpoint_native_image");
    auto* command = reinterpret_cast<const load_command*>(reinterpret_cast<const mach_header_64*>(header) + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (command->cmd == LC_UUID) {
            const auto& id = reinterpret_cast<const uuid_command*>(command)->uuid;
            hash.string("PS5STATE/5/scoped-abi2/services54-exception-handlers/arm64-checked-fex-v2/x86_64");
            if (options.renderer_compatible) renderer_identity(hash, id);
            else hash.add(id, sizeof(id));
            hash.scalar(options.automatic_direct);
            hash.scalar(options.automatic_allocations);
            hash.scalar(options.expanded_shader_registry());
            hash.scalar(uint64_t(options.apr_read_budget()));
            hash.scalar(uint32_t(options.qsort_limit()));
            hash.scalar(services::ScopedMap::large_budget);
            hash.scalar(services::ScopedDirect::capacity);
            hash.scalar(options.guest_clock_divisor);
            hash.scalar(options.seconds);
            for (auto name : {"PS5_EXPERIMENT_ARM_SERVICE_RESUME", "PS5_FEX_GOAL30", "PS5_FEX_ADMIT",
                              "PS5_INDEXED_FIRST_DRAW", "PS5_INDEXED_SPIRV_VAL", "PS5_INDEXED_TRANSLATE_STAGE"}) {
                const char* value = std::getenv(name);
                hash.string(value ? value : "");
            }
            return;
        }
        command = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(command) + command->cmdsize);
    }
    throw std::runtime_error("checkpoint_native_image");
}

struct Progress {
    uint64_t workers_started{}, worker_create_errors{}, workers_exited{}, worker_calls{};
    uint64_t fallback_calls{}, calls{}, pc{}, trap{}, caller{}, fault{};
    uint64_t map_prot{}, map_bytes{}, map_result{}, mapped_bytes{}, rejected_at_bytes{};
    uint64_t fill_bytes{}, batches{}, batch_result{};
    std::optional<ScopedCapture> stream;
    // Diagnostic state belongs to this host pass only, never to the archive.
    std::unique_ptr<ScopedValidation> validation;
    std::unique_ptr<services::SemaphoreEvidence> semaphores;
    MenuProbe menu;
    IndexedDispatchAudit indexed_audit;
    const char* capture_path{};
    const char* submission = "not_reached";
    bool saved{};
    std::array<uint32_t, compute_end> serials{};
    uint32_t guest_queue{}, first_opcode{};
    uint64_t retired_dma{}, retired_waits{}, retired_acquires{}, indexed_flips{}, chain_flips{};
    uint64_t retired_submissions{}, retired_releases{}, suspend_points{};
    uint64_t release_packets{}, acquire_packets{};
    uint64_t command_words{}, agc_version{}, defaults_queries{}, shader_calls{};
    std::string nid;
    std::optional<int32_t> terminal_error;
    bool executed{};
    std::optional<bool> source_unchanged;
    uint64_t busiest_return{}, busiest_count{}, window_end{};
    services::ScopedPlatform platform;

    uint64_t events{};
    checkpoint::Hash sequence, commands;
    uint64_t observed{}, buffers{};

    static void print_digest(checkpoint::Digest digest) {
        static constexpr char hex[] = "0123456789abcdef";
        for (auto b : digest) std::cerr << hex[b >> 4] << hex[b & 15];
    }

    void report_trace() {
        std::cerr << "checkpoint_observed=" << observed << " sequence_sha256=";
        print_digest(sequence.finish());
        std::cerr << " submissions=" << buffers << " commands_sha256=";
        print_digest(commands.finish());
        std::cerr << '\n';
    }

    void checkpoint(checkpoint::Archive& ar) {
        bool synchronized = std::string_view(submission) == "synchronization";
        bool graphics = std::string_view(submission) == "graphics";
        ar(workers_started, worker_create_errors, workers_exited, worker_calls, fallback_calls,
           calls, pc, trap, caller, fault, map_prot, map_bytes, map_result, mapped_bytes,
           rejected_at_bytes, fill_bytes, batches, batch_result, serials, guest_queue, first_opcode,
           retired_submissions, retired_releases, retired_dma, retired_waits, retired_acquires, indexed_flips, chain_flips, synchronized, graphics,
           suspend_points, release_packets, acquire_packets,
           command_words, agc_version, defaults_queries, shader_calls, nid, busiest_return,
           busiest_count, window_end, events, platform);
        if (ar.loading()) submission = graphics ? "graphics" : synchronized ? "synchronization" : retired_submissions ? "release_only" : "not_reached";
    }

    void print(std::string_view reason, const gpu::Error* gpu_error = nullptr) const {
        constexpr std::string_view safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+-";
        if (reason.empty() || reason.size() > 96 || reason.find_first_not_of(safe) != reason.npos)
            reason = "scoped_execution_error";
        if (semaphores) semaphores->report(std::cerr);
        if (validation) validation->report(std::cerr, reason, events, calls, gpu_error);
        std::cout << "{";
        if (terminal_error) std::cout << R"("terminal_error":)" << *terminal_error << ',';
        if (platform.music_disabled) std::cout << R"("music_player_disabled":true,)";
        if (platform.abnormal_reports)
            std::cout << R"("abnormal_termination_reports":)" << platform.abnormal_reports << ',';
        if (source_unchanged) std::cout << std::boolalpha << R"("source_unchanged":)" << *source_unchanged << ',';
        if (menu.enabled()) {
            menu.print_input(std::cout);
            std::cout << R"(,"menu_restored_flips":)" << menu.restored_flips
                      << R"(,"menu_fresh_surfaces":)" << menu.fresh_surfaces
                      << R"(,"menu_captures":)" << menu.captures
                      << R"(,"automatic_dispatches":)" << menu.automatic_dispatches
                      << R"(,"automatic_flips":)" << menu.automatic_flips
                      << R"(,"chain_dispatches":)" << menu.chain_dispatches
                      << R"(,"feedback_dispatches":)" << indexed_audit.feedback_dispatches
                      << R"(,"shared_feedback_draws":)" << indexed_audit.shared_feedback_draws
                      << R"(,"cpu_feedback_draws":)" << indexed_audit.cpu_feedback_draws
                      << R"(,"shared_indexed_flips":)" << indexed_audit.shared_flips
                      << R"(,"translated_display_draws":)" << indexed_audit.translated_display_draws
                      << R"(,"specialized_attempts":)" << indexed_audit.specialized_attempts << ',';
        }
        std::cout << std::boolalpha << "\"executed\":" << executed
                  << ",\"reason\":\"" << reason << "\",\"service_count\":" << calls
                  << ",\"fallback_calls\":" << fallback_calls
                  << ",\"workers_started\":" << workers_started
                  << ",\"worker_create_errors\":" << worker_create_errors << ",\"workers_exited\":" << workers_exited
                  << ",\"worker_calls\":" << worker_calls
                  << ",\"batches\":" << batches << ",\"batch_result\":" << batch_result
                  << ",\"map_prot\":" << map_prot << ",\"map_bytes\":" << map_bytes << ",\"map_result\":" << map_result
                  << ",\"agc_version\":" << agc_version << ",\"defaults_queries\":" << defaults_queries
                  << ",\"guest_queue\":" << guest_queue << ",\"first_opcode\":" << first_opcode
                  << ",\"suspend_points\":" << suspend_points
                  << ",\"retired_submissions\":" << retired_submissions << ",\"retired_releases\":" << retired_releases
                  << ",\"retired_dma\":" << retired_dma << ",\"retired_waits\":" << retired_waits
                  << ",\"retired_acquires\":" << retired_acquires
                  << ",\"indexed_flips\":" << indexed_flips
                  << ",\"chain_flips\":" << chain_flips
                  << ",\"release_packets\":" << release_packets << ",\"acquire_packets\":" << acquire_packets
                  << ",\"shader_calls\":" << shader_calls
                  << ",\"mapped_bytes\":" << mapped_bytes << ",\"rejected_at_bytes\":" << rejected_at_bytes
                  << ",\"fill_bytes\":" << fill_bytes
                  << ",\"window_end\":" << window_end << ",\"busiest_return_pc\":" << busiest_return
                  << ",\"busiest_count\":" << busiest_count
                  << ",\"guest_pc\":" << pc << ",\"trap_pc\":" << trap << ",\"return_pc\":" << caller
                  << ",\"fault_address\":" << fault << ",\"nid\":\""
                  << (nid.find_first_not_of(safe) == nid.npos ? nid : "") << "\""
                  << ",\"graphics_submission\":\"" << submission << "\",\"command_words\":" << command_words
                  << ",\"capture_file\":\"" << (saved ? "saved" : "none") << "\",\"frames\":0}\n" << std::flush;
    }
};

void execute(cpu::Engine& engine, const loader::Plan& plan, PreparedStartup& startup,
             const services::NativeObjects& objects, services::ScopedCxx& cxx,
             const services::ScopedProcess& process, const content::Tree& tree,
             const content::Application& application, Progress& progress,
             const std::atomic_bool& interrupted, const Checkpoints& options, const SessionHeap& layout,
             Window* host, const std::optional<IndexedCompilerTools>& indexed_tools) {
    using scoped_detail::check;
    std::optional<ScopedCpuTiming> timing;
    if (options.skip_draw_flips || ScopedCpuTiming::enabled()) timing.emplace(progress.calls, progress.indexed_flips, progress.chain_flips);
    auto* const validation = progress.validation.get();
    auto complete_service = [&] {
        if (validation) validation->completed();
        ++progress.calls;
        if (timing) timing->completed();
    };
    services::ReservedMemory address_space(options.large_mappings, options.extended_mappings,
                                           options.automatic_direct);
    auto& [vm, direct, mappings] = address_space;
    if (options.automatic_allocations) direct = services::ScopedDirect::large();
    ScopedBatches batches;
    auto& mapper = std::get<services::Batch4>(batches.handlers);
    ScopedVideo video;
    const auto map_direct = [&](const cpu::Registers& args) {
        const auto result = address_space.map(engine, args, mapper, video.pins());
        progress.mapped_bytes = mappings.mapped_bytes();
        if (result && !progress.map_result) {
            progress.rejected_at_bytes = progress.mapped_bytes;
            progress.map_prot = uint32_t(args.rdx);
            progress.map_bytes = args.rsi;
            progress.map_result = result;
        }
        return result;
    };
    uint32_t suspended_serial{};
    QueueCompletion completions{gpu::video_slot_count};
    ScopedReadback readback;
    ScopedQueueRegisters queue_registers;
    ScopedWaveCache wave_cache;
    services::ScopedAudio audio;
    services::ScopedAjm ajm;
    services::ScopedExceptions exceptions;
    auto owns_handler = [&](uint64_t address) {
        return std::ranges::any_of(plan.modules, [&](const auto& owner) {
            return ScopedThreadExit::executable(owner, address);
        });
    };
    services::ScopedPad pad;
    // Leave the pad unbound while the archive is being validated.
    if (host && !options.enabled()) pad.bind(host->pad_source());
    auto& menu = progress.menu;
    services::ScopedUser users;
    services::ScopedWeb web;
    services::ScopedNetwork network;
    services::ScopedMedia media;
    services::ScopedJsonValues json_values;
    services::ScopedLibcRuntime crt;
    services::ScopedLibcCore libc_core;
    services::ScopedCxxLifetime lifetime;
    ScopedCatch unwind;
    services::ScopedSystemExtra system_extra;
    services::ScopedOffline offline;
    AdditionalServices additional;
    services::ScopedNp np;
    services::GameIntent intent;
    services::ScopedJson json;
    services::ScopedNpManager manager;
    ScopedUpdateModule updates;
    services::ScopedModules modules;
    services::ScopedOptional optional;
    services::ScopedTrophy trophy;
    ScopedUds uds;
    services::ScopedPeripherals peripherals;
    services::ScopedAv av;
    services::ScopedGuestDialogs guest_dialogs;
    services::ScopedAgc agc;
    services::ScopedShader shaders(options.expanded_shader_registry());
    services::SystemStatus system;
    services::ScopedDialogs dialogs;
    services::ScopedPosix posix;
    services::ScopedEventFlag flags;
    services::ScopedThreadAttrs attrs;
    services::ScopedAppContent app(application.user_defined_params);
    services::ScopedPlayGo playgo(tree);
    services::Random random;
    services::Counter counter;
    services::Heap heap;
    std::stop_source session_stop;
    const auto session_token = session_stop.get_token();
    IndexedLiveQueue indexed_queue(indexed_tools,bool(options.load),session_token,
                                   live_mixed_renderer(indexed_tools));
    services::GuestFiles files(tree, session_token);
    ServiceRegistry base_registry{random, counter, system, intent, heap, startup.targets, &files};
    // Scaled RDTSC and kernel counter imports share one session origin.
    // The engine outlives this stack frame, including on a diagnostic stop.
    struct TscBinding {
        cpu::Engine& engine;
        bool scaled;
        ~TscBinding() { if (scaled) cpu::set_scoped_tsc(engine, nullptr, nullptr); }
    };
    if (options.guest_clock_divisor != 1)
        cpu::set_scoped_tsc(engine, &counter, [](void* p) {
            return static_cast<services::Counter*>(p)->read();
        });
    const TscBinding tsc{engine, options.guest_clock_divisor != 1};
    services::FallbackKernel kernel(nullptr, scoped_fs);
    services::ScopedEqueue queues;
    services::ScopedApr apr(files, &queues, &mapper.counters, options.apr_read_budget());
    const auto out = std::ranges::find(objects.exports(), services::scoped_stdout_nid, &loader::NativeExport::nid);
    const auto stdout_address = out == objects.exports().end() ? 0 : out->address;
    services::ThreadPad thread_pad;
    uint64_t pad_parent{};
    services::Ngs2 ngs2;
    map_startup_heap(engine, layout.arenas);
    heap.enable_secondary_arena(secondary_bytes(layout.arenas));
    services::AllocationTrace allocation_trace(secondary_bytes(layout.arenas), options.load != nullptr);
    services::NativeLibc libc;
    ServiceIndex allowed;
    auto allow = [&](uint64_t pc) { allowed.insert({pc, pc + 1}); };
    allow(callbacks);
    allow(callbacks + 1);
    allow(json_pure_virtual);
    auto begin_heap = [&] {
        check(cxx.begin_initializer(engine.memory()) == process.initialize &&
              cxx.allocator_callbacks() == process.allocator, "invalid_scoped_heap_initializer");
    };
    // PRX constructors can allocate before the main CRT reaches _init_env.
    // Use the same checked main-thread CALL/return sequence as the libraries.
    // The later CRT call keeps its ordinary verified RET stub.
    const bool early_heap = process.initialize && !startup.constructors.empty();
    if (early_heap) {
        begin_heap();
        startup.constructors.insert(startup.constructors.begin(), {process.initialize, plan.modules.front().name});
    }
    ScopedCallbacks initial;
    uint64_t init_trap{};
    for (const auto& [pc, binding] : startup.targets) {
        allowed.insert({pc, pc + 1}, binding);
        if (binding->deferred || binding->required.module != "libc.prx") continue;
        const auto nid = std::string_view(binding->symbol).substr(0, 11);
        if (early_heap && nid == "bzQExy189ZI") continue;
        if (const auto target = process.replacement(nid)) {
            initial.install(engine, pc, target, nid == services::posix_memalign_nid ||
                                              nid == services::reallocalign_nid);
            allow(pc + 14);
            if (nid == "bzQExy189ZI") init_trap = pc;
        }
    }
    for (const auto& [pc, object] : objects.traps()) allow(pc);
    ScopedWorkers workers(engine, plan.modules);
    allow(ScopedWorkers::return_trap);
    allow(ScopedThreadExit::stop);
    constexpr auto growth_stub = callbacks + 0x100;
    constexpr auto growth_stop = ScopedGrowth::stop(growth_stub);
    ScopedGrowth::install(engine, growth_stub);
    allow(growth_stop);
    ScopedBsearch searches;
    const auto* search_option = std::getenv("PS5_EXPERIMENT_BSEARCH");
    const bool specialize_search = search_option && std::string_view(search_option) == "1";
    constexpr auto search_stub = callbacks + 0x140;
    static_assert(search_stub > growth_stop + 1 && ScopedBsearch::stop(search_stub) + 1 < callbacks + page);
    ScopedBsearch::install(engine, search_stub);
    allow(ScopedBsearch::stop(search_stub));
    const auto* proofs = std::getenv("PS5_EXPERIMENT_CALLBACK_PROOFS");
    ScopedQsort sorts(options.qsort_limit(), proofs && std::string_view(proofs) == "1");
    constexpr auto sort_stub = callbacks + 0x180;
    static_assert(sort_stub > ScopedBsearch::stop(search_stub) + 1 && ScopedQsort::stop(sort_stub) + 1 < callbacks + page);
    ScopedQsort::install(engine, sort_stub);
    allow(ScopedQsort::stop(sort_stub));
    ScopedJsonInit json_init(posix);
    constexpr auto json_stub = callbacks + 0x1c0;
    static_assert(json_stub > ScopedQsort::stop(sort_stub) + 1 && ScopedJsonInit::stop(json_stub) + 2 < callbacks + page);
    ScopedJsonInit::install(engine, json_stub);
    allow(ScopedJsonInit::stop(json_stub));
    ScopedNpCallbacks notifications;
    constexpr auto np_stub = callbacks + 0x200;
    static_assert(np_stub > ScopedJsonInit::stop(json_stub) + 1 && ScopedNotification::stop(np_stub) + 1 < callbacks + page);
    ScopedNotification::install(engine, np_stub);
    allow(ScopedNotification::stop(np_stub));
    ScopedFinalize finalize;
    constexpr auto finalize_stub = callbacks + 0x240;
    static_assert(finalize_stub > ScopedNotification::stop(np_stub) + 1 &&
                  ScopedFinalize::stop(finalize_stub) + 1 < callbacks + page);
    ScopedFinalize::install(engine, finalize_stub);
    allow(ScopedFinalize::stop(finalize_stub));
    static_assert(ScopedInitializers::stub > ScopedFinalize::stop(finalize_stub) + 1);
    ScopedInitializers initializers(startup);
    if (initializers.pending()) allow(ScopedInitializers::stop);
    static_assert(ScopedPlugins::stub >= ScopedInitializers::stub + 64);
    ScopedPlugins plugins(engine, tree, plan, startup, objects, base_registry, allowed, cxx);
    ScopedOnce once;
    constexpr auto once_stub = callbacks + 0x340;
    static_assert(once_stub > ScopedPlugins::finished + 1 && ScopedOnce::stop(once_stub) + 1 < callbacks + page);
    ScopedOnce::install(engine, once_stub);
    allow(ScopedOnce::stop(once_stub));
    ScopedSignal signals;
    constexpr auto signal_stub = callbacks + 0x380;
    static_assert(signal_stub > ScopedOnce::stop(once_stub) + 1 && ScopedSignal::stop(signal_stub) + 1 < callbacks + page);
    ScopedSignal::install(engine, signal_stub);
    allow(ScopedSignal::stop(signal_stub));
    constexpr auto catch_stub = callbacks + 0x3c0;
    static_assert(catch_stub > ScopedSignal::stop(signal_stub) + 1 &&
                  catch_stub + ScopedCatch::code.size() <= callbacks + page);
    engine.write(catch_stub, ScopedCatch::code);
    struct Growth {
        ScopedGrowth link;
        ScopedContextOp op;
        std::string nid;
        bool fallback{};
        uint64_t caller{};
    };
    std::unordered_map<unsigned, Growth> growing;
    auto callback_profile = options.load ? nullptr : CallbackProfile::open(progress.retired_submissions, false);
    CallbackStep constructors(initializers.pending() ? callback_profile.get() : nullptr, 0, Family::initialize);
    const auto main_thread = engine.create(initializers.install(engine));
    constructors.child(main_thread);
    const std::array threads{main_thread};
    // Startup can generate sample buffers with tens of millions of scalar
    // imports while workers run. Keep the independent wall-clock deadline.
    std::atomic_bool cancelled{};
    Session session(engine, threads, 100000, 100'000'000,
                    std::chrono::steady_clock::now() + std::chrono::seconds(options.seconds));
    if (const char* trace = std::getenv("PS5_TRACE_SCOPED_SLICES"); trace && std::string_view(trace) == "1")
        session.enable_scoped_slice_trace();
    session.bind_cancellation(cancelled);
    auto deliver_signal = [&](const ScopedWorkers::Worker& receiver, uint64_t handler) {
        session.waits.interrupt_wait(receiver.thread, [&](const Event& pending, uint64_t link) {
            const auto& saved = pending.exit.state;
            const auto binding = startup.targets.find(pending.exit.trap_pc);
            check(binding != startup.targets.end() && binding->second->required.module == "libkernel.prx" &&
                  saved.fs == receiver.fs, "unsupported_guest_signal_target");
            const auto nid = binding->second->symbol.substr(0, 11);
            check((nid == services::scoped_umtx_nid && uint32_t(saved.rsi) == 2 && !saved.r8) ||
                  services::scoped_posix::operation(nid) == services::scoped_posix::mutex_lock,
                  "unsupported_guest_signal_target");
            signals.enter(engine, receiver.thread, saved, link, receiver.bottom, receiver.top, signal_stub, handler);
        });
    };
    // Also interrupt a CPU slice already running on the backend.
    std::jthread cancel([&](std::stop_token stop) {
        while (!stop.stop_requested() && !interrupted && !(host && host->closed))
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        // Also cancel outstanding setup on a normal return or early error.
        session_stop.request_stop();
        if (!stop.stop_requested()) {
            cancelled = true;
            engine.cancel();
        }
    });
    if (options.prepare_render && !options.next_submission) options.prepare_render(session_token);
    // End before the cancellation watcher joins, including on errors.
    struct FinishTiming {
        std::optional<ScopedCpuTiming>& timing;
        ~FinishTiming() { timing.reset(); }
    } finish_timing{timing};
    ScopedFrameTiming frames;
    auto& engine_time = timing ? timing->engine : frames.engine;
    if (host || timing) session.measure_engine_time(engine_time);
    const auto& image = plan.modules.front();
    // A service can have a different library suffix and slot in each PRX.
    // Retain only alternatives to the canonical binding for this PC.
    std::unordered_map<uint64_t, std::vector<const loader::Binding*>> aliases;
    if (plan.modules.size() > 1) {
        for (const auto& b : plan.bindings) {
            if (b.selected && b.selected->source == loader::ProviderSource::runtime &&
                b.selected->identity.kind == loader::SymbolKind::function &&
                startup.targets.at(b.value)->module != b.module)
                aliases[b.value].push_back(&b);
        }
    }
    ScopedSchedule schedule(session, kernel, {main_thread, scoped_fs, top - scoped_stack_size, top, false},
                            initial, scoped_errno_address);
    // Retain only the busiest caller in the last completed 4096-call
    // window. This bounds diagnostic storage regardless of session length.
    std::unordered_map<uint64_t, unsigned> recent;
    unsigned window = 0;
    auto record_caller = [&](uint64_t ret, unsigned count) {
        recent[ret] += count;
        window += count;
        if (window == 4096) {
            const auto top_site = std::max_element(recent.begin(), recent.end(),
                [](auto a, auto b) { return a.second < b.second || (a.second == b.second && a.first > b.first); });
            progress.busiest_return = top_site->first;
            progress.busiest_count = top_site->second;
            progress.window_end += window;
            window = 0;
            recent.clear();
        }
    };
    bool initialized = false;
    // Only the loader and immutable callback targets are rebuilt. All mutable
    // scoped providers live here, including the file table.
    // Reserve event capacity before the first guest store. A full notification
    // queue must not turn a published surface into a failed submission.
    auto prepare_flip = [&] { services::Batch4::prepare_flip(queues); };
    auto flip_ticks = [&] {
        prepare_flip();
        return counter.read();
    };
    auto batch_flip = [&](uint64_t argument, uint64_t ticks) {
        services::Batch4::on_flip(queues, argument, ticks);
        session.waits.notify_queues(queues);
    };
    uint64_t skipped{};
    uint32_t window_sequence{};
    auto surface_flip = [&](const ScopedGraphicsResult& flip, uint64_t ticks) {
        launch_timing.flip();
        batch_flip(flip.argument, ticks);
        session.begin_scoped_flip_interval(options.flip_watchdog);
        auto output = [&] {
            output_scoped_flip(engine, video, flip.handle, flip.index, readback,
                host && !host->closed && !interrupted, [&](uint32_t width, uint32_t height, auto&& rgba) {
                    const auto sample = frames.flip(engine_time);
                    host->present(make_window_frame(width, height, rgba), ++window_sequence,
                                  sample.guest_us, flip.gpu_us, sample.runtime_us);
                });
        };
        if (menu.enabled()) menu.select(video.retired_surface_sequence(flip.index), output);
        else output();
    };
    const auto clock_ticks = [&] {
        const auto elapsed = services::GuestClock::steady_now().time_since_epoch();
        const auto tick = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 10);
        if (progress.stream) progress.stream->clock(tick);
        return tick;
    };
    struct Parked {
        ScopedCommandChain chain;
        gpu::SubmissionCapture capture;
        uint64_t descriptor;
        ScopedChainState state;
    };
    std::optional<Parked> parked;
    std::optional<ScopedComputeSubmission> pending_compute;
    auto resume_compute = [&] {
        if (!pending_compute || !pending_compute->ready(engine,mappings)) return;
        auto owned = [&](uint64_t at,uint64_t bytes,bool code) {
            return owns_shader_range(engine,mappings,heap,plan,at,bytes,code);
        };
        ScopedSyncResult result;
        auto ticket=completions.reserve();
        completions.publish(ticket,[&] {
            result=pending_compute->execute(engine,mappings,shaders,owned,clock_ticks);
        });
        pending_compute.reset();
        progress.retired_releases+=result.releases;
        progress.retired_waits+=result.waits;
        progress.retired_acquires+=result.acquires;
        ++progress.retired_submissions;
        progress.submission="compute";
        session.waits.wake();
    };
    auto execute_segment = [&](ScopedCommandChain chain, gpu::SubmissionCapture& capture,
                               uint64_t descriptor, ScopedChainState state) {
        auto pending_registers = queue_registers;
        const auto owned = [&](uint64_t at, uint64_t bytes, bool code) {
            return owns_shader_range(engine, mappings, heap, plan, at, bytes, code);
        };
        std::optional<ScopedWriteSet> writes;
        ScopedGraphicsResult flip;
        try {
            const auto compute = prepare_chain_compute(engine, mappings, shaders, descriptor,
                capture, chain, pending_registers, owned);
            auto& journal = writes.emplace(engine, mappings, compute ? compute->capture : capture,
                                           descriptor, ScopedWriteSet::ChainVm{&vm});
            const auto scanout = video.pins();
            flip = stage_scoped_chain(capture, chain, journal, clock_ticks,
                [&](auto packets, ScopedWriteSet& batch, uint32_t, uint32_t) {
                    stage_scoped_chain_draw(engine, mappings, shaders, state, pending_registers,
                                            packets, batch, owned, scanout);
                    state.draw_seen = true;
                }, [&](uint32_t handle, uint32_t index) {
                    check(!state.render_target && !state.last_target, "invalid_scoped_render_wait");
                    state.render_target = video.validate_render_wait(engine, mappings, handle, index);
                    state.render_handle = handle;
                    state.render_index = index;
                }, compute ? &*compute : nullptr, &wave_cache, state.draw_seen);
            state.stage(journal);
        } catch (...) {
            dump_scoped_compute_isa(engine, mappings, shaders, descriptor, capture, owned);
            throw;
        }
        auto& journal = *writes;
        if (flip.handle) {
            video.validate_surface(engine, mappings, flip.handle, flip.index);
            const auto& group = *video.registration(flip.handle);
            const auto attr = std::bit_cast<std::array<uint32_t,20>>(group.attribute);
            check(!attr[1] && !attr[5] && attr[8] == 0x22000000 && attr[9] == 0x80000000 &&
                  (!state.render_target || (state.render_handle == flip.handle && state.render_index == flip.index &&
                                            state.render_target == group.address(flip.index))) &&
                  state.last_target == group.address(flip.index) &&
                  state.cx.at(0x3b0) == (((attr[3]-1)<<14) | (attr[4]-1)), "invalid_scoped_surface_flip");
        } else {
            check(chain.rewind != 0, "missing_scoped_rewind");
        }
        const auto ticks = flip.handle ? flip_ticks() : 0;
        video.complete_graphics(completions, flip, ticks, [&] {
            journal.commit();
            queue_registers = pending_registers;
        });
        if (progress.stream) progress.stream->committed();
        if (flip.handle) {
            ++progress.chain_flips;
            if (timing) timing->chain_flip();
            surface_flip(flip, ticks);
        } else {
            parked.emplace(Parked{std::move(chain), std::move(capture), descriptor, std::move(state)});
        }
        return flip.sync;
    };
    auto resume_graphics = [&] {
        if (!parked || !scoped_rewind_ready(engine, mappings, parked->chain, parked->capture)) return;
        ScopedFrameTiming::Graphics graphics_time(host ? &frames : nullptr);
        struct RewindTimer {
            uint64_t flips;
            uint64_t start = ServiceTimer::active() ? clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) : 0;
            ~RewindTimer() {
                if (ServiceTimer::active())
                    std::fprintf(stderr, "REWIND_NS %llu %llu\n", flips,
                                 clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - start);
            }
        } timer{progress.indexed_flips + progress.chain_flips};
        auto current = std::move(*parked);
        parked.reset();
        auto chain = resume_scoped_chain(engine, mappings, current.chain, current.capture, current.descriptor);
        const auto result = execute_segment(std::move(chain), current.capture,
                                            current.descriptor, std::move(current.state));
        progress.retired_releases += result.releases;
        progress.retired_waits += result.waits;
        progress.retired_acquires += result.acquires;
        if (!parked) {
            ++progress.retired_submissions;
            progress.submission = "graphics";
            if (progress.stream) progress.stream->retire();
        }
        session.waits.wake();
    };
    auto state = [&](checkpoint::Archive& ar) {
        const auto slots = cpu::checkpoint_native(engine, ar);
        // The comparable guest image ends here. Provider state includes host clocks.
        if (options.stop_after_checkpoint) std::cerr << "checkpoint_cpu_end=" << ar.bytes_written() << '\n';
        // Preserve the reserved pending-dispatch and replay fields in the
        // native archive. Saving is only allowed between complete dispatches.
        std::optional<Event> pending;
        uint64_t prefix{};
        ar.resume_clock();
        initializers.checkpoint(ar);
        ar(progress, pending, initialized, workers, schedule, recent, window,
           cxx, vm);
        address_space.checkpoint_automatic(ar);
        ar(video, audio, ajm, pad, users, web, network, media, json_values, crt, system_extra, offline, additional, np, intent, json, json_init,
           manager, updates, modules, optional, trophy, uds, peripherals, guest_dialogs, av, agc, shaders, system, dialogs,
           posix, flags, queue_registers, attrs, app, playgo, random, counter, kernel, files, queues, apr, heap, libc, batches, libc_core);
        exceptions.checkpoint(ar, owns_handler);
        heap.checkpoint_usage(ar);
        ar(suspended_serial);
        if (pending) throw std::runtime_error("checkpoint_pending_dispatch");
        for (const auto& m : mappings.query_mappings()) {
            const auto p = m.protection;
            const unsigned flags = p == 0x30 ? 0 : p & 2 ? 6 : 4;
            if ((m.flags != services::ScopedMap::prt_flag && mapper.overlaps_amm(m.address, m.size)) ||
                !cpu::native_checkpoint_view(engine, m.address, m.size, flags, p & 0x10, p & 0x20))
                throw std::runtime_error("checkpoint_view_identity");
        }
        schedule.validate_cpu_slots(slots);
        schedule.validate_slots(workers, main_thread, scoped_errno_address,
                                progress.workers_started, progress.workers_exited);
        uint64_t submitted{};
        for (auto serial : progress.serials) submitted += serial;
        if (progress.suspend_points > progress.serials[0] ||
            submitted - progress.suspend_points != progress.retired_submissions ||
            suspended_serial > progress.serials[0] || bool(suspended_serial) != bool(progress.suspend_points))
            throw std::runtime_error("checkpoint_graphics_serial");
        completions.checkpoint(ar, progress.serials[0] - progress.suspend_points);
        indexed_queue.checkpoint(ar, progress.serials[0], suspended_serial);
        bool registers = std::string_view(progress.submission) == "registers_and_releases";
        ar(registers, prefix);
        if (registers) progress.submission = "registers_and_releases";
        video.validate_checkpoint(engine, mappings);
        if (mapper.amm_base && !vm.contains(mapper.amm_base, mapper.window))
            throw std::runtime_error("checkpoint_amm_window");
        services::ScopedPrt::checkpoint(ar, engine, mappings, direct, mapper.amm_base, mapper.window);
        services::ScopedFusionStorage::validate(engine, vm, direct, mappings, shaders);
    };
    auto check_session = [&] {
        if (cancelled || interrupted || (host && host->closed)) throw std::runtime_error("cancelled");
        if (std::chrono::steady_clock::now() >= session.current_deadline()) throw std::runtime_error("deadline");
    };
    auto transfer = [&](bool load, const char* destination = nullptr, struct stat* published = nullptr) {
        if (destination) {
            check_session();
            if (initializers.pending() || schedule.callback_active())
                throw std::runtime_error("checkpoint_pending_callback");
            if (completions.busy()) throw std::runtime_error("checkpoint_queue_busy");
        }
        // The archive has no representation for live explicit NGS2 workspaces.
        if (!load && thread_pad.active()) throw std::runtime_error("checkpoint_active_thread_pad");
        if (!load && ngs2.lookup(services::Ngs2::system_handle))
            throw std::runtime_error("checkpoint_active_ngs2");
        if (pending_compute) throw std::runtime_error("checkpoint_pending_compute");
        if (parked) throw std::runtime_error("checkpoint_pending_scoped_rewind");
        if (json_init.active()) throw std::runtime_error("checkpoint_pending_json_allocator");
        if (signals.active()) throw std::runtime_error("checkpoint_pending_guest_signal");
        if (notifications.active()) throw std::runtime_error("checkpoint_pending_np_callback");
        if (sorts.active()) throw std::runtime_error("checkpoint_pending_qsort");
        if (finalize.active()) throw std::runtime_error("checkpoint_pending_finalize");
        if (once.active()) throw std::runtime_error("checkpoint_pending_once");
        if (lifetime.active()) throw std::runtime_error("checkpoint_live_exception");
        // The archive cannot recreate dynamically selected images or the
        // next unused handle. Never restore a session with stale identities.
        if (plugins.used()) throw std::runtime_error("checkpoint_dynamic_modules");
        if (searches.active()) throw std::runtime_error("checkpoint_pending_bsearch");
        if (!load && !growing.empty()) throw std::runtime_error("checkpoint_pending_agc_growth");
        auto start = std::chrono::steady_clock::now();
        checkpoint::Archive archive(options.extended_mappings, check_session);
        if (load) archive.load(options.load, layout.identity, state);
        else archive.save(destination ? destination : options.save, layout.identity, state,
                          destination ? options.keep_bytes : UINT64_MAX, published);
        std::cerr << (load ? "checkpoint_load_ms=" : "checkpoint_save_ms=")
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - start).count()
                  << " calls=" << progress.calls << " events=" << progress.events
                  << " flips=" << video.retired_flips() << '\n';
    };
    // Native admission examines the fresh loader image, before restoring
    // the execution marker or allowing any guest instruction.
    launch_timing.prepare();
    const bool prepared = cpu::prepare_arm_session(engine, session.current_deadline());
    check_session();
    require_arm_owner(engine, prepared);
    if (options.load) {
        transfer(true);
        if ((options.calls && options.calls < progress.calls) ||
            (options.submissions && options.submissions < progress.retired_submissions))
            throw std::runtime_error("checkpoint_trigger_passed");
        if (options.interactive_resume(host != nullptr)) pad.bind(host->resume_pad_source());
    }
    if (menu.enabled()) menu.start(pad, video.retired_flips());
    if (options.load) callback_profile = CallbackProfile::open(progress.retired_submissions, true);
    auto* probe = callback_profile.get();
    if (probe) {
        session.measure_engine_time(engine_time);
#ifdef PS5_ARM_NATIVE_SERVICES
        // require_arm_owner above guarantees the native thread counters.
        probe->observe_handoffs(cpu::arm_native::thread_stats(engine).handoffs);
        session.engine_interval = [probe, &engine](unsigned slot, auto duration) {
            probe->dispatch(slot, duration, cpu::arm_native::thread_stats(engine).handoffs);
        };
#else
        session.engine_interval = [probe](unsigned slot, auto duration) { probe->dispatch(slot, duration); };
#endif
    }
    auto comparisons = ScopedCompareProgress::open();
    if (validation) {
        validation->restored = bool(options.load);
        schedule.observe(validation->lifecycle, validation->restored);
    }
    cpu::NativeScalarService* offer = nullptr;
#ifdef PS5_ARM_NATIVE_SERVICES
    std::optional<ScopedScalarCalls> scalars;
    if (options.automatic_direct && !options.enabled() && !validation && !comparisons &&
        !ServiceTimer::active() && !options.gpu_directory && cpu::arm_runtime_available()) {
        // Restrict CALL, PLT and return to one file-backed executable segment.
        for (const auto& s : image.module.segments) {
            if ((s.flags & 3) != 1 || !s.filesz) continue;
            scalars.emplace(engine, session, image.bias + s.vaddr, image.bias + s.vaddr + s.filesz,
                            session_token, interrupted);
            break;
        }
    }
#endif
    // The restored counter may be non-zero. Bound this continuation alone.
    auto events_left = options.step_events;
    bool save_pending = options.save != nullptr;
    std::optional<RollingCheckpoint> rotation;
    if (options.rolling_dir)
        rotation.emplace(options.rolling_dir, options.interval, options.keep, progress.calls);
    if (options.gpu_directory) {
        // A save continues with the same writer. A restore never imports a journal.
        const bool gap = options.load &&
                         (progress.retired_submissions || progress.suspend_points);
        progress.stream.emplace(options.gpu_directory,
                                options.native_checkpoint ? ScopedCapture::native_limit : SIZE_MAX, gap);
    }
    while (!interrupted && !cancelled) {
        if (options.next_submission) {
            if (!events_left) throw std::runtime_error("submission_step_event_limit");
            --events_left;
            if (pending_compute || parked) throw std::runtime_error("submission_step_pending_gpu");
        }
        if (validation) validation->boundary();
        if (pending_compute) resume_compute();
        if (parked) resume_graphics();
        if (menu.complete() || (options.skip_draw_flips && skipped == options.skip_draw_flips)) return;
        if (rotation) rotation->boundary(progress.calls, options.keep_bytes, [&](const char* path, struct stat& file) {
            transfer(false, path, &file);
        });
        if (save_pending && options.submissions &&
            progress.retired_submissions > options.submissions)
            throw std::runtime_error("checkpoint_trigger_passed");
        if (save_pending && ((options.calls && progress.calls == options.calls) ||
            (options.submissions && progress.retired_submissions == options.submissions) ||
            (options.initialized && initialized))) {
            transfer(false);
            if (options.stop_after_checkpoint) {
                engine.profile_frame(progress.retired_submissions);
                return;
            }
            save_pending = false;
            // Continue this iteration, before incrementing events or selecting
            // a thread. No provider, retirement or wakeup runs a second time.
        }
        if (options.enabled() || validation) ++progress.events;
        if (validation) validation->lifecycle.boundary(progress.events);
        auto* request = std::exchange(offer, nullptr);
        auto next = [&] { return session.waits.next(allowed, request); };
        const auto ticks_before = validation ? session.ticks() : 0;
        auto event = timing ? timing->next(next) : next();
#ifdef PS5_ARM_NATIVE_SERVICES
        if (request && (request->completed || request->pending_ret)) {
            // Every hidden trap has the same proven caller and no wakeups,
            // callbacks or registry changes. Never cross a diagnostic window.
            const auto count = unsigned(request->completed);
            record_caller(scalars->caller, count + bool(request->pending_ret));
            progress.calls += count;
            if (count && timing) timing->completed();
            if (request->pending_ret) {
                // XMM0 is already committed. Reproduce the ordinary final
                // stack read without retrying the provider or forcing a RET.
                std::array<uint8_t, 8> word;
                check(engine.memory().read(event.exit.state.rsp, word) == cpu::CopyResult::ok &&
                      std::bit_cast<uint64_t>(word) == request->pending_ret, "changed_scoped_return");
                complete_service();
                continue;
            }
        }
#endif
        const bool dispatched = validation && ScopedValidation::dispatched(session, ticks_before, event.thread);
        const auto preserved = validation ? ScopedValidation::sample_preserved(
            engine, event.thread, event.exit, dispatched) : std::nullopt;
        // Direct guest stores can release the tail between two service calls.
        if (pending_compute) resume_compute();
        if (parked) resume_graphics();
        if (menu.complete() || (options.skip_draw_flips && skipped == options.skip_draw_flips)) return;
        if (options.observing(progress.calls)) {
            ++progress.observed;
            progress.sequence.scalar(event.thread);
            progress.sequence.scalar(event.exit.trap_pc);
            progress.sequence.scalar(event.exit.state.rip);
        }
        const auto thread = event.thread;
        const auto& exit = event.exit;
        const auto& regs = exit.state;
        const auto pc = exit.trap_pc;
        if (validation) validation->select(thread, exit, progress.events, progress.calls, dispatched, preserved);
        progress.pc = regs.rip;
        progress.trap = pc;
        progress.caller = 0;
        progress.nid.clear();
        progress.fault = exit.fault_address.value_or(0);
        if (probe && exit.reason == cpu::Reason::cancelled) probe->cancel();
        if (exit.reason != cpu::Reason::service) throw std::runtime_error(exit.detail);
        auto& context = schedule.select(event);
        auto& bridge = context.bridge;
        if (pc == ScopedSignal::stop(signal_stub)) {
            progress.nid = services::raise_exception_nid;
            signals.finish(engine.memory(), thread, regs);
            session.waits.finish_interrupt(thread);
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedOnce::stop(once_stub)) {
            progress.nid = services::execute_once_nid;
            CallbackStep step(probe, thread, Family::once, true);
            once.resume(engine, thread, regs, context.worker.bottom, context.worker.top);
            step.finish(true);
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedPlugins::finished) {
            CallbackStep step(probe, thread, plugins.loading() ? Family::initialize : Family::finalize, true);
            auto result = plugins.resume(thread, regs);
            step.finish(result.has_value());
            if (!result) continue;
            progress.nid = result->loading ? services::load_start_nid : services::stop_unload_nid;
            if (validation) validation->callback_result(result->event, result->value);
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedInitializers::stop) {
            check(thread == main_thread && !bridge.active(), "invalid_dependency_return");
            CallbackStep step(probe, thread, Family::initialize, true);
            initializers.advance(engine, main_thread, regs);
            if (early_heap && cxx.pending_initializer()) cxx.complete_initializer(process.initialize);
            step.finish(!initializers.pending());
            continue;
        }
        auto advance_context = [&](Growth& pending, bool resumed) {
            auto& op = pending.op;
            const auto result = op.advance(engine, resumed);
            if (!result) {
                check(op.callback >= image.bias && std::ranges::any_of(image.module.segments, [&](const auto& s) {
                    const auto address = op.callback - image.bias;
                    return (s.flags & 3) == 1 && address >= s.vaddr && address - s.vaddr < s.filesz;
                }), "invalid_agc_growth_target");
                pending.link.enter(engine, thread, regs, pending.caller, context.worker.bottom,
                                   context.worker.top, growth_stub, op.callback, op.dcb, op.requested, op.user);
            }
            return result;
        };
        auto deliver_np = [&](bool resume, uint64_t caller, services::Batch3* netctl = nullptr) {
            CallbackStep step(probe, thread, Family::notification, resume);
            const bool more = notifications.advance(manager, engine, thread, regs, caller,
                context.worker.bottom, context.worker.top, np_stub, resume, [&](uint64_t target) {
                return plugins.executable(target) || std::ranges::any_of(plan.modules, [&](const auto& owner) {
                    return ScopedThreadExit::executable(owner, target);
                });
            }, netctl);
            step.finish(!more);
            return more;
        };
        if (pc == ScopedNotification::stop(np_stub)) {
            const bool netctl = notifications.network_poll(thread);
            progress.nid = netctl ? services::Batch3::check_callback_nid : services::scoped_np_manager_nids.front();
            ServiceTimer timer(progress.nid, netctl ? "libSceNetCtl.prx" : "libSceNpManager.prx",
                               progress.calls, progress.indexed_flips + progress.chain_flips);
            if (deliver_np(true, 0)) continue;
            engine.set_rax(thread, 0);
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == growth_stop) {
            const auto pending = growing.find(thread);
            check(pending != growing.end(), "unsolicited_agc_growth_return");
            progress.nid = pending->second.nid;
            ServiceTimer timer(progress.nid, "libSceAgc.prx", progress.calls, progress.indexed_flips + progress.chain_flips);
            CallbackStep step(probe, thread, Family::growth, true);
            pending->second.link.finish(engine.memory(), regs);
            const auto result = advance_context(pending->second, true);
            step.finish(result != 0);
            if (!result) continue;
            std::array<uint8_t, 8> link{};
            check(engine.memory().read(regs.rsp, link) == cpu::CopyResult::ok &&
                  std::bit_cast<uint64_t>(link) == pending->second.caller, "changed_scoped_return");
            if (pending->second.fallback) ++progress.fallback_calls;
            if (pending->second.nid == scratch_release_nid) ++progress.release_packets;
            growing.erase(pending);
            engine.set_rax(thread, result);
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedJsonInit::stop(json_stub)) {
            progress.nid = json_init.nid();
            ServiceTimer timer(progress.nid, "libSceJson2.prx", progress.calls, progress.indexed_flips + progress.chain_flips);
            CallbackStep step(probe, thread, Family::json, true);
            if (!step.completed(json_init.resume(engine, thread, regs, context.worker.bottom,
                                                 context.worker.top, json))) continue;
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedQsort::stop(sort_stub)) {
            progress.nid = services::qsort_nid;
            ServiceTimer timer(progress.nid, "libc.prx", progress.calls, progress.indexed_flips + progress.chain_flips);
            CallbackStep step(probe, thread, Family::qsort, true);
            if (!step.completed(sorts.resume(engine, thread, regs, context.worker.bottom, context.worker.top))) continue;
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedFinalize::stop(finalize_stub)) {
            progress.nid = services::cxa_finalize_nid;
            CallbackStep step(probe, thread, Family::finalize, true);
            if (!step.completed(finalize.resume(cxx, engine, thread, regs, context.worker.bottom, context.worker.top))) continue;
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        if (pc == ScopedBsearch::stop(search_stub)) {
            progress.nid = services::bsearch_nid;
            CallbackStep step(probe, thread, Family::bsearch, true);
            if (!step.completed(searches.resume(engine, thread, regs, context.worker.bottom, context.worker.top))) continue;
            session.waits.wake();
            if (thread != main_thread) ++progress.worker_calls;
            complete_service();
            continue;
        }
        // Keep TLS and the join claim live until all guest destructors return.
        auto finish_thread = [&](uint64_t value, bool via_ret) {
            check(!plugins.pending(thread), "unfinished_plugin_callback");
            check(!lifetime.handling(regs.fs), "unfinished_guest_catch");
            check(!signals.active(thread), "unfinished_guest_signal");
            check(!once.active(thread), "unfinished_once_callback");
            check(!notifications.active(thread), "unfinished_np_callback");
            check(!json_init.active(thread), "unfinished_json_allocator");
            check(!sorts.active(thread), "unfinished_qsort");
            check(!finalize.active(thread), "unfinished_finalize");
            check(!searches.active(thread), "unfinished_bsearch");
            check(!growing.contains(thread), "unfinished_agc_growth");
            check(!bridge.active(), "worker_callback_active");
            CallbackStep step(probe, thread, Family::thread_exit);
            const bool more = context.exits.begin(engine, thread, regs, context.worker.bottom, context.worker.top,
                                                  value, via_ret);
            step.finish(!more);
            if (more) return;
            check(thread != main_thread, via_ret ? "scoped_main_exit" : "scoped_exit");
            schedule.finish(thread, value);
            if (validation) validation->retired();
            ++progress.workers_exited;
        };
        if (pc == ScopedThreadExit::stop) {
            check(!lifetime.handling(regs.fs), "unfinished_guest_catch");
            check(!signals.active(thread), "unfinished_guest_signal");
            check(!once.active(thread), "unfinished_once_callback");
            check(!notifications.active(thread) && !json_init.active(thread) && !sorts.active(thread) && !searches.active(thread) && !finalize.active(thread) && !growing.contains(thread) && !bridge.active(),
                  "unfinished_thread_exit_callback");
            CallbackStep step(probe, thread, Family::thread_exit, true);
            auto value = context.exits.resume(engine, thread, regs);
            step.finish(value.has_value());
            if (value) {
                check(thread != main_thread, "scoped_exit");
                schedule.finish(thread, *value);
                if (validation) validation->retired();
                ++progress.workers_exited;
            }
            continue;
        }
        if (pc == ScopedWorkers::return_trap) {
            check(thread != main_thread && regs.rsp == context.worker.top, "invalid_worker_return");
            if (probe) probe->worker_exit(thread, true);
            finish_thread(regs.rax, false);
            continue;
        }
        if (pc == callbacks || pc == callbacks + 1) {
            check(thread == main_thread && context.exits.size(), "scoped_exit");
            // A normal main RET first lands at callbacks. The adjacent INT3 is
            // also the exit hook passed in RSI, and both paths converge there.
            if (pc == callbacks + 1) finish_thread(regs.rax, false);
            continue;
        }
        check(pc != json_pure_virtual, "json_allocator_pure_virtual");
        check(!objects.traps().contains(pc), "unsupported_virtual_call");
        if (bridge.return_slot(pc)) {
            const bool initializer = init_trap && pc == init_trap + 14;
            CallbackStep step(probe, thread, initializer ? Family::initialize : Family::allocator, true);
            bridge.finish(pc, regs, engine.memory());
            if (initializer) {
                cxx.complete_initializer(process.initialize);
                initialized = true;
            }
            step.finish(true);
            continue;
        }
        std::array<uint8_t, 8> bytes{};
        check(regs.rsp >= context.worker.bottom && regs.rsp <= context.worker.top - 8 &&
              engine.memory().read(regs.rsp, bytes) == cpu::CopyResult::ok, "invalid_scoped_stack");
        progress.caller = std::bit_cast<uint64_t>(bytes);
        auto* plugin = plugins.caller(thread, regs, progress.caller);
        auto& registry = plugin ? *plugin->registry : base_registry;
        const auto* found = allowed.scoped(pc, startup.targets, plugin ? &plugin->targets : nullptr);
        check(found, "invalid_scoped_call");
        const auto& target = *found;
        progress.nid = target.symbol.substr(0, 11);
        const auto module = target.required.module ? std::string_view(*target.required.module) : std::string_view{};
        if (validation) validation->lifecycle.service(thread, progress.calls);
        if (validation) validation->begin(progress.events, regs, progress.nid, module);
        ServiceTimer timer(progress.nid, module, progress.calls, progress.indexed_flips + progress.chain_flips);
        if (validation) validation->caller(progress.caller);
        session.waits.validate(progress.caller);
        record_caller(progress.caller, 1);
        const bool worker_tail = thread != main_thread && !bridge.active() &&
            regs.rsp == context.worker.top - 8 && progress.caller == ScopedWorkers::return_trap;
        const bool growth_tail = !growing.empty() && growing.contains(thread) &&
            growing.at(thread).link.accepts(regs, progress.caller);
        const auto caller = std::ranges::find_if(plan.modules, [&](const auto& owner) {
            return ScopedThreadExit::executable(owner, progress.caller);
        });
        check(once.accepts(thread, regs, progress.caller) || finalize.accepts(thread, regs, progress.caller) ||
              notifications.accepts(thread, regs, progress.caller) || json_init.accepts(thread, regs, progress.caller) ||
              sorts.accepts(thread, regs, progress.caller) || searches.accepts(thread, regs, progress.caller) ||
              context.exits.accepts(regs, progress.caller) ||
              signals.accepts(thread, regs, progress.caller) || growth_tail || worker_tail || bridge.accepts_tail(regs, progress.caller) ||
              (bridge.accepts_nested_call(regs) && (plugin || caller != plan.modules.end())), "invalid_scoped_return");
        const auto& b = [&]() -> const loader::Binding& {
            if (!aliases.empty() && caller != plan.modules.end() && caller->name != target.module)
                if (const auto it = aliases.find(pc); it != aliases.end())
                    for (const auto* alias : it->second)
                        if (alias->module == caller->name) return *alias;
            return target;
        }();
        check(!b.deferred, "unresolved_call");
        // prepare_scoped_entry qualified the immutable catalog and binding.
        // Recheck mutable guest state before each provider has side effects.
        auto live_slot = [&](const loader::Binding& slot) {
            return slot.value == pc && slot.selected && slot.selected->address == pc &&
                   slot.module == b.module && slot.symbol == b.symbol && slot.required.module == b.required.module &&
                   engine.memory().read(slot.target, bytes) == cpu::CopyResult::ok &&
                   std::bit_cast<uint64_t>(bytes) == pc;
        };
        // A PLT reference and an eager function pointer may share one trap.
        check(live_slot(b) || std::ranges::any_of(plugin ? plugin->plan.bindings : plan.bindings, live_slot),
              "invalid_scoped_call");
        const auto& nid = progress.nid;
        const bool environment = startup.init_env && pc == startup.init_env->trap_pc;
        if (environment) {
            // The CRT binding comes from the image. Validate the live frame
            // and initializer lifecycle independently of the call count.
            check(!initialized && !initializers.pending() && !cxx.pending_initializer() && live_slot(b) &&
                  (plan.modules.size() == 1 || (thread == main_thread && &b == &target &&
                   progress.caller == startup.init_env->return_pc)), "invalid_scoped_init_env");
            if (pc == init_trap) begin_heap();
            else {
                CallbackStep step(probe, thread, Family::initialize);
                check(services::init_env(engine.memory(), regs, b.target, progress.caller),
                      "invalid_scoped_init_env");
                step.finish(true);
            }
        }
        if (bridge.installed(pc)) {
            CallbackStep step(probe, thread, pc == init_trap ? Family::initialize : Family::allocator);
            if (nid == services::memalign_nid)
                check(std::has_single_bit(regs.rdi), "invalid_guest_memalign");
            if (bridge.checks_arguments(pc)) {
                const auto error = services::ScopedLibcCore::callback_error(nid, engine.memory(), regs, context.error_slot);
                engine.set_rax(thread, error.value_or(UINT64_MAX));
                if (error) {
                    step.finish(true);
                    if (validation) validation->returned(*error);
                    complete_service();
                    continue;
                }
            }
            bridge.enter(pc, regs, progress.caller);
            step.finish(false);
            complete_service();
            continue;
        }
        uint64_t value;
        ScopedTrigInput trig = ScopedTrigInput::other;
        try {
            const bool compute = pc == submit_acb_trap && nid == submit_acb_nid;
            const bool agr = nid == submit_agr_nid && b.required.module == "libSceAgcDriver.prx";
            if (agr) checked_fallback_offer(pc, b);
            if (b.required.module == "libSceAgcDriver.prx" && (nid == submit_dcb_nid || compute || agr)) {
                ScopedFrameTiming::Graphics graphics_time(host ? &frames : nullptr);
                if (parked) throw std::runtime_error("scoped_rewind_pending");
                progress.submission = "rejected";
                progress.guest_queue = compute ? uint32_t(regs.rdi) : 0;
                progress.first_opcode = 0;
                progress.command_words = 0;
                const auto sequence = progress.guest_queue < compute_end
                    ? progress.serials[progress.guest_queue] + 1 : 0;
                auto capture = observe_submission(progress.stream, "snapshot", nullptr, [&] {
                    return scoped_submit_packet(engine, mappings, agc, nid, b, pc, progress.caller,
                                                regs, sequence);
                });
                auto& serial = progress.serials.at(progress.guest_queue);
                const auto descriptor = compute ? regs.rsi : regs.rdi;
                auto owned = [&](uint64_t at, uint64_t bytes, bool code) {
                    return owns_shader_range(engine, mappings, heap, plan, at, bytes, code);
                };
                progress.first_opcode = (capture.commands.words.front() >> 8) & 0xff;
                progress.command_words = capture.commands.words.size();
                if (options.until_submission) {
                    progress.submission = compute ? "compute" : "graphics";
                    // Snapshot the verified root before resource collection,
                    // chain replacement, queue publication or GPU retirement.
                    if (options.command_root) {
                        gpu::save_capture(options.command_root, gpu::encode_submission(capture));
                        progress.saved = true;
                    }
                    // Report startup CPU coverage at the paused boundary.
                    // Sequence zero precedes all retired or presented frames.
                    if (validation) engine.profile_frame(0);
                    return;
                }
                if (options.next_submission || progress.capture_path) {
                    std::vector<ScopedDispatchState> states;
                    capture_scoped_state(engine, mappings, shaders, descriptor, capture, owned, &states);
                    std::cerr << "scoped_capture_resources=" << capture.resources.size() << '\n';
                    if (options.next_submission) {
                        // No command staging, guest writes, queue acceptance or retirement.
                        // An empty resource list is evidence of a gap, never a usable shader.
                        gpu::save_capture(options.next_submission, gpu::encode_submission(capture));
                        progress.submission = compute ? "compute" : "graphics";
                        progress.saved = true;
                        std::cerr << "submission_step_events=" << options.step_events - events_left << '\n';
                        return;
                    }
                    if (!compute && !capture.resources.empty()) {
                        try {
                            const auto units = plan_scoped_graphics(capture.commands.words, capture.commands.address);
                            std::cerr << "scoped_graphics_units=" << units.size()
                                      << " dispatches=" << std::ranges::count(units, ScopedGraphicsUnit::dispatch, &ScopedGraphicsUnit::kind)
                                      << " conditional=" << std::ranges::count(units, ScopedGraphicsUnit::conditional, &ScopedGraphicsUnit::kind)
                                      << '\n';
                            ScopedWriteSet journal(engine, mappings, capture, regs.rdi);
                            (void)stage_scoped_graphics(capture, units, states, journal, [] { return uint64_t{}; });
                            std::cerr << "scoped_unpublished_writes=" << journal.size() << '\n';
                        } catch (const gpu::Error& e) {
                            std::cerr << "scoped_graphics_plan=" << e.reason << '\n';
                        } catch (const std::runtime_error& e) {
                            std::cerr << "scoped_graphics_plan=" << e.what() << '\n';
                        }
                    }
                    gpu::save_capture(progress.capture_path, gpu::encode_submission(capture));
                    progress.saved = true;
                    throw std::runtime_error("scoped_submission_pending_execution");
                }
                const auto& words = capture.commands.words;
                using Work = ScopedQueueWork;
                if (pending_compute && capture.queue_id==pending_compute->queue())
                    throw std::runtime_error("pending_scoped_compute_queue");
                bool deferred_compute=false;
                const auto work = observe_submission(progress.stream, "classify", &capture, [&] {
                    return scoped_queue_work(capture, video.fresh_graphics());
                });
                // A chain may replace the root command span during execution.
                // Stage the root digest now, commit it only on acceptance.
                std::optional<checkpoint::Hash> observed;
                if (options.observing(progress.calls)) {
                    observed.emplace(progress.commands);
                    observed->scalar(progress.guest_queue);
                    observed->scalar(progress.command_words);
                    observed->add(words.data(), words.size() * sizeof(uint32_t));
                }
                if (progress.stream)
                    progress.stream->stage(engine, descriptor, mappings, shaders, capture,
                                           video.registration(1), video.fresh_graphics());
                ScopedSyncResult result;
                progress.submission = "graphics";
                auto complete_offscreen = [&](auto&& work_item) {
                    auto ticket = completions.reserve();
                    completions.publish(ticket, work_item);
                    if (progress.stream) progress.stream->committed();
                };
                if (options.skip_draw_flips && (work == Work::chain || work == Work::indexed ||
                                                work == Work::initial))
                    throw std::runtime_error("unsupported_skip_draw_submission");
                auto dispatch = [&] {
                switch (work) {
                case Work::releases:
                    complete_offscreen([&] {
                        result.releases = execute_scoped_releases(engine, mappings, capture, clock_ticks, descriptor);
                        progress.submission = "release_only";
                    });
                    break;
                case Work::registers:
                    complete_offscreen([&] {
                        result.releases = queue_registers.execute(engine, mappings, capture, clock_ticks, descriptor);
                        progress.submission = "registers_and_releases";
                    });
                    break;
                case Work::compute_dispatch: {
                    ScopedComputeSubmission job(engine,mappings,shaders,capture,descriptor,owned,clock_ticks);
                    if (job.ready(engine,mappings)) {
                        complete_offscreen([&] { result=job.execute(engine,mappings,shaders,owned,clock_ticks); });
                        progress.submission="compute";
                    } else {
                        result.releases=defer_scoped_compute(std::move(job),engine,mappings,
                                                            pending_compute,progress.stream,complete_offscreen);
                        deferred_compute=true;
                    }
                    break;
                }
                case Work::sync:
                    complete_offscreen([&] {
                        result = execute_scoped_sync(engine, mappings, capture, clock_ticks, descriptor,
                                                     video.blank_handle(), prepare_flip);
                        progress.submission = "synchronization";
                    });
                    break;
                case Work::register_sync:
                    complete_offscreen([&] {
                        result = execute_scoped_register_sync(engine, mappings, capture, queue_registers,
                                                              descriptor, clock_ticks);
                        progress.submission = "synchronization";
                    });
                    break;
                case Work::chain:
                    if (menu.enabled()) ++menu.chain_dispatches;
                    result = execute_segment(resolve_scoped_chain(engine, mappings, capture, descriptor),
                                             capture, descriptor, {});
                    break;
                case Work::copy:
                    complete_offscreen([&] {
                        result = execute_scoped_copy(engine, mappings, shaders, queue_registers,
                                                     capture, descriptor, clock_ticks, owned, vm);
                    });
                    break;
                case Work::automatic: {
                    if (menu.enabled()) ++menu.automatic_dispatches;
                    const auto completed = execute_scoped_automatic(engine, mappings, shaders, video,
                        capture, descriptor, owned, flip_ticks, completions, suspended_serial, options.render,
                        nullptr, options.skip_draw_flips != 0, session_token);
                    if (progress.stream) progress.stream->committed();
                    result = completed.sync;
                    if (options.skip_draw_flips) {
                        batch_flip(completed.argument, video.last_flip_ticks());
                        session.begin_scoped_flip_interval();
                        ++skipped;
                        timing->skipped_flip();
                        // The ordinary completion path already reports the last flip.
                        if (validation && skipped < options.skip_draw_flips)
                            engine.profile_frame(skipped);
                        break;
                    }
                    if (menu.enabled()) ++menu.automatic_flips;
                    surface_flip(completed, video.last_flip_ticks());
                    break;
                }
                case Work::indexed: {
                    const auto completed = execute_scoped_indexed(engine, mappings, shaders, video, queue_registers,
                        capture, descriptor, clock_ticks, owned, flip_ticks,
                        nullptr, vm, completions,
                        menu.enabled() ? &progress.indexed_audit : nullptr, indexed_queue);
                    if (progress.stream) progress.stream->committed();
                    result = completed.sync;
                    if (completed.handle) {
                        ++progress.indexed_flips;
                        if (timing) timing->indexed_flip();
                        surface_flip(completed, video.last_flip_ticks());
                    }
                    break;
                }
                case Work::initial: {
                    const auto units = plan_scoped_graphics(words, capture.commands.address);
                    std::vector<ScopedDispatchState> states;
                    capture_scoped_state(engine, mappings, shaders, descriptor, capture, owned, &states);
                    ScopedWriteSet journal(engine, mappings, capture, descriptor);
                    auto next_raster = indexed_queue.pending_initial(capture, journal);
                    const auto pending_flip = stage_scoped_graphics(capture, units, states, journal, clock_ticks);
                    video.validate_first_flip(engine, mappings, pending_flip.handle, pending_flip.index);
                    const auto ticks = flip_ticks();
                    video.complete_graphics(completions, pending_flip, ticks, [&] {
                        journal.commit();
                        indexed_queue.publish(std::move(next_raster));
                    });
                    if (progress.stream) progress.stream->committed();
                    surface_flip(pending_flip, ticks);
                    result = pending_flip.sync;
                    break;
                }
                }
                };
                observe_submission(progress.stream, "execute", nullptr, dispatch);
                // A chain can replace the parent capture. Automatic replay
                // reduces its own stream and does not prove terminal CX.
                if (!compute && work != Work::indexed && work != Work::initial)
                    indexed_queue.retired_other(capture,work != Work::chain && work != Work::automatic);
                if (result.blank_flip) {
                    const auto ticks = counter.read();
                    video.retire_blank(ticks);
                    batch_flip(0, ticks);
                }
                progress.retired_releases += result.releases;
                progress.retired_dma += result.dma;
                progress.retired_waits += result.waits;
                progress.retired_acquires += result.acquires;
                if (result.interrupt) {
                    queues.trigger_graphics(progress.guest_queue, 0);
                    session.waits.notify_queues(queues);
                }
                if (progress.stream) progress.stream->publish();
                if (observed) {
                    ++progress.buffers;
                    progress.commands = *observed;
                }
                ++serial;
                if (compute || agr) ++progress.fallback_calls;
                if (deferred_compute) progress.submission="waiting_for_compute";
                else if (parked) progress.submission = "waiting_for_rewind";
                else {
                    ++progress.retired_submissions;
                    if (progress.stream) progress.stream->retire();
                }
                value = 0;
            } else if (b.required.module == "libSceAgcDriver.prx" && std::ranges::count(multi_submit_nids, nid)) {
                check(scoped_driver_binding(b, pc, nid) && checked_fallback_offer(pc, b).nid == nid,
                      "invalid_auxiliary_submit_site");
                check(agc.initialized(), "invalid_agc_setup");
                check(!parked, "scoped_rewind_pending");
                auto batch = prepare_auxiliary(nid, engine, mappings, regs);
                value = 0;
                if (batch.count) {
                    if (pending_compute && pending_compute->queue() == batch.queue + 1)
                        throw std::runtime_error("pending_scoped_compute_queue");
                    progress.guest_queue = batch.queue;
                    progress.command_words = batch.words;
                    progress.first_opcode = 0;
                    progress.submission = "auxiliary";
                    if (options.until_submission) {
                        if (options.command_root) throw std::runtime_error("unsupported_multi_submit_capture");
                        if (validation) engine.profile_frame(0);
                        return;
                    }
                    // Single-descriptor captures cannot describe the pointer and size arrays.
                    if (options.next_submission || progress.capture_path || progress.stream)
                        throw std::runtime_error("unsupported_multi_submit_capture");
                    auto ticket = completions.reserve();
                    completions.publish(ticket, [&] {
                        value = batch.publish(engine, counter, [&](uint32_t queue) {
                            queues.trigger_graphics(queue, 0);
                            session.waits.notify_queues(queues);
                        });
                    });
                    ++progress.serials.at(batch.queue);
                    ++progress.retired_submissions;
                    progress.retired_releases += batch.releases;
                }
                ++progress.fallback_calls;
            } else if (b.required.module == "libSceAgcDriver.prx" && pc >= user_trap && pc <= user_trap + 216) {
                const auto status = scoped_driver_registration(b, pc, engine.memory(), regs);
                check(status.has_value(), "unsupported_scoped_service");
                value = *status;
            } else if (pc >= batch_first && pc < batch_end) {
                const auto& module = *b.required.module;
                if (module == "libSceNpUtility.prx") check(np.count(0x19), "extended_module_not_loaded");
                if (module == "libSceNpEntitlementAccess.prx") check(modules.loaded(0x113), "extended_module_not_loaded");
                if (module == "libSceNpAuth.prx") check(np.count(0x9d), "extended_module_not_loaded");
                if (module == "libSceNpTrophy2.prx") check(modules.loaded(0x110), "trophy_module_not_loaded");
                if (module == "libSceSigninDialog.prx") check(modules.loaded(0xe4), "dialog_module_not_loaded");
                if (module == "libSceJson2.prx") check(np.json_loaded(), "json_module_not_loaded");
                if (module == services::uds_module) check(uds.loaded(), "uds_not_loaded");
                const auto dispatched = batches.dispatch<std::optional<uint64_t>>(pc, module, nid, regs,
                    [&](auto& h, cpu::Registers& r) -> std::optional<uint64_t> {
                        auto& memory = engine.memory();
                        using Provider = std::remove_cvref_t<decltype(h)>;
                        if constexpr (std::is_same_v<Provider, services::Batch1>) {
                            if (validation) {
                                if (!progress.semaphores) progress.semaphores = std::make_unique<services::SemaphoreEvidence>();
                                h.evidence = progress.semaphores.get();
                                h.evidence->thread = thread;
                                h.evidence->event = progress.events;
                                h.evidence->services = progress.calls;
                            }
                            if (nid == services::Batch1::wait_sema_nid)
                                return h.wait_sema(memory, r, kernel);
                            if (nid == services::Batch1::mtypeprotect_nid)
                                return h.mtypeprotect(engine, mappings, direct, r);
                            auto result = h.session(nid, memory, r, startup.entry.rdi, counter, flags, attrs, kernel,
                                                    schedule, posix, files, app.path(), apr, context.error_slot);
                            if (nid == "4czppHBiriw" || nid == "R1Jvn8bSCW8")
                                session.waits.notify_sleepers([&](uint64_t fs) { return h.ready(fs); });
                            return result;
                        } else if constexpr (std::is_same_v<Provider, services::Batch2>) {
                            if (nid == services::Batch2::thread_exit_nid) return context.exits.add(image, r);
                            return h.dispatch_live(nid, engine, thread, r, &files, context.error_slot);
                        } else if constexpr (std::is_same_v<Provider, services::Batch3>) {
                            if (nid == services::Batch3::check_callback_nid && deliver_np(false, progress.caller, &h))
                                return std::nullopt;
                            if (nid == services::json_legacy_nid) {
                                CallbackStep step(probe, thread, Family::json);
                                const auto status = json_init.begin(engine, thread, r, progress.caller, context.worker.bottom,
                                    context.worker.top, json_stub, image, json, nid, process.compiled_sdk);
                                step.finish(status.has_value());
                                return status;
                            }
                            return h.dispatch(nid, memory, r, context.error_slot, &media, &json);
                        } else if constexpr (std::is_same_v<Provider, services::Batch4>) {
                            if (Provider::index(nid) == Provider::Fuse) {
                                check(agc.initialized(), "invalid_agc_setup");
                                services::ScopedFusionStorage storage{engine, vm, direct, mappings, shaders};
                                const auto status = services::fuse_shader(memory, r, shaders,
                                    [&](uint64_t at, uint64_t size, bool code) {
                                        return owns_shader_range(engine, mappings, heap, plan, at, size, code);
                                    },
                                    [&](size_t size) { return storage.allocate(size); },
                                    [&](uint64_t at, size_t size) { storage.release(at, size); });
                                progress.mapped_bytes = mappings.mapped_bytes();
                                return status;
                            }
                            const auto result = h.dispatch(nid, memory, r, video, engine, mappings, counter, audio, queues, direct, vm);
                            progress.mapped_bytes = mappings.mapped_bytes();
                            return result;
                        }
                        else if constexpr (std::is_same_v<Provider, services::Batch5>)
                            return h.dispatch(nid, memory, r, playgo, app, pad, offline.extra_save);
                        else
                            return h.session6(nid, memory, r, manager, offline);
                    });
                if (!dispatched) {
                    if (nid == services::Batch3::check_callback_nid ||
                        (nid == services::json_legacy_nid && json_init.active(thread))) continue;
                    session.waits.sleep_until_ready(event, progress.caller,
                        std::get<services::Batch1>(batches.handlers).deadline(regs.fs));
                    continue;
                }
                value = *dispatched;
                if (b.required.module == "libSceVideoOut.prx") session.waits.notify_queues(queues);
            } else if (pc >= extended_first && pc < extended_end) {
                const auto& ext = extended_import(pc, b.required.module.value_or(""), nid);
                if (ext.gate) check(np.supports(ext.gate) ? np.loaded(ext.gate) : modules.loaded(ext.gate),
                                    "extended_module_not_loaded");
                auto& memory = engine.memory();
                switch (ext.service) {
                case ExtendedService::web:
                    value = web.dispatch(nid, memory, regs, context.error_slot);
                    break;
                case ExtendedService::optional:
                    value = optional.dispatch(nid, memory, regs);
                    break;
                case ExtendedService::plugin_trophy:
                    value = trophy.dispatch(nid, memory, regs);
                    break;
                case ExtendedService::plugin_uds:
                    value = uds.dispatch(nid, memory, regs, services::ScopedUdsProperties::real_arg(nid, engine, thread));
                    break;
                case ExtendedService::network:
                    if (nid == services::network_ctl_nids[1])
                        std::get<services::Batch3>(batches.handlers).reset_callbacks();
                    if (nid == services::network_posix_nids[3] && files.owns_fd(uint32_t(regs.rdi)))
                        value = files.dispatch(services::fallback_file_nids[4], memory, regs);
                    else value = network.dispatch(nid, memory, regs, context.error_slot, web);
                    break;
                case ExtendedService::save:
                    value = offline.extra_save.call(nid, memory, regs);
                    break;
                case ExtendedService::save_dialog:
                    value = dialogs.save(nid, true, memory, regs); // module gate checked above
                    break;
                case ExtendedService::message:
                    value = dialogs.dispatch(nid, memory, regs.rdi, regs.rsi);
                    break;
                case ExtendedService::media:
                    value = media.dispatch(nid, memory, regs, intent.is_initialized(),
                                           ajm.valid_context(uint32_t(regs.rdi)), &web);
                    break;
                case ExtendedService::json:
                    check(np.json_loaded(), "json_module_not_loaded");
                    value = json_values.dispatch(nid, memory, regs, heap);
                    break;
                case ExtendedService::fiber:
                    value = services::scoped_fiber(nid, memory, regs);
                    break;
                case ExtendedService::kernel:
                    if (system_extra.module_call(nid)) {
                        CallbackStep step(nid == services::dlsym_nid ? nullptr : probe, thread,
                                          nid == services::load_start_nid ? Family::initialize : Family::finalize);
                        const auto result = plugins.request(nid, thread, regs, progress.caller,
                            context.worker.bottom, context.worker.top, progress.events, !initializers.pending());
                        step.finish(result.has_value());
                        if (!result) continue;
                        value = *result;
                        break;
                    }
                    value = system_extra.dispatch(nid, memory, regs,
                        [&](uint32_t fd, uint64_t address, uint64_t size, uint64_t offset) {
                            return files.dispatch(services::fallback_file_nids[2], memory,
                                {.rdi=fd, .rsi=address, .rdx=size, .rcx=offset});
                        }, [&](const auto& args) { return direct.allocate_range(memory,args); }, map_direct);
                    break;
                case ExtendedService::libc: {
                    const auto& ids = services::libc_runtime_nids;
                    value = regs.rax;
                    const bool search = nid == services::bsearch_nid;
                    CallbackStep step(search ? probe : nullptr, thread, Family::bsearch);
                    if (search && regs.rdx) {
                        const bool isolated = thread == main_thread && !progress.workers_started;
                        if (step.completed(searches.begin(engine, thread, regs, progress.caller,
                                context.worker.bottom, context.worker.top, search_stub, plan.modules,
                                specialize_search && isolated))) {
                            session.waits.wake();
                            complete_service();
                        }
                        continue;
                    }
                    if (nid == ids[18] && lifetime.handling(regs.fs)) {
                        check(!unwind.cleaning(thread), "invalid_guest_begin_catch");
                        value = lifetime.begin(regs);
                    } else if (nid == ids[13]) value = lifetime.uncaught(regs.fs);
                    else if (nid == ids[0]) {
                        const auto [x,y] = engine.scalar_args(thread);
                        engine.set_scalar_result(thread, crt.scaled_sinh(x,y));
                    } else if (nid == ids[20] || nid == ids[30])
                        engine.set_double_result(thread, crt.number(memory,regs,nid == ids[30]));
                    else if (nid == ids[28]) crt.trig(memory,regs,engine.double_arg(thread));
                    else if (registry.contains(pc)) value = registry.invoke(pc, memory, regs);
                    else value = crt.dispatch(nid,memory,regs,stdout_address,files.owns_stream(regs.rdi));
                    step.finish(true);
                    break;
                }
                }
            } else if (pc == user_trap + 226 && b.required.module == "libSceAgc.prx" &&
                       nid == agc_suspend_point_nid) {
                if (parked) throw std::runtime_error("scoped_rewind_pending");
                value = scoped_suspend_point(agc, progress.serials, progress.suspend_points, progress.stream);
                suspended_serial = progress.serials[0];
                indexed_queue.suspend(suspended_serial);
            } else if (const auto idx = scoped_additional_index(b, pc)) {
                const auto& entry = services::progression_imports[*idx];
                if (entry.group == services::ProviderGroup::agc) {
                    check(agc.initialized(), "invalid_agc_setup");
                    for (const auto& [id, pending] : growing)
                        check(id == thread || pending.op.dcb != regs.rdi, "concurrent_agc_growth");
                }
                if (entry.group == services::ProviderGroup::save && nid == services::extra_dialog_nids.front())
                    value = dialogs.save(nid, modules.loaded(services::ScopedDialogs::save_module_id), engine.memory(), regs);
                else
                    value = additional.call(entry, engine, thread, regs, !video.validate_wait_vblank(regs.rsi),
                                            intent, offline.extra_save, false, dialogs.save_initialized(), stdout_address);
            } else if (b.required.module == "libc.prx" && nid == services::sinf_nid &&
                primary_scalar(engine, thread, pc, nid, regs, context.error_slot, &trig))
                value = regs.rax;
            else if (registry.contains(pc))
                value = registry.invoke(pc, engine.memory(), regs);
            else if (b.required.module == "libSceGameUpdate.prx")
                value = updates.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceNpManager.prx") {
                if (nid == services::scoped_np_manager_nids.front() && deliver_np(false, progress.caller)) continue;
                value = manager.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libSceSysmodule.prx" && nid == ScopedUpdateModule::query_nid) {
                const bool loaded = regs.rdi == ScopedUpdateModule::id ? updates.count != 0 :
                                    regs.rdi == services::share_module_id ? offline.share_loaded() :
                                    regs.rdi == services::ScopedPlayGo::module_id ? playgo.load_count() != 0 :
                                    regs.rdi == services::ScopedAppContent::module_id ? app.load_count() != 0 :
                                    regs.rdi == services::ScopedDialogs::module_id ? dialogs.load_count() != 0 :
                                    np.supports(regs.rdi) ? np.loaded(regs.rdi) :
                                    regs.rdi == services::uds_module_id ? uds.loaded() : modules.loaded(regs.rdi);
                value = loaded ? 0 : 0x805a1001;
            } else if (b.required.module == "libSceSysmodule.prx" && nid == ScopedUpdateModule::unload_nid) {
                if (regs.rdi == ScopedUpdateModule::id) value = updates.unload(regs.rdi);
                else if (regs.rdi == services::uds_module_id) value = uds.unload();
                else if (regs.rdi == services::ScopedPlayGo::module_id) value = playgo.unload();
                else if (regs.rdi == services::ScopedAppContent::module_id) value = app.unload();
                else if (regs.rdi == services::ScopedDialogs::module_id) value = dialogs.unload();
                else if (regs.rdi == services::share_module_id) {
                    value = offline.unload_share();
                    if (!value && !offline.share_loaded())
                        std::get<services::Batch6>(batches.handlers).reset_share();
                }
                else if (np.supports(regs.rdi)) {
                    const bool had_json = np.json_loaded();
                    value = np.unload(regs.rdi, !json_values.empty() || json_init.live() || json_init.active());
                    if (!value && had_json && !np.json_loaded()) json = {};
                    if (!value && regs.rdi == 0x9d && !np.loaded(regs.rdi)) media.reset(0x9d);
                }
                else {
                    value = modules.unload(regs.rdi);
                    if (!value && !modules.loaded(regs.rdi)) {
                        if (regs.rdi == 0x0b) ngs2 = {};
                        optional.reset(regs.rdi);
                        media.reset(uint32_t(regs.rdi));
                        if (regs.rdi == services::ScopedDialogs::save_module_id) dialogs.reset_save();
                        peripherals.reset(regs.rdi);
                        if (regs.rdi == 0xa5) av.reset();
                        if (regs.rdi == 0xe4) std::get<services::Batch5>(batches.handlers).reset_signin();
                        guest_dialogs.reset(uint32_t(regs.rdi));
                        if (regs.rdi == 0x110) trophy = {};
                        if (regs.rdi == 0x113) std::get<services::Batch6>(batches.handlers).reset_entitlement();
                    }
                }
            } else if (b.required.module == "libSceNpTrophy2.prx") {
                check(modules.loaded(0x110), "trophy_module_not_loaded");
                value = trophy.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libSceVoiceQoS.prx") {
                check(modules.loaded(0x1b), "voice_module_not_loaded");
                value = optional.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libSceGameLiveStreaming.prx" ||
                       b.required.module == "libSceNpSessionSignaling.prx" ||
                       b.required.module == "libSceErrorDialog.prx") {
                const auto id = b.required.module == "libSceGameLiveStreaming.prx" ? 0x81 :
                                b.required.module == "libSceNpSessionSignaling.prx" ? 0x112 : 0xac;
                check(modules.loaded(id), "optional_module_not_loaded");
                value = optional.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libSceJson2.prx") {
                check(np.json_loaded(), "json_module_not_loaded");
                check(!json_init.active(), "nested_json_callback");
                if (json_init.live() && (nid == services::scoped_json_nids[6] || nid == services::scoped_json_nids[8])) {
                    CallbackStep step(probe, thread, Family::json);
                    const auto status = json_init.begin(engine, thread, regs, progress.caller, context.worker.bottom,
                        context.worker.top, json_stub, image, json, nid, process.compiled_sdk);
                    step.finish(status.has_value());
                    if (!status) continue;
                    value = *status;
                } else value = json.dispatch(nid, engine.memory(), regs, json_allocator_vptr);
            } else if (b.required.module == "libSceNpCppWebApi.prx" && std::ranges::count(services::scoped_np_nids, nid))
                value = np.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceShare.prx" && std::ranges::count(services::scoped_share_nids, nid))
                value = offline.share(nid);
            else if (b.required.module == "libSceSaveData.native.prx" && nid == services::save_mount_nid)
                value = offline.mount(engine.memory(), regs);
            else if (b.required.module == "libSceSaveData.native.prx" && nid == services::save_unmount_nid)
                value = offline.unmount(engine.memory(), regs);
            else if (b.required.module == "libSceSaveData.native.prx" && std::ranges::count(services::scoped_save_nids, nid))
                value = offline.save(nid);
            else if (b.required.module == "libSceNpUniversalDataSystem.prx")
                value = uds.dispatch(nid, engine.memory(), regs, services::ScopedUdsProperties::real_arg(nid, engine, thread));
            else if (b.required.module == "libSceAvPlayer.native.prx") {
                check(modules.loaded(0xa5), "av_module_not_loaded");
                value = av.dispatch(nid, engine.memory(), regs);
            }
            else if (b.required.module == "libSceImeDialog.prx" || b.required.module == "libSceNpCommerce.prx" ||
                       b.required.module == "libScePlayerInvitationDialog.prx" || b.required.module == "libSceVrSetupDialog.prx") {
                const auto id = b.required.module == "libSceImeDialog.prx" ? 0x96 :
                                b.required.module == "libSceNpCommerce.prx" ? 0xa8 :
                                b.required.module == "libSceVrSetupDialog.prx" ? 0x130 : 0x10d;
                check(modules.loaded(id), "dialog_module_not_loaded");
                value = guest_dialogs.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libSceMouse.prx" || b.required.module == "libSceAudioIn.prx" ||
                       b.required.module == "libSceWebBrowserDialog.prx") {
                if (b.required.module != "libSceAudioIn.prx")
                    check(modules.loaded(b.required.module == "libSceMouse.prx" ? 0xa9 : 0xab),
                          "peripheral_module_not_loaded");
                value = peripherals.dispatch(nid, engine.memory(), regs);
            } else if (pc >= web_model_first && pc < web_model_end)
                value = web_method(pc, b.required.module.value_or(""), nid).invoke(nid, engine.memory(), regs);
            else if (b.required.module && scoped_web_call(pc, *b.required.module, nid))
                value = web.dispatch(nid, engine.memory(), regs, context.error_slot);
            else if (b.required.module == "libScePad.prx")
                value = pad.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceUserService.prx" && std::ranges::count(services::scoped_user_nids, nid))
                value = users.dispatch(nid, engine.memory(), regs);
            else if (pc == user_trap + 64 && b.required.module == "libkernel.prx" && nid == services::mprotect_nid)
                value = scoped_detail::protect_memory(engine, plan, mappings, direct, regs);
            else if (pc == user_trap + 66 && b.required.module == "libSceAgc.prx" && nid == services::agc_init_nid) {
                value = agc.initialize(engine.memory(), regs.rdi, regs.rsi);
                if (!value) progress.agc_version = uint32_t(regs.rsi);
            } else if (b.required.module == "libSceAgc.prx" &&
                     ((pc == user_trap + 68 && nid == services::agc_defaults_nid) ||
                      (pc == user_trap + 70 && nid == services::agc_internal_nid))) {
                value = agc.get(engine, regs.rdi, pc == user_trap + 70);
                ++progress.defaults_queries;
            } else if (pc == user_trap + 92 && b.required.module == "libSceAgc.prx" && nid == services::shader_nid) {
                check(agc.initialized(), "invalid_agc_setup");
                value = shaders.create(engine.memory(), regs.rdi, regs.rsi, regs.rdx,
                    [&](uint64_t address, uint64_t length, bool code) {
                        return owns_shader_range(engine, mappings, heap, plan, address, length, code);
                    });
                if (!value) ++progress.shader_calls;
            } else if (pc == user_trap + 72 && b.required.module == "libSceAgc.prx" && nid == services::agc_trinity_nid)
                value = agc.trinity(engine.memory(), regs.rdi);
            else if (b.required.module == "libSceAgc.prx") {
                check(agc.initialized(), "invalid_agc_setup");
                // The owner may issue commands while growing its buffer.
                // Prevent other threads from recording through that descriptor.
                for (const auto& [id, pending] : growing)
                    check(id == thread || pending.op.dcb != regs.rdi, "concurrent_agc_growth");
                const ScopedStackBounds stack{context.worker.bottom, context.worker.top};
                auto record = [&](const ScopedContextWords& words, bool fallback = false) {
                    check(!growing.contains(thread), "recursive_agc_growth");
                    CallbackStep step(probe, thread, Family::growth);
                    Growth work{};
                    work.caller = progress.caller;
                    work.nid = nid;
                    work.fallback = fallback;
                    work.op.begin(regs.rdi, words, regs.rsp, stack);
                    value = advance_context(work, false);
                    if (!value) growing.emplace(thread, std::move(work));
                    step.finish(value != 0, fallback ? Route::fallback_provider : Route::ordinary);
                    return value != 0;
                };
                if (pc >= fallback_base && pc < fallback_end) {
                    const auto& offer = checked_fallback_offer(pc, b);
                    if ((nid == scoped_flow_nids[0] || nid == scoped_flow_nids[6]) && !growing.contains(thread)) {
                        if (!record(scoped_fixed_words(nid, regs).value(), true)) continue;
                    } else if (nid == acb_flip_nid) value = video.record_flip(engine, regs, stack);
                    else if (offer.nid == context_state_nid) {
                        if (!record(scoped_context_words(uint32_t(regs.rsi)), true)) continue;
                    } else if (offer.nid == instances_nid) {
                        if (!record(scoped_fixed_words(nid, regs).value(), true)) continue;
                    } else {
                        value = fixed_packet(nid, engine, regs, stack, false, agc.cx_versions());
                        if (nid == acb_acquire_nid) ++progress.acquire_packets;
                    }
                    ++progress.fallback_calls;
                } else if (const auto operation = scoped_record_operation(pc, nid)) {
                    if (const auto words = scoped_fixed_words(nid, regs)) {
                        if (!record(*words)) continue;
                    } else value = operation(engine, regs);
                } else if (pc == user_trap + 218 && nid == compute_list_nid)
                    value = scoped_sh_pairs(engine, regs, stack);
                else if (pc == user_trap + 170 && nid == prim_nid)
                    value = scoped_prim(engine, nid, regs, stack);
                else if (pc == user_trap + 178 && nid == interpolant_nid)
                    value = scoped_interp(engine, nid, regs, stack);
                else if (pc == user_trap + 180 && nid == sh_direct_nid)
                    value = scoped_registers(engine, nid, regs, stack);
                else if (pc == user_trap + 156 && nid == set_flip_nid)
                    value = video.record_flip(engine, regs, stack);
                else if (pc == user_trap + 224 && nid == wait_safe_nid)
                    value = video.record_wait(engine, regs, stack);
                else if (pc == user_trap + 182 && nid == payload_nid)
                    value = scoped_payload(engine, regs);
                else if (pc == user_trap + 198 && nid == event_write_nid) {
                    if (!record(scoped_event_words(regs))) continue;
                } else if (pc == user_trap + 200 && nid == scratch_nop_nid)
                    value = scoped_nop(engine, regs, stack);
                else if (pc == user_trap + 202 && nid == scratch_write_nid)
                    value = scoped_write_data(engine, regs, stack);
                else if (pc == user_trap + 204 && nid == scratch_release_nid) {
                    // A callback may itself record in place, but cannot start another growth.
                    if (growing.contains(thread)) value = scoped_release_mem(engine, regs, stack);
                    else if (!record(scoped_release_words(engine, regs, stack))) continue;
                    ++progress.release_packets;
                } else if (pc == user_trap + 206 && nid == scratch_wait_nid)
                    value = scoped_wait_reg_mem(engine, regs, stack);
                else if (pc == user_trap + 208 && nid == patch_write_nid)
                    value = scoped_patch_write(engine, regs);
                else if (pc == user_trap + 210 && nid == patch_wait_nid)
                    value = scoped_patch_wait(engine, regs);
                else if (pc == user_trap + 212 && nid == patch_release_nid)
                    value = scoped_patch_release(engine, regs);
                else if (pc == user_trap + 214 && nid == acquire_nid) {
                    value = scoped_acquire_mem(engine, regs, stack);
                    ++progress.acquire_packets;
                } else throw std::runtime_error("unsupported_scoped_service");
            } else if (b.required.module && scoped_ajm_call(pc, *b.required.module, nid)) {
                value = ajm.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module && scoped_audio_call(pc, *b.required.module, nid)) {
                if (nid == services::scoped_audio2_nids[11] && uint32_t(regs.rsi)) {
                    std::chrono::steady_clock::time_point wake;
                    const auto result = audio.blocking_push(regs, wake);
                    if (!result) {
                        session.waits.sleep_until_ready(event, progress.caller, wake);
                        continue;
                    }
                    value = *result;
                } else {
                    if (session.waits.delay(event, progress.caller, audio.delay_us(nid, regs))) continue;
                    value = audio.dispatch(nid, engine.memory(), regs);
                }
            } else if (b.required.module == "libSceVideoOut.prx" && video.handles(pc, nid)) {
                value = video.dispatch(engine, mappings, nid, regs, completions.flip_pending());
                if (!value && nid == scoped_video_nids[1])
                    std::get<services::Batch4>(batches.handlers).close_video(queues);
                if (!value && nid == scoped_video_nids[4]) {
                    // The virtual display runs at 60000/1001 Hz. Sleep this
                    // worker until the next tick, rechecking the port on wake.
                    constexpr auto period = services::Counter::frequency() * 1001;
                    const auto phase = (counter.read() % period) * 60000 % period;
                    constexpr auto scale = services::Counter::frequency() * 60000;
                    const auto us = ((period - phase) * 1000000 + scale - 1) / scale;
                    if (session.waits.delay(event, progress.caller, uint32_t(us))) continue;
                }
            } else if (pc == scoped_tls_trap && nid == tls_get_addr_nid && b.required.module == "libkernel.prx") {
                value = tls_get_addr(engine.memory(), workers.tls_layout(), context.worker.fs, regs);
            } else if (pc == install_exception_trap && b.required.module == "libkernel.prx" &&
                       nid == services::install_exception_nid) {
                value = exceptions.install(uint32_t(regs.rdi), regs.rsi, owns_handler);
            } else if (pc == raise_exception_trap && b.required.module == "libkernel.prx" &&
                       nid == services::raise_exception_nid) {
                const auto* receiver = schedule.live_worker(regs.rdi);
                value = exceptions.raise(uint32_t(regs.rsi), receiver != nullptr, [&](uint64_t handler) {
                    const auto id = receiver->thread;
                    signals.request(id, receiver->fs, handler, session.waits.runnable_for_signal(id),
                                    [&](uint64_t target) { deliver_signal(*receiver, target); });
                });
            } else if (pc == kernel_posix_clock_trap && b.required.module == "libkernel.prx" &&
                       nid == posix_clock_gettime_nid) {
                value = network.dispatch(nid, engine.memory(), regs, context.error_slot, web);
            } else if (b.required.module == "libkernel.prx" && nid == posix_equal_nid) {
                value = regs.rdi == regs.rsi;
            } else if (b.required.module == "libkernel.prx" && nid == posix_detach_nid) {
                value = schedule.detach(regs.rdi);
            } else if (b.required.module == "libkernel.prx" && (nid == services::kernel_fchmod_nid ||
                       std::ranges::count(services::posix_io_nids, nid))) {
                value = services::scoped_posix_io(nid, files, engine.memory(), regs, context.error_slot);
            } else if ((b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_kernel_core_nids, nid)) ||
                       (b.required.module == "libc.prx" && nid == services::scoped_clock_nid)) {
                if (nid == services::scoped_umtx_nid) {
                    auto result = services::scoped_umtx(engine.memory(), context.error_slot, session.waits,
                                                        event, progress.caller);
                    if (!result) {
                        signals.parked(thread, regs.fs, [&](uint64_t target) { deliver_signal(context.worker, target); });
                        continue;
                    }
                    value = *result;
                } else if (nid == services::scoped_sleep_nid) {
                    if (session.waits.delay(event, progress.caller, uint64_t(uint32_t(regs.rdi)) * 1000000)) continue;
                    value = 0;
                } else if (nid == services::scoped_checked_release_nid) {
                    value = direct.checked_release(regs.rdi, regs.rsi, [&] {
                        return mappings.release_direct(engine, direct, regs.rdi, regs.rsi, video.pins());
                    });
                    progress.mapped_bytes = mappings.mapped_bytes();
                } else {
                    value = services::scoped_kernel_core(nid, engine.memory(), regs, kernel, flags, queues, direct, vm, schedule);
                    if (!value && nid == services::scoped_cancel_event_flag_nid)
                        session.waits.notify_sleepers([&](uint64_t fs) { return flags.ready(fs); });
                }
            } else if (const auto operation = registry.wait(pc)) {
                const bool fallback = pc >= fallback_base && pc < fallback_end;
                if (fallback) checked_fallback_offer(pc, b);
                const auto result = kernel_wait(session.waits, queues, engine.memory(), *operation, event, progress.caller);
                if (validation && *operation == KernelWait::sleep)
                    validation->sleep(uint32_t(regs.rdi), !result, ScopedValidation::apr_completions(apr),
                                      progress.semaphores ? progress.semaphores->transitions.total : 0);
                if (!result) continue;
                value = *result;
                if (fallback) {
                    session.waits.notify_queues(queues);
                    ++progress.fallback_calls;
                }
            } else if (b.required.module == "libkernel.prx" &&
                       std::ranges::count(services::scoped_event_flag_nids, nid)) {
                auto result = flags.try_dispatch(nid, engine.memory(), regs, regs.fs);
                if (!result) {
                    session.waits.sleep_until_ready(event, progress.caller, flags.deadline(regs.fs));
                    continue;
                }
                value = *result;
                if (!value && (nid == services::scoped_event_flag_nids[1] || nid == services::scoped_event_flag_nids[2]))
                    session.waits.notify_sleepers([&](uint64_t fs) { return flags.ready(fs); });
            } else if (scoped_primary_binding<services::thread_pad_construct_nid>(b, pc)) {
                thread_pad.construct(engine.memory(), regs.rdi);
                pad_parent = regs.fs;
                value = regs.rax;
            } else if (scoped_primary_binding<services::thread_pad_launch_nid>(b, pc)) {
                check(pad_parent == regs.fs, "thread_pad_wrong_owner");
                if (!thread_pad.released()) {
                    const auto entry = thread_pad.launch_entry(engine.memory(), regs.rdi, regs.rsi);
                    const cpu::Registers child{.rdi = regs.rsi, .rdx = entry, .rcx = regs.rdi};
                    CallbackStep step(probe, thread, Family::thread_entry);
                    unsigned slot{};
                    check(!schedule.create(workers, attrs, child, false, initial, scoped_errno_address,
                                           probe ? &slot : nullptr), "thread_pad_create_failed");
                    step.child(slot);
                    check(engine.memory().read(regs.rsi, bytes) == cpu::CopyResult::ok, "thread_pad_invalid_slot");
                    thread_pad.begin_launch(engine.memory(), regs.rdi, regs.rsi, std::bit_cast<uint64_t>(bytes), entry);
                    ++progress.workers_started;
                    session.waits.sleep_until_ready(event, progress.caller);
                    continue;
                }
                thread_pad.finish_launch(engine.memory(), regs.rdi);
                value = regs.rax;
            } else if (scoped_primary_binding<services::thread_pad_release_nid>(b, pc)) {
                thread_pad.child_release(engine.memory(), regs.rdi, regs.fs);
                session.waits.notify_sleepers([&](uint64_t fs) { return fs == pad_parent; });
                value = regs.rax;
            } else if (scoped_primary_binding<services::thread_pad_destroy_nid>(b, pc)) {
                check(pad_parent == regs.fs, "thread_pad_wrong_owner");
                thread_pad.destroy(engine.memory(), regs.rdi);
                pad_parent = 0;
                value = regs.rax;
            } else if (scoped_primary_binding<services::thread_join_nid>(b, pc)) {
                check(!regs.rsi, "unsupported_thread_join_result");
                value = schedule.join(engine.memory(), regs.fs, regs.rdi, 0);
            } else if (const auto worker_op = scoped_worker_operation(nid);
                       b.required.module == "libkernel.prx" && std::ranges::count(scoped_worker_nids, worker_op)) {
                if (worker_op == scoped_worker_nids[3]) {
                    if (probe && thread != main_thread) probe->worker_exit(thread, false);
                    finish_thread(regs.rdi, true);
                    complete_service();
                    if (thread != main_thread) ++progress.worker_calls;
                    continue;
                }
                uint32_t error;
                if (worker_op == scoped_worker_nids[2])
                    error = schedule.join(engine.memory(), regs.fs, regs.rdi, regs.rsi);
                else {
                    CallbackStep step(probe, thread, Family::thread_entry);
                    unsigned slot{};
                    error = schedule.create(workers, attrs, regs, worker_op == scoped_worker_nids[0],
                                            initial, scoped_errno_address,
                                            probe ? &slot : nullptr);
                    if (!error) {
                        step.child(slot);
                        ++progress.workers_started;
                    } else ++progress.worker_create_errors;
                }
                value = scoped_worker_result(nid, error);
                if (validation && error) validation->provider_error();
            } else if (pc >= fallback_base && pc < fallback_end) {
                if (std::ranges::find(services::scoped_resolver_nids, nid) != services::scoped_resolver_nids.end()) {
                    checked_fallback_offer(pc, b);
                    value = network.resolver.dispatch(nid, engine.memory(), regs, context.error_slot);
                } else if (b.required.module == "libSceHttp.prx") {
                    checked_fallback_offer(pc, b);
                    value = network.dispatch(nid, engine.memory(), regs, context.error_slot, web);
                } else if (nid == scoped_setjmp_nid) {
                    checked_fallback_offer(pc, b);
                    value = scoped_setjmp(engine, thread, regs, progress.caller);
                } else value = fallback_dispatch(kernel, engine.memory(), pc, b, regs, &registry, &engine, thread, &random, stdout_address, &attrs, &apr, &queues, context.error_slot);
                // Both AMPR completions and user events originate in the fallback providers.
                session.waits.notify_queues(queues);
                ++progress.fallback_calls;
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_kernel_attr_nids, nid))
                value = attrs.dispatch_kernel(nid, engine.memory(), regs);
            else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_posix_attr_nids, nid))
                value = attrs.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_posix_key_nids, nid))
                value = kernel.posix_key(nid, engine.memory(), regs);
            else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_posix_sched_nids, nid))
                value = kernel.posix_sched(nid, engine.memory(), regs);
            else if (b.required.module == "libkernel.prx" && nid == services::scoped_gettimeofday_nid)
                value = services::scoped_gettimeofday(engine.memory(), regs.rdi, regs.rsi, context.error_slot);
            else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_scheduler_nids, nid))
                value = services::scoped_scheduler(nid, engine.memory(), uint32_t(regs.rdi), context.error_slot);
            else if (b.required.module == "libkernel.prx" && nid == services::kernel_stat_nid)
                value = registry.invoke_file(pc, engine.memory(), regs, app.path());
            else if (b.required.module == "libkernel.prx" && nid == services::reserve_virtual_range_nid)
                value = vm.reserve(engine.memory(), regs.rdi, regs.rsi, uint32_t(regs.rdx), regs.rcx);
            else if (b.required.module == "libkernel.prx" && nid == services::munmap_nid)
                value = address_space.unreserve(regs.rdi, regs.rsi, mapper);
            else if (b.required.module == "libkernel.prx" && pc == scoped_services + 0x414 && nid == scoped_query_nid)
                value = services::scoped_virtual_query(engine.memory(), regs, vm, mappings, direct);
            else if (scoped_primary_binding<services::direct_map_nid>(b, pc)) {
                // sceKernelMapNamedDirectMemory passes the label after the
                // return address. Validate it without using it for placement.
                check(context.worker.top - regs.rsp >= 16 &&
                      engine.memory().read(regs.rsp + 8, bytes) == cpu::CopyResult::ok, "invalid_scoped_stack");
                services::DirectMemory::read_name(engine.memory(), std::bit_cast<uint64_t>(bytes));
                value = vm.map_anywhere(engine.memory(), regs, map_direct);
                if (validation && value) validation->provider_error();
            } else if (b.required.module == "libkernel.prx" && nid == services::scoped_map_nid) {
                // Without fixed placement the address slot holds a hint.
                // Use the named mapping's reservation and rollback path.
                value = services::ScopedVm::can_place_direct(uint32_t(regs.rcx))
                          ? vm.map_anywhere(engine.memory(), regs, map_direct) : map_direct(regs);
                if (validation && value) validation->provider_error();
            } else if (b.required.module == "libkernel.prx" && nid == services::scoped_batch_nid) {
                ++progress.batches;
                value = progress.batch_result = services::scoped_batch(engine, regs, map_direct);
                if (validation && value) validation->provider_error();
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_direct_nids, nid)) {
                if (nid == services::scoped_direct_nids[2]) {
                    value = mappings.release_direct(engine, direct, regs.rdi, regs.rsi, video.pins());
                    progress.mapped_bytes = mappings.mapped_bytes();
                } else value = direct.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libkernel.prx" &&
                       (std::ranges::count(services::scoped_posix_nids, nid) ||
                        std::ranges::count(services::scoped_pthread_nids, nid))) {
                const auto op = services::scoped_posix::operation(nid);
                value = op == nid ? posix.dispatch(nid, engine.memory(), regs, regs.fs)
                                  : posix.dispatch_kernel(nid, engine.memory(), regs, regs.fs);
                if (validation && value && op != services::scoped_posix::thread_self)
                    validation->provider_error();
                if (!value && (op == services::scoped_posix::cond_signal ||
                               op == services::scoped_posix::cond_broadcast))
                    session.waits.notify_sleepers([&](uint64_t fs) { return posix.condition_signalled(fs); });
            } else if (b.required.module == "libc.prx" && (nid == services::scoped_catch_nids[0] ||
                       (nid == services::unwind_resume_nid && unwind.cleaning(thread)))) {
                check(caller != plan.modules.end() && !plugin && !bridge.active() && !signals.active(thread) &&
                      !context.exits.active() && !once.active(thread) && !notifications.active(thread) &&
                      !sorts.active(thread) && !searches.active(thread) && !json_init.active(thread) &&
                      !finalize.active(thread) && !growing.contains(thread) && !plugins.pending(thread),
                      "unsupported_guest_throw_context");
                if (nid == services::scoped_catch_nids[0]) {
                    lifetime.raise(regs, heap, [&](uint64_t token) {
                        unwind.transfer(engine, thread, regs, progress.caller, context.worker.bottom,
                                        context.worker.top, token, catch_stub, *caller, plan);
                    });
                } else {
                    check(lifetime.uncaught(regs.fs), "invalid_guest_unwind_resume");
                    unwind.resume(engine, thread, regs, context.worker.bottom, context.worker.top, catch_stub, *caller);
                }
                // The throw never returns to its caller. Resume the checked
                // guest trampoline without offering a normal service RET.
                registry.commit();
                if (thread != main_thread) ++progress.worker_calls;
                complete_service();
                continue;
            } else if (b.required.module == "libc.prx" && nid == services::scoped_catch_nids[1]) {
                value = lifetime.end(engine.memory(), regs, heap, unwind.cleaning(thread));
            } else if (b.required.module == "libc.prx" && std::ranges::count(backtrace_nids, nid)) {
                value = scoped_backtrace(nid, engine.memory(), regs, progress.caller,
                                         context.worker.bottom, context.worker.top, plan.modules);
            } else if (b.required.module == "libc.prx" && nid == services::cxa_finalize_nid) {
                CallbackStep step(probe, thread, Family::finalize);
                const bool more = finalize.begin(cxx, engine, thread, regs, progress.caller, context.worker.bottom,
                                                 context.worker.top, finalize_stub);
                step.finish(!more);
                if (more) continue;
                value = regs.rax;
            } else if (b.required.module == "libc.prx" && nid == services::bad_cast_d1_nid) {
                objects.destroy_bad_cast(engine.memory(), regs.rdi);
                value = regs.rax;
            } else if (b.required.module == "libc.prx" && std::ranges::count(services::libc_core_nids, nid)) {
                value = libc_core.dispatch(nid, engine, thread, regs, heap, context.error_slot, bool(process.initialize));
            } else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_cxx_lifetime_nids, nid)) {
                if (nid == services::execute_once_nid) {
                    auto executable = [&](uint64_t address) {
                        auto owns = [&](const auto& m) { return ScopedThreadExit::executable(m, address); };
                        return std::ranges::any_of(plan.modules, owns) ||
                               (plugin && std::ranges::any_of(plugin->plan.modules, owns));
                    };
                    CallbackStep step(probe, thread, Family::once);
                    try {
                        const bool more = once.begin(engine, thread, regs, progress.caller, context.worker.bottom,
                                                     context.worker.top, once_stub, executable);
                        step.finish(!more);
                        if (more) continue;
                    } catch (const std::runtime_error& error) {
                        if (std::string_view(error.what()) == "scoped_lock_wait") step.park();
                        throw;
                    }
                    value = 1;
                } else value = lifetime.dispatch(nid, engine.memory(), regs, heap);
            } else if (b.required.module == "libc.prx" && nid == services::thread_sleep_nid) {
                if (session.waits.sleep_until(event, progress.caller, [&] {
                        return services::scoped_xtime(engine.memory(), regs.rdi);
                    })) continue;
                value = 0;
            } else if (b.required.module == "libc.prx" && (nid == services::mutex_try_nid ||
                       nid == services::timed_condition_nid || std::ranges::count(services::scoped_cxx_nids, nid))) {
                value = cxx.dispatch(nid, engine.memory(), regs, plugin ? &plugin->module() : nullptr);
                if (!value && (nid == services::scoped_cxx_sync_nids[0] || nid == services::scoped_cxx_sync_nids[4]))
                    session.waits.notify_sleepers([&](uint64_t fs) { return cxx.condition_signalled(fs); });
            } else if (b.required.module == "libc.prx" && nid == services::memset_nid &&
                     regs.rdx > services::max_memset_bytes && mappings.overlaps_virtual(regs.rdi, regs.rdx)) {
                progress.fill_bytes = regs.rdx;
                check(vm.contains(regs.rdi, regs.rdx), "cross_reservation_fill");
                value = mappings.fill(engine.memory(), regs.rdi, regs.rsi, regs.rdx);
                progress.fill_bytes = 0;
            } else if (b.required.module == "libc.prx" && nid == services::memcpy_nid &&
                       regs.rdx > (1u << 20) && mappings.covers_virtual(regs.rdi, regs.rdx) &&
                       mappings.covers_virtual(regs.rsi, regs.rdx)) {
                check(vm.contains(regs.rdi, regs.rdx) && vm.contains(regs.rsi, regs.rdx),
                      "cross_reservation_copy");
                value = mappings.copy(engine.memory(), regs.rdi, regs.rsi, regs.rdx);
            } else if (b.required.module == "libc.prx" && std::ranges::count(services::transfer_nids, nid))
                value = services::scoped_memory(nid, heap, engine.memory(), regs, options.large_mappings, &image);
            else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_wide_nids, nid))
                value = services::scoped_wide(nid, engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == services::memcmp_nid)
                value = services::scoped_memcmp(engine.memory(), regs.rdi, regs.rsi, regs.rdx);
            else if (b.required.module == "libc.prx" && services::batch11_primary(pc - user_trap, nid)) {
                const bool sort = nid == services::qsort_nid;
                CallbackStep step(sort ? probe : nullptr, thread, Family::qsort);
                if (sort && regs.rsi >= 2) {
                    check(ScopedThreadExit::executable(image, regs.rcx), "invalid_qsort_target");
                    if (services::verified_sort_u32(engine.memory(), regs)) {
                        check(regs.rdi > regs.rsp + 7 || regs.rdi + (regs.rsi * 4 - 1) < regs.rsp,
                              "invalid_qsort_entry");
                        services::sort_u32(engine.memory(), regs.rdi, regs.rsi);
                    } else if (!sorts.begin(engine, thread, regs, progress.caller, context.worker.bottom,
                                            context.worker.top, sort_stub, &image,
                                            probe ? &probe->sort_checks() : nullptr)) {
                        step.finish(false, options.qsort_limit() == services::ScopedSort::Limit::standard
                                           ? Route::standard_limit : Route::unverified_key);
                        continue;
                    }
                    value = regs.rax;
                } else value = services::batch11_dispatch(nid, engine.memory(), regs);
                step.finish(true);
            } else if (b.required.module == "libc.prx" && nid == services::scoped_vsnprintf_nid)
                value = services::scoped_vsnprintf(engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == services::scoped_printf_nid)
                value = services::scoped_printf(engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == "1D0H2KNjshE") {
                const auto [base, exponent] = engine.scalar_args(thread);
                engine.set_scalar_result(thread, services::scoped_powf(base, exponent));
                value = regs.rax;
            } else if (b.required.module == "libc.prx" && primary_scalar(engine, thread, pc, nid, regs, context.error_slot, &trig))
                value = regs.rax;
            else if (b.required.module == "libSceSystemService.prx" && std::ranges::count(services::scoped_platform_nids, nid))
                value = progress.platform.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceSystemService.prx" && nid == services::system_param_nid) {
                value = scoped_system_param(engine.memory(), uint32_t(regs.rdi), regs.rsi);
            } else if (scoped_primary_binding<services::save_dialog_initialize_nid>(b, pc) ||
                       scoped_primary_binding<services::save_dialog_update_nid>(b, pc))
                value = dialogs.save(nid, modules.loaded(services::ScopedDialogs::save_module_id));
            else if (b.required.module == "libSceCommonDialog.prx" && nid == services::common_dialog_initialize_nid)
                value = dialogs.dispatch(nid, engine.memory(), regs.rdi);
            else if (b.required.module == "libSceSysmodule.prx" && nid == services::sysmodule_load_nid) {
                switch (regs.rdi) {
                case ScopedUpdateModule::id: value = updates.load(); break;
                case services::uds_module_id: value = uds.load(regs.rdi); break;
                case services::share_module_id: value = offline.load_share(); break;
                case services::ScopedPlayGo::module_id: value = playgo.load(regs.rdi); break;
                case services::ScopedAppContent::module_id: value = app.load(regs.rdi); break;
                case services::ScopedDialogs::module_id: value = dialogs.load(); break;
                default:
                    value = modules.supports(regs.rdi) ? modules.load(regs.rdi) : np.load(regs.rdi);
                    break;
                }
            } else if (const auto* sound = registry.audio(pc))
                value = sound->invoke(ngs2, modules.loaded(0x0b), engine.memory(), regs,
                    mappings, sound->service == Service::pan_init ? engine.scalar_args(thread)[0] : 0);
            else if (std::ranges::any_of(scoped_calls, [&](auto c) { return c.pc == pc; }))
                value = dispatch_scoped(engine, libc, b, pc, regs, &files, &app, &playgo, &dialogs, &schedule);
            else throw std::runtime_error("unsupported_scoped_service");
        } catch (const std::runtime_error& error) {
            const std::string_view reason(error.what());
            if (reason == "scoped_cond_release") {
                session.waits.wake();
                session.waits.sleep_until_ready(event, progress.caller, b.required.module == "libc.prx"
                    ? cxx.condition_deadline(regs.fs) : posix.condition_deadline(regs.fs));
            } else if (reason == "scoped_join_wait") {
                session.waits.sleep_until_ready(event, progress.caller);
            } else if (reason == "scoped_lock_wait") {
                session.waits.park(event, progress.caller);
                if (b.required.module == "libkernel.prx" &&
                    services::scoped_posix::operation(nid) == services::scoped_posix::mutex_lock)
                    signals.parked(thread, regs.fs, [&](uint64_t target) { deliver_signal(context.worker, target); });
            } else throw;
            continue;
        }
        check(engine.memory().read(regs.rsp, bytes) == cpu::CopyResult::ok &&
              std::bit_cast<uint64_t>(bytes) == progress.caller, "changed_scoped_return");
        engine.set_rax(thread, value);
        registry.commit();
        if (menu.enabled() && b.required.module == "libScePad.prx")
            menu.observe_read(pad, uint32_t(regs.rdi), nid, value);
        if (validation) validation->returned(value);
        if (comparisons) comparisons->observe(progress.indexed_flips + progress.chain_flips, thread,
                                              progress.caller, nid, regs, value);
        session.waits.wake();
        if (thread != main_thread) ++progress.worker_calls;
        if (environment) initialized = true;
        complete_service();
        // Callbacks and parked imports can resume through their own stubs.
        // Offer only a normal image caller, after all service effects commit.
        if (pc != scoped_divide_trap && !bridge.active() && caller != plan.modules.end())
            cpu::offer_scoped_return(engine, thread, exit, progress.caller);
#ifdef PS5_ARM_NATIVE_SERVICES
        if (scalars && trig != ScopedTrigInput::other &&
            scalars->candidate(trig == ScopedTrigInput::finite, request && request->completed) &&
            thread == main_thread && !progress.workers_started && !plugins.used() && !plugin &&
            caller == plan.modules.begin() && &b == &target && b.module == image.name &&
            !pending_compute && !parked && !initializers.pending() && !cxx.pending_initializer() &&
            !bridge.active() && !context.exits.active() && !once.active(thread) &&
            !signals.active(thread) && !notifications.active(thread) && !json_init.active(thread) && !sorts.active(thread) &&
            !finalize.active(thread) && !searches.active(thread) && growing.empty() &&
            scalars->offer(b, pc, progress.caller, std::min<unsigned>(
                4096 - window, 1'000'000 - progress.calls % 1'000'000)))
            offer = &scalars->request;
#endif
    }
    if (probe) probe->cancel();
    throw std::runtime_error("cancelled");
}
}

int run_live_session(const char* source, const std::atomic_bool& interrupted, const Checkpoints& options,
                    Window* host, std::string_view selected) {
    Progress progress;
    progress.capture_path = options.capture;
    progress.menu = options.menu;
    std::unique_ptr<cpu::Engine> engine;
    std::optional<std::string> failure;
    std::optional<gpu::Error> graphics_error;
    std::optional<content::ImageFile> package;
    std::optional<checkpoint::Digest> before;
    auto digest = [](const content::Bytes& bytes) {
        checkpoint::Hash hash;
        hash.add(bytes.data(), bytes.size());
        return hash.finish();
    };
    try {
        if (!options.valid_menu_probe() || (options.menu.enabled() && host))
            throw std::runtime_error("invalid_menu_probe");
        if (options.menu.enabled()) {
            const char* dir = std::getenv("PS5_SCOPED_READBACK_DIR");
            const char* changes = std::getenv("PS5_SCOPED_READBACK_CHANGES");
            if (!dir || !*dir || (changes && std::string_view(changes) == "1"))
                throw std::runtime_error("menu_probe_requires_readback");
        }
        if (!options.valid_rotation(host != nullptr))
            throw std::runtime_error("invalid_checkpoint_rotation");
        if (!options.valid_submission_step() || (options.next_submission && host))
            throw std::runtime_error("invalid_submission_step");
        if (!options.valid_seconds())
            throw std::runtime_error("invalid_scoped_seconds");
        if ((options.large_mappings && (options.enabled() || options.extended_mappings)) ||
            (options.automatic_direct && !options.extended_mappings))
            throw std::runtime_error("invalid_large_mapping_options");
        if ((options.save || options.load) && !options.native_checkpoint)
            throw std::runtime_error("checkpoint_requires_native");
        if (options.guest_clock_divisor != 1 && options.enabled())
            throw std::runtime_error("invalid_guest_clock_checkpoint");
        if (const auto* plan = std::getenv("PS5_FEX_CHECKED_PLAN"); options.native_checkpoint && plan && *plan)
            throw std::runtime_error("native_checkpoint_external_plan");
        if (options.native_checkpoint &&
            (!options.native_launch_allowed(options.automatic_direct, host != nullptr) ||
             !options.render || !options.automatic_allocations ||
             !options.extended_mappings || !cpu::arm_runtime_available()))
            throw std::runtime_error("native_checkpoint_requires_arm_owner");
        const services::GuestClock guest_clock(options.guest_clock_divisor);
        if (options.validate_runtime) progress.validation = std::make_unique<ScopedValidation>();
        std::shared_ptr<const content::Tree> tree;
        if (std::filesystem::is_directory(std::filesystem::symlink_status(source))) {
            tree = content::open_directory(source);
        } else {
            package.emplace(source);
            auto bytes = package->read([&](const auto& data) { before = digest(data); });
            tree = content::image_tree(std::move(bytes));
        }
        const auto application = content::describe(*tree);
        const auto& entry = application.entry;
        uint64_t remaining = module_read_budget;
        constexpr std::string_view path = "sce_module/libc.prx";
        const auto image = read_planned_module(*tree, entry, remaining);
        if (image) verify_selected_executable(*image, selected);
        const auto libc = read_planned_module(*tree, path, remaining);
        if (!image || !libc) throw std::runtime_error("missing_scoped_module");
        services::NativeObjects objects(*libc, object_base);
        const auto indexed_tools = indexed_live_tools(options.window_exporter, options.window_store);
        if (options.renderer_compatible && (host || indexed_tools || options.stop_after_checkpoint ||
                                            !options.native_checkpoint))
            throw std::runtime_error("checkpoint_renderer_proof");
        checkpoint::Hash hash;
        auto module = [&](std::string_view name, const auto& data) {
            if (options.native_checkpoint && data) {
                hash.string(name);
                hash.scalar(data->size());
                hash.add(data->data(), data->size());
            }
        };
        module(entry, image);
        module(path, libc);
        NativeDependencies dependencies;
        auto plan = loader::plan_typed(entry, [&](std::string_view name) -> std::optional<content::Bytes> {
            if (name == entry) return image;
            if (name == path) return libc;
            if (auto it = dependencies.find(name); it != dependencies.end()) return it->second;
            auto data = read_planned_module(*tree, name, remaining);
            module(name, data);
            // Keep the exact input used for native qualification. Mapping
            // must not reopen the source after the loader has selected it.
            if (data && (name.starts_with("Media/Modules/") || name.starts_with("sce_module/")))
                return dependencies.emplace(name, std::move(*data)).first->second;
            return data;
        }, session_catalog(&objects));
        std::array<uint8_t, 8> replay_guard;
        if (options.native_checkpoint) {
            if (options.stop_after_checkpoint) {
                // A fresh, private input for the comparison, shared by the
                // launches. Never accept a diagnostic save on a normal load.
                if (!std::cin.read(reinterpret_cast<char*>(replay_guard.data()), replay_guard.size()) ||
                    std::cin.peek() != EOF)
                    throw std::runtime_error("checkpoint_replay_input");
                hash.string("headless-replay-v1");
                hash.add(replay_guard.data(), replay_guard.size());
                // Pin the loaded snapshots before adding the build-specific UUID.
                auto inputs = hash;
                for (auto value : application.user_defined_params) inputs.scalar(value);
                std::cerr << "checkpoint_inputs_sha256=";
                Progress::print_digest(inputs.finish());
                std::cerr << '\n';
            }
            native_identity(hash, options);
            hash.string("ordered-draw-suspend-v1");
            hash.string("video-ranges-v1");
            for (auto value : application.user_defined_params) hash.scalar(value);
#if defined(__arm64__)
            hash.string("arm64");
#else
            throw std::runtime_error("checkpoint_host_architecture");
#endif
            for (const auto& b : plan.bindings) {
                hash.string(b.module);
                hash.string(b.symbol);
                hash.string(b.provider);
                hash.scalar(b.target);
                hash.scalar(b.value);
                hash.scalar(b.deferred);
                hash.scalar(bool(b.selected));
            }
        }
        engine = options.prepare_only ? cpu::preparation_engine() : cpu::native_arm64();
        if (!options.prepare_only) cpu::enable_scoped_vdivss(*engine);
        const auto layout = session_heap(options.extended_mappings, hash);
        auto startup = prepare_scoped_entry(*engine, plan, *image, objects, layout.arenas, &dependencies,
                                                  options.stop_after_checkpoint ? &replay_guard : nullptr);
        dependencies.clear();
        services::ScopedProcess process;
        try {
            process = services::scoped_process(plan, *image, &engine->memory());
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "missing_scoped_process") throw;
        }
        // Without a replacement allocator, independently verify the libc RET stub.
        auto cxx = process.initialize ? services::ScopedCxx(plan, process.parameters, callbacks + 1)
                                      : services::ScopedCxx(plan, *libc, callbacks + 1);
        try {
            if (!options.prepare_only)
                execute(*engine, plan, startup, objects, cxx, process, *tree, application, progress,
                        interrupted, options, layout, host, indexed_tools);
        } catch (...) {
            if (progress.menu.enabled()) engine->profile_frame(progress.menu.sequence);
            // A failed seal cannot replace the session failure.
            try { if (progress.stream) progress.stream->finish(); }
            catch (...) { std::cerr << "gpu_capture_incomplete=1\n"; }
            throw;
        }
        if (progress.stream) progress.stream->finish();
        if (progress.menu.enabled()) engine->profile_frame(progress.menu.sequence);
        if (options.skip_draw_flips) engine->profile_frame(options.skip_draw_flips);
    } catch (const gpu::Error& error) {
        graphics_error = error;
        failure = error.reason;
    } catch (const services::GuestTerminalFailure& error) {
        progress.terminal_error = error.error;
        failure = error.reason;
    } catch (const services::AprReadBudgetError& error) {
        if (progress.validation) progress.validation->apr_read_budget = error;
        failure = error.what();
    } catch (const std::exception& error) {
        failure = error.what();
    }
    if (options.native_checkpoint && engine)
        std::cerr << "checkpoint_arm_admitted=" << cpu::arm_session_active(*engine)
                  << " fex_reference_paths=" << cpu::native_reference_paths(*engine) << '\n';
    progress.executed = engine && engine->began_execution();
    engine.reset();
    // Recheck even on a failed import or cancellation. A changed package
    // must never authorize a checkpoint replay or a successful window close.
    if (before) {
        try {
            package->read([&](const auto& data) { progress.source_unchanged = digest(data) == *before; });
            if (!*progress.source_unchanged) throw std::runtime_error("source_changed");
        } catch (const std::exception& error) {
            progress.source_unchanged = false;
            progress.print(error.what());
            return 1;
        }
    }
    if (options.observe || options.stop_after_checkpoint) progress.report_trace();
    if (!failure && options.next_submission && !progress.saved)
        failure = "submission_step_no_capture";
    if (!failure) {
        progress.print(options.next_submission ? "submission_captured" :
                       options.prepare_only ? "prepared" :
                       options.stop_after_checkpoint ? "checkpoint_saved" :
                       options.skip_draw_flips ? "skip_draw_complete" :
                       progress.menu.complete() ? "menu_probe_complete" : "submission_ready");
        return 0;
    }
    progress.print(*failure, graphics_error ? &*graphics_error : nullptr);
    if (host && host->closed && *failure == "cancelled") return 0;
    if (options.enabled()) std::cerr << "checkpoint_failure_event=" << progress.events << '\n';
    return 1;
}
}
