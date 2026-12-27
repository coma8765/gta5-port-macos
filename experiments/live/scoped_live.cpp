#include "checkpoint/archive.hpp"
#include "scoped_live.hpp"
#include "window.hpp"
#include "runtime/additional_services.hpp"
#include "scoped_stream.hpp"
#include "scoped_sync.hpp"
#include "scoped_record.hpp"
#include "scoped_growth.hpp"
#include "scoped_event_op.hpp"
#include "scoped_acb.hpp"
#include "scoped_packets.hpp"
#include "scoped_dma.hpp"
#include "scoped_patch.hpp"
#include "scoped_video.hpp"
#include "scoped_shader_image.hpp"
#include "scoped_capture.hpp"
#include "scoped_graphics.hpp"
#include "scoped_indexed.hpp"
#include "scoped_offscreen.hpp"
#include "scoped_volume.hpp"
#include "scoped_fusion.hpp"
#include "scoped_image_copy.hpp"
#include "scoped_register_sync.hpp"
#include "../gpu/save.hpp"
#include "../gpu/indexed_ppm.hpp"
#include "scoped_entry.hpp"
#include "services/scoped_batch.hpp"
#include "services/scoped_sort.hpp"
#include "services/scoped_query.hpp"
#include "services/scoped_shader.hpp"
#include "scoped_schedule.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/module_read.hpp"
#include "runtime/session.hpp"
#include "services/init_env.hpp"
#include "services/game_intent.hpp"
#include "services/mount.hpp"
#include "services/save_stat.hpp"
#include "services/scoped_stat.hpp"
#include "services/scalar_math.hpp"

#include <cstdio>
#include <iostream>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace ps5::runtime::live_profile {
namespace {
// Read the active guest allocation only after retirement. Intermediate
// attachments and host presentation textures do not establish scanout.
std::vector<uint8_t> read_scoped_flip(cpu::Engine& engine, const services::ScopedMap& mappings,
                                      const ScopedVideo& video, gpu::DisplayCapture mode) {
    const auto handle = video.blank_handle();
    const auto slot = video.active_slot();
    if (slot == UINT32_MAX) throw std::runtime_error("no_active_display");
    video.validate_surface(engine, mappings, handle, slot);
    const auto& group = *video.registration(handle);
    const auto attr = std::bit_cast<std::array<uint32_t,20>>(group.attribute);
    const gpu::OfflineDisplay display{handle,attr[3],attr[4],group.addresses,attr[1],attr[5],attr[8]};
    display.validate();
    if (display.mode || display.format || display.allocation_size() > (64u << 20))
        throw std::runtime_error("unsupported_indexed_display");
    gpu::Resource source{display.addresses[slot], std::vector<uint8_t>(display.allocation_size())};
    if (engine.memory().read(source.address, source.bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_indexed_display");
    return gpu::indexed_display_ppm(source, display.width, display.height, mode);
}

struct Progress {
    uint64_t workers_started{}, worker_create_errors{}, workers_exited{}, worker_calls{};
    uint64_t fallback_calls{}, calls{}, pc{}, trap{}, caller{}, fault{};
    uint64_t map_prot{}, map_bytes{}, map_result{}, mapped_bytes{}, rejected_at_bytes{};
    uint64_t fill_bytes{}, batches{}, batch_result{};
    std::optional<ScopedCapture> stream;
    const char* capture_path{};
    const char* submission = "not_reached";
    bool saved{};
    std::array<uint32_t, compute_end> serials{};
    uint32_t guest_queue{}, first_opcode{};
    uint64_t retired_dma{}, retired_waits{}, retired_acquires{}, indexed_flips{};
    // Diagnostics for this invocation only. Restored flips do not count as
    // evidence that a pack was selected by the current launcher.
    uint64_t shared_indexed_flips_this_run{}, direct_indexed_flips_this_run{};
    // Direct is a subset of shared. Specialized counts only successful
    // presentations through the compatibility renderer.
    uint64_t specialized_indexed_flips_this_run{};
    uint64_t retired_exports_this_run{};
    bool varied_flip{};
    uint64_t retired_submissions{}, retired_releases{}, suspend_points{};
    uint64_t release_packets{}, acquire_packets{};
    uint64_t command_words{}, agc_version{}, defaults_queries{}, shader_calls{};
    std::string nid;
    bool executed{};
    uint64_t busiest_return{}, busiest_count{}, window_end{};

    uint64_t events{}, prefix{}, previous_prefix{};
    checkpoint::Hash sequence, commands;
    uint64_t observed{}, buffers{};

    void report_trace() {
        auto print_digest = [](checkpoint::Digest digest) {
            static constexpr char hex[] = "0123456789abcdef";
            for (auto b : digest) std::cerr << hex[b >> 4] << hex[b & 15];
        };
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
           retired_submissions, retired_releases, retired_dma, retired_waits, retired_acquires, indexed_flips, synchronized, graphics,
           suspend_points, release_packets, acquire_packets,
           command_words, agc_version, defaults_queries, shader_calls, nid, busiest_return,
           busiest_count, window_end, events);
        if (ar.loading()) submission = graphics ? "graphics" : synchronized ? "synchronization" : retired_submissions ? "release_only" : "not_reached";
    }

    void print(std::string_view reason) const {
        constexpr std::string_view safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+-";
        if (reason.empty() || reason.size() > 96 || reason.find_first_not_of(safe) != reason.npos)
            reason = "scoped_execution_error";
        std::cout << std::boolalpha << "{\"executed\":" << executed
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
                  << ",\"shared_indexed_flips_this_run\":" << shared_indexed_flips_this_run
                  << ",\"direct_indexed_flips_this_run\":" << direct_indexed_flips_this_run
                  << ",\"specialized_indexed_flips_this_run\":" << specialized_indexed_flips_this_run
                  << ",\"retired_exports_this_run\":" << retired_exports_this_run
                  << ",\"varied_flip_detected\":" << (varied_flip ? "true" : "false")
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
                  << ",\"capture_file\":\"" << (saved ? "saved" : "none") << "\",\"frames\":0}\n";
    }
};

uint64_t replacement(const services::ScopedProcess& p, std::string_view nid) {
    if (nid == "bzQExy189ZI") return p.initialize;
    constexpr std::array<std::string_view, 4> heap_nids{
        services::malloc_nid, services::free_nid, services::calloc_nid, services::realloc_nid};
    for (size_t i = 0; i < heap_nids.size(); ++i)
        if (nid == heap_nids[i]) return p.allocator[i];
    for (size_t i = 0; i < p.operator_nids.size(); ++i)
        if (nid == p.operator_nids[i]) return p.operators[i];
    return 0;
}

void execute(cpu::Engine& engine, const loader::Plan& plan, const PreparedStartup& startup,
             const services::NativeObjects& objects, services::ScopedCxx& cxx,
             const services::ScopedProcess& process, const content::Tree& tree, Progress& progress,
             const std::atomic_bool& interrupted, const Checkpoints& options, checkpoint::Digest identity,
             services::Pad::Source input, Window* window) {
    using scoped_detail::check;
    services::ScopedVm vm;
    services::ScopedDirect direct;
    services::ScopedMap mappings(options.extended_mappings);
    const auto map_direct = [&](const cpu::Registers& args) {
        const auto result = mappings.map(engine, args,
            [&](auto start, auto size) { return vm.contains(start, size); },
            [&](auto start, auto size) { return direct.contains(start, size); });
        progress.mapped_bytes = mappings.mapped_bytes();
        if (result && !progress.map_result) {
            progress.rejected_at_bytes = progress.mapped_bytes;
            progress.map_prot = uint32_t(args.rdx);
            progress.map_bytes = args.rsi;
            progress.map_result = result;
        }
        return result;
    };
    ScopedVideo video;
    ScopedQueueRegisters queue_registers;
    services::ScopedAudio audio;
    services::ScopedAjm ajm;
    services::ScopedPad pad;
    services::ScopedUser users;
    services::ScopedWeb web;
    services::ScopedNetwork network;
    services::ScopedMedia media;
    services::ScopedJsonValues json_values;
    services::ScopedLibcRuntime crt;
    services::ScopedSystemExtra system_extra;
    services::ScopedOffline offline;
    AdditionalServices additional;
    services::ScopedResolver resolver;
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
    services::ScopedShader shaders;
    services::SystemStatus system;
    services::ScopedDialogs dialogs;
    services::ScopedPosix posix;
    services::ScopedEventFlag flags;
    services::ScopedThreadAttrs attrs;
    services::ScopedAppContent app;
    services::ScopedPlayGo playgo(tree);
    services::Random random;
    services::Counter counter;
    services::FallbackKernel kernel(nullptr, scoped_fs);
    services::FallbackFiles files(tree);
    services::ScopedStat file_stat(tree, files.metadata);
    services::ScopedEqueue queues;
    services::ScopedApr apr(tree, files.metadata, &queues);
    const auto out = std::ranges::find(objects.exports(), services::scoped_stdout_nid, &loader::NativeExport::nid);
    const auto stdout_address = out == objects.exports().end() ? 0 : out->address;
    services::Heap heap;
    engine.map(heap.base, heap.capacity, 6);
    engine.map(heap.secondary_base, heap.secondary_capacity, 6);
    heap.enable_secondary_arena();
    services::NativeLibc libc;
    std::vector<Trap> allowed{{callbacks, callbacks + 1}, {callbacks + 1, callbacks + 2}};
    allowed.push_back({json_pure_virtual, json_pure_virtual + 1});
    ScopedCallbacks initial;
    uint64_t init_trap{};
    for (const auto& [pc, binding] : startup.targets) {
        allowed.push_back({pc, pc + 1});
        if (binding->deferred || binding->required.module != "libc.prx") continue;
        const auto nid = std::string_view(binding->symbol).substr(0, 11);
        if (const auto target = replacement(process, nid)) {
            initial.install(engine, pc, target);
            allowed.push_back({pc + 14, pc + 15});
            if (nid == "bzQExy189ZI") init_trap = pc;
        }
    }
    for (const auto& [pc, object] : objects.traps()) allowed.push_back({pc, pc + 1});
    ScopedWorkers workers(engine, plan.modules.front());
    allowed.push_back({ScopedWorkers::return_trap, ScopedWorkers::return_trap + 1});
    constexpr auto growth_stub = callbacks + 0x100;
    constexpr auto growth_stop = ScopedGrowth::stop(growth_stub);
    ScopedGrowth::install(engine, growth_stub);
    allowed.push_back({growth_stop, growth_stop + 1});
    struct Growth {
        ScopedGrowth link;
        ScopedContextOp op;
        std::string nid;
        bool fallback{};
        uint64_t caller{};
    };
    std::unordered_map<unsigned, Growth> growing;
    const auto main_thread = engine.create(startup.entry);
    const std::array threads{main_thread};
    // Startup can generate sample buffers with tens of millions of scalar
    // imports while workers run. Keep the independent wall-clock deadline.
    ScopedFlipDeadline flip_deadline;
    const auto deadline = std::chrono::steady_clock::now() + ScopedFlipDeadline::interval;
    Session session(engine, threads, 100000, 100'000'000, deadline);
    std::stop_source shader_stop;
    std::optional<ScopedShaderRequests> requests;
    if (options.shader_requests) {
        gpu::create_shader_requests(options.shader_requests);
        requests.emplace(ScopedShaderRequests{options.shader_requests,shader_stop.get_token(),deadline,counter});
    }
    // Session::dispatch can execute many budget slices between services.
    std::atomic_bool closed{};
    std::jthread cancel([&](std::stop_token stop) {
        while (!stop.stop_requested() && !interrupted && !(window && window->closed))
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (interrupted || (window && window->closed)) {
            closed = true;
            shader_stop.request_stop();
            engine.cancel();
        }
    });
    const auto& image = plan.modules.front();
    ScopedSchedule schedule(session, kernel, {main_thread, scoped_fs, top - scoped_stack_size, top, false},
                            initial, scoped_errno_address);
    // Retain only the busiest caller in the last completed 4096-call
    // window. This bounds diagnostic storage regardless of session length.
    std::unordered_map<uint64_t, unsigned> recent;
    unsigned dispatch_window = 0;
    std::optional<Event> pending;
    bool initialized = false;
    // VBlank derives its phase from Counter. Keep unrelated wall-clock
    // sleeps, POSIX timeouts, and the host cancellation deadline independent.
    if (requests) requests->defer_counter_waits = [&](auto begin, auto end) {
        schedule.defer_counter_waits(begin, end, [&](uint64_t pc) {
            return video.handles(pc, scoped_video_nids[4]);
        });
    };
    // Only the loader and immutable callback targets are rebuilt. All mutable
    // scoped providers live here, including the state behind file_stat.
    ScopedRegisterHistory history(options.shader_store || options.observe, true, options.observe != 0);
    const auto owned_shader = [&](uint64_t at, uint64_t bytes, bool code) {
        return owns_shader_range(engine,mappings,heap,plan,at,bytes,code) ||
               (shaders.owns_fused(at,bytes,code) && engine.gpu_readable(at,bytes));
    };
    std::optional<ScopedVolumeJob> waiting;
    auto state = [&](checkpoint::Archive& ar) {
        engine.checkpoint_state(ar);
        ar.resume_clock();
        if (!ar.loading()) schedule.save_queue_wait(pending);
        ar(progress, pending, initialized, workers, schedule, recent, dispatch_window,
           cxx, vm, direct, mappings, video, audio, ajm, pad, users, web, network, media, json_values, crt, system_extra, offline, additional, resolver, np, intent, json,
           manager, updates, modules, optional, trophy, uds, peripherals, guest_dialogs, av, agc, shaders, system, dialogs,
           posix, flags, queue_registers, attrs, app, playgo, random, counter, kernel, files, queues, apr, heap, libc);
        if (ar.loading()) schedule.restore_queue_waits(pending, equeue_wait_trap);
        history.checkpoint(ar, options.shader_store != nullptr, progress.serials[0],
                           progress.retired_submissions, waiting.has_value(), [&] {
            if (options.gpu_directory)
                throw std::runtime_error("checkpoint_pending_compute_stream");
            auto saved = ar.loading() ? ScopedPendingCompute{} : waiting->snapshot();
            saved.checkpoint(ar, submit_acb_trap, progress.serials);
            // Rebind against the paused engine and registry on both save and load.
            auto packet = saved.capture;
            packet.resources.clear();
            ScopedVolumeJob rebuilt(engine,mappings,shaders,std::move(packet),saved.descriptor,owned_shader);
            rebuilt.verify_checkpoint(engine,mappings,saved);
            if (ar.loading()) waiting.emplace(std::move(rebuilt));
        });
        if (history.depth_fill && !mappings.covers_virtual(history.depth_fill->address,history.depth_fill->bytes))
            throw std::runtime_error("checkpoint_depth_fill_mapping");
        if (!scoped_queue_totals(progress.serials, progress.retired_submissions,
                                 progress.suspend_points, waiting.has_value()))
            throw std::runtime_error("checkpoint_invalid_queue_totals");
        if (ar.loading() && waiting && progress.guest_queue == waiting->queue())
            progress.submission = "compute_wait";
    };
    auto transfer = [&](bool load) {
        if (!load && waiting && !options.shader_store) throw std::runtime_error("checkpoint_pending_compute");
        if (!load && !growing.empty()) throw std::runtime_error("checkpoint_pending_agc_growth");
        auto start = std::chrono::steady_clock::now();
        checkpoint::Archive archive(options.extended_mappings);
        auto compact = [](const char* path) {
            return path && std::string_view(path).ends_with(".ps5z");
        };
        if (load) {
            if (compact(options.load)) archive.load_compact(options.load, identity, state);
            else archive.load(options.load, identity, state);
        } else if (compact(options.save)) {
            archive.save_compact(options.save, identity, state);
        } else {
            const bool cloned = archive.save(options.save, identity, state,
                                             compact(options.load) ? nullptr : options.load);
            std::cerr << "checkpoint_clone=" << cloned << '\n';
        }
        std::cerr << (load ? "checkpoint_load_ms=" : "checkpoint_save_ms=")
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - start).count()
                  << " calls=" << progress.calls << " events=" << progress.events << '\n';
    };
    if (options.load) {
        transfer(true);
        if (options.restored_display) {
            // Inspect the restored allocation before a pending event or compute
            // job can change it. No new flip has occurred in this invocation.
            const auto ppm = read_scoped_flip(engine, mappings, video, gpu::DisplayCapture::snapshot);
            gpu::save_capture(options.restored_display, ppm);
            progress.saved = true;
            return;
        }
        if ((options.calls && options.calls < progress.calls) ||
            (options.submissions && options.submissions < progress.retired_submissions) ||
            (options.before_event && options.before_event <= progress.events))
            throw std::runtime_error("checkpoint_trigger_passed");
    }
    if (input) pad.bind(std::move(input));
    services::Pad::Delivery delivery;
    auto* monitor = options.observe_pad || options.capture_after_pad_poll ? &delivery : nullptr;
    const auto clock_ticks = [&] {
        const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
        const auto tick = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 10);
        if (progress.stream) progress.stream->clock(tick);
        return tick;
    };
    auto advance_volume = [&](const ScopedVolumeJob& job, bool resume) {
        const bool done = job.execute(engine,mappings,vm,shaders,video,
            owned_shader,clock_ticks,resume,&history.depth_fill);
        progress.retired_releases += (resume ? 0 : 2) + (done ? 4 : 0);
        if (done) {
            ++progress.retired_waits;
            ++progress.retired_acquires;
        }
        progress.submission = done ? "compute" : "compute_wait";
        return done;
    };
    auto resume_compute = [&] {
        if (!waiting || !waiting->ready(engine,mappings)) return false;
        if (progress.stream) progress.stream->resume();
        advance_volume(*waiting,true);
        waiting.reset();
        ++progress.retired_submissions;
        if (progress.stream) progress.stream->retire();
        return true;
    };
    uint32_t window_sequence = 0;
    auto& varied_flip = progress.varied_flip;
    if (options.gpu_directory) progress.stream.emplace(options.gpu_directory);
    while (!interrupted && !closed) {
        // Sample only at a resumable dispatch boundary. Never interrupt a
        // provider or convert a watchdog failure into a successful save.
        const bool near_limit = options.before_deadline && growing.empty() &&
            (!waiting || (options.shader_store && !options.gpu_directory)) &&
            options.deadline_due(std::chrono::steady_clock::now(), session.current_deadline());
        if (options.save && !options.failure && (near_limit || varied_flip ||
            options.shared_flip_due(progress.shared_indexed_flips_this_run) ||
            (options.calls && progress.calls == options.calls) ||
            (options.exports && progress.retired_exports_this_run == options.exports) ||
            (options.submissions && progress.retired_submissions == options.submissions) ||
            (options.initialized && initialized) || options.before_event == progress.events + 1)) {
            if (options.expected_prefix && options.expected_prefix != progress.prefix)
                throw std::runtime_error("checkpoint_replay_diverged");
            transfer(false);
            if (near_limit) std::cerr << "checkpoint_before_deadline=1\n";
            return;
        }
        if (resume_compute()) continue;
        if (options.enabled()) {
            progress.previous_prefix = progress.prefix;
            ++progress.events;
        }
        bool presented = false, shared_flip = false;
        auto event = pending ? std::move(*pending) : schedule.next(
            allowed, window ? &closed : &interrupted, &queues, equeue_wait_trap);
        pending.reset();
        // Guest CPU instructions may signal the label on the way to this
        // trap. Keep the trap pending until retirement and checkpointing.
        if (resume_compute()) {
            if (options.enabled()) --progress.events;
            pending = std::move(event);
            continue;
        }
        if (!options.nid.empty() && event.exit.reason == cpu::Reason::service) {
            auto it = startup.targets.find(event.exit.trap_pc);
            if (it != startup.targets.end() && it->second->symbol.starts_with(options.nid)) {
                --progress.events;
                pending = std::move(event);
                transfer(false);
                return;
            }
        }
        if (options.failure || options.expected_prefix)
            progress.prefix = (progress.prefix ^ event.exit.trap_pc ^ (uint64_t(event.thread) << 48)
                               ^ event.exit.state.rsp) * 1099511628211ull;
        if (options.observe && progress.calls >= options.observe) {
            ++progress.observed;
            progress.sequence.scalar(event.thread);
            progress.sequence.scalar(event.exit.trap_pc);
            progress.sequence.scalar(event.exit.state.rip);
        }
        const auto thread = event.thread;
        const auto& exit = event.exit;
        const auto& regs = exit.state;
        const auto pc = exit.trap_pc;
        progress.pc = regs.rip;
        progress.trap = pc;
        progress.caller = 0;
        progress.nid.clear();
        progress.fault = exit.fault_address.value_or(0);
        if (exit.reason != cpu::Reason::service) throw std::runtime_error(exit.detail);
        auto& context = schedule.select(event);
        auto& bridge = context.bridge;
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
        if (pc == growth_stop) {
            const auto pending = growing.find(thread);
            check(pending != growing.end(), "unsolicited_agc_growth_return");
            progress.nid = pending->second.nid;
            pending->second.link.finish(engine.memory(), regs);
            const auto result = advance_context(pending->second, true);
            if (!result) continue;
            std::array<uint8_t, 8> link{};
            check(engine.memory().read(regs.rsp, link) == cpu::CopyResult::ok &&
                  std::bit_cast<uint64_t>(link) == pending->second.caller, "changed_scoped_return");
            if (pending->second.fallback) ++progress.fallback_calls;
            if (pending->second.nid == scratch_release_nid) ++progress.release_packets;
            growing.erase(pending);
            engine.set_rax(thread, result);
            schedule.wake();
            if (thread != main_thread) ++progress.worker_calls;
            ++progress.calls;
            continue;
        }
        if (pc == ScopedWorkers::return_trap) {
            check(!growing.contains(thread), "unfinished_agc_growth");
            check(thread != main_thread && regs.rsp == context.worker.top, "invalid_worker_return");
            schedule.finish(thread, regs.rax);
            ++progress.workers_exited;
            continue;
        }
        check(pc != callbacks && pc != callbacks + 1, "scoped_exit");
        check(pc != json_pure_virtual, "json_allocator_pure_virtual");
        check(!objects.traps().contains(pc), "unsupported_virtual_call");
        if (bridge.finish(pc, regs, engine.memory())) {
            if (init_trap && pc == init_trap + 14) {
                cxx.complete_initializer(process.initialize);
                initialized = true;
            }
            continue;
        }
        const auto& b = *startup.targets.at(pc);
        progress.nid = b.symbol.substr(0, 11);
        std::array<uint8_t, 8> bytes{};
        check(regs.rsp >= context.worker.bottom && regs.rsp <= context.worker.top - 8 &&
              engine.memory().read(regs.rsp, bytes) == cpu::CopyResult::ok, "invalid_scoped_stack");
        progress.caller = std::bit_cast<uint64_t>(bytes);
        schedule.validate(progress.caller);
        ++recent[progress.caller];
        if (++dispatch_window == 4096) {
            const auto top_site = std::max_element(recent.begin(), recent.end(),
                [](auto a, auto b) { return a.second < b.second || (a.second == b.second && a.first > b.first); });
            progress.busiest_return = top_site->first;
            progress.busiest_count = top_site->second;
            progress.window_end += dispatch_window;
            dispatch_window = 0;
            recent.clear();
        }
        const bool worker_tail = thread != main_thread && !bridge.active() &&
            regs.rsp == context.worker.top - 8 && progress.caller == ScopedWorkers::return_trap;
        const bool growth_tail = !growing.empty() && growing.contains(thread) &&
            growing.at(thread).link.accepts(regs, progress.caller);
        check(growth_tail || worker_tail || bridge.accepts_tail(regs, progress.caller) || (bridge.accepts_nested_call(regs) &&
              std::ranges::any_of(image.module.segments, [&](const auto& s) {
            return (s.flags & 3) == 1 && progress.caller >= image.bias + s.vaddr &&
                   progress.caller - image.bias - s.vaddr < s.filesz;
        })), "invalid_scoped_return");
        check(!b.deferred, "unresolved_call");
        // prepare_scoped_entry qualified the immutable catalog and binding.
        // Recheck mutable guest state before each provider has side effects.
        auto live_slot = [&](const loader::Binding& slot) {
            return slot.value == pc && slot.selected && slot.selected->address == pc &&
                   slot.symbol == b.symbol && slot.required.module == b.required.module &&
                   engine.memory().read(slot.target, bytes) == cpu::CopyResult::ok &&
                   std::bit_cast<uint64_t>(bytes) == pc;
        };
        // A PLT reference and an eager function pointer may share one trap.
        check(live_slot(b) || std::ranges::any_of(plan.bindings, live_slot), "invalid_scoped_call");
        const auto& nid = progress.nid;
        if (!progress.calls)
            check(b.required.module == "libc.prx" && nid == "bzQExy189ZI" &&
                  progress.caller == startup.entry.rip + 25 &&
                  (pc == init_trap || services::init_env(engine.memory(), regs, b.target, progress.caller)),
                  "invalid_scoped_init_env");
        if (bridge.installed(pc)) {
            if (pc == init_trap)
                check(!progress.calls && cxx.begin_initializer(engine.memory()) == process.initialize &&
                      cxx.allocator_callbacks() == process.allocator, "invalid_scoped_heap_initializer");
            bridge.enter(pc, regs, progress.caller);
            ++progress.calls;
            continue;
        }
        uint64_t value;
        try {
            const bool compute = pc == submit_acb_trap && nid == submit_acb_nid;
            const bool agr = nid == submit_agr_nid && b.required.module == "libSceAgcDriver.prx";
            if (agr) checked_fallback_offer(pc, b);
            if (b.required.module == "libSceAgcDriver.prx" && (nid == submit_dcb_nid || compute || agr)) {
                progress.submission = "rejected";
                // Every queue submission consumes the pending handoff, even
                // when it takes another path or schedules asynchronous work.
                const auto previous_fill = std::exchange(history.depth_fill,std::nullopt);
                progress.guest_queue = compute ? uint32_t(regs.rdi) : 0;
                if (waiting && waiting->queue() == progress.guest_queue)
                    throw std::runtime_error("pending_compute_fifo");
                progress.first_opcode = 0;
                progress.command_words = 0;
                auto capture = compute ? scoped_submit_acb(engine, mappings, b, pc, progress.caller, regs)
                                       : agr ? scoped_submit_packet<false, true>(engine, mappings, b, pc, progress.caller, regs)
                                       : scoped_submit(engine, mappings, b, pc, progress.caller, regs);
                progress.first_opcode = (capture.commands.words.front() >> 8) & 0xff;
                auto& serial = progress.serials.at(progress.guest_queue);
                capture.sequence = serial + 1;
                progress.submission = "captured";
                progress.command_words = capture.commands.words.size();
                if (options.observe && progress.calls >= options.observe) {
                    ++progress.buffers;
                    progress.commands.scalar(progress.guest_queue);
                    progress.commands.scalar(progress.command_words);
                    progress.commands.add(capture.commands.words.data(), progress.command_words * sizeof(uint32_t));
                }
                if (!compute) history.submit(engine, mappings, shaders, capture);
                if (progress.stream) progress.stream->submit(engine, mappings, shaders, capture, video.registration(1), video.fresh_graphics());
                if (progress.capture_path) {
                    std::vector<ScopedDispatchState> states;
                    try {
                        capture_scoped_state(engine, mappings, shaders, compute ? regs.rsi : regs.rdi, capture,
                            owned_shader, &states);
                        std::cerr << "scoped_capture_resources=" << capture.resources.size() << '\n';
                    } catch (const gpu::Error& e) {
                        std::cerr << "scoped_capture_state=" << e.reason << '\n';
                    } catch (const std::runtime_error& e) {
                        std::cerr << "scoped_capture_state=" << e.what() << '\n';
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
                const auto descriptor = compute ? regs.rsi : regs.rdi;
                const auto& words = capture.commands.words;
                bool release_only = words.size() % 8 == 0;
                for (size_t i = 0; release_only && i < words.size(); i += 8)
                    release_only = words[i] == 0xc0064900;
                if (release_only && words.size() >= 8 && words[words.size() - 6] == 0x42000000u)
                    release_only = false; // terminal interrupt requires graphics event delivery
                gpu::IndexedPresentation display_request;
                bool deferred = false, blank = false;
                if (compute && matches_scoped_volume(capture)) {
                    if (waiting) throw std::runtime_error("pending_compute_limit");
                    ScopedVolumeJob job(engine,mappings,shaders,std::move(capture),descriptor,
                        owned_shader);
                    if (!advance_volume(job,false)) {
                        waiting.emplace(std::move(job));
                        if (progress.stream) progress.stream->defer();
                        deferred = true;
                    }
                } else if (release_only) {
                    progress.retired_releases += execute_scoped_releases(engine, mappings, capture, clock_ticks, descriptor);
                    progress.submission = "release_only";
                } else if ((compute || !video.fresh_graphics()) && ScopedQueueRegisters::matches(capture)) {
                    progress.retired_releases += queue_registers.execute(
                        engine, mappings, capture, clock_ticks, descriptor);
                    progress.submission = "registers_and_releases";
                } else {
                    ScopedSyncResult result;
                    bool graphics = false;
                    try {
                        result = execute_scoped_sync(engine, mappings, capture, clock_ticks,
                                                     descriptor, video.blank_handle());
                    } catch (const std::runtime_error& e) {
                        if (compute || std::string_view(e.what()) != "unsupported_scoped_submission") throw;
                        if (!video.fresh_graphics() && matches_scoped_register_sync(capture)) {
                            result = execute_scoped_register_sync(engine, mappings, capture, queue_registers,
                                                                  descriptor, clock_ticks);
                        } else if (!video.fresh_graphics() && matches_scoped_copy(capture)) {
                            graphics = true;
                            result = execute_scoped_copy(engine, mappings, shaders, queue_registers,
                                capture, descriptor, clock_ticks, owned_shader);
                        } else if (!video.fresh_graphics()) {
                            graphics = true;
                            std::optional<ScopedSyncResult> shared;
                            if (options.shader_store && (offscreen_indexed(words) || direct_indexed_display(words) ||
                                                         preclear_indexed_display(words)))
                                shared = execute_scoped_indexed_stream(engine, mappings, shaders, video, queue_registers,
                                    capture, descriptor, clock_ticks, owned_shader, vm, history, options.shader_store,
                                    [&] { return counter.read(); }, presented, options.varied ? &varied_flip : nullptr,
                                    window ? &display_request : nullptr, options.gpu_directory,
                                    requests ? &*requests : nullptr,
                                    waiting ? std::nullopt : previous_fill);
                            if (shared) result = *shared;
                            else {
                                result = execute_scoped_indexed(engine, mappings, shaders, video, queue_registers,
                                    capture, descriptor, clock_ticks, owned_shader, [&] { return counter.read(); },
                                    options.varied ? &varied_flip : nullptr, vm, window ? &display_request : nullptr);
                                presented = true;
                            }
                            if (presented) {
                                ++progress.indexed_flips;
                                if (shared) {
                                    shared_flip = true;
                                    ++progress.shared_indexed_flips_this_run;
                                    if (direct_indexed_display(words)) ++progress.direct_indexed_flips_this_run;
                                } else ++progress.specialized_indexed_flips_this_run;
                            }
                        } else {
                            const auto units = plan_scoped_graphics(words, capture.commands.address);
                            std::vector<ScopedDispatchState> states;
                            capture_scoped_state(engine, mappings, shaders, descriptor, capture,
                                owned_shader, &states);
                            ScopedWriteSet journal(engine, mappings, capture, descriptor);
                            const auto pending_flip = stage_scoped_graphics(capture, units, states, journal, clock_ticks);
                            video.validate_first_flip(engine, mappings, pending_flip.handle, pending_flip.index);
                            const auto ticks = counter.read();
                            journal.commit();
                            video.retire_validated_flip(pending_flip.index, pending_flip.argument, ticks);
                            result = pending_flip.sync;
                            graphics = true;
                        }
                    }
                    if (result.blank_flip) { video.retire_blank(counter.read()); blank = true; }
                    progress.retired_releases += result.releases;
                    progress.retired_dma += result.dma;
                    progress.retired_waits += result.waits;
                    progress.retired_acquires += result.acquires;
                    if (result.interrupt) {
                        queues.trigger_graphics(progress.guest_queue, 0);
                        schedule.notify_queues(queues);
                    }
                    progress.submission = graphics ? "graphics" : "synchronization";
                }
                ++serial;
                if (compute || agr) ++progress.fallback_calls;
                if (!deferred) {
                    ++progress.retired_submissions;
                    if (!compute) history.retire();
                    if (requests) {
                        progress.retired_exports_this_run = requests->completed;
                        const auto pause = requests->take_pause();
                        if (pause > std::chrono::nanoseconds::zero()) {
                            requests->deadline = flip_deadline.after_retirement(options,window && !window->closed,
                                session.current_deadline(),std::chrono::steady_clock::now(),pause);
                            session.account_scoped_host_pause(requests->deadline);
                        }
                    }
                    if (progress.stream) progress.stream->retire();
                    // A texture alone cannot authorize presentation. Both execution
                    // paths have now committed guest writes and retired the flip.
                    if (presented) {
                        const auto next = flip_deadline.after_flip(options,
                            window && !window->closed && display_request.texture,
                            delivery.ordinal,session.current_deadline(),std::chrono::steady_clock::now());
                        session.begin_scoped_flip_interval(next);
                        if (requests) requests->deadline = next;
                    }
                    if (window && display_request.texture)
                        window->present({{},0,display_request.width,display_request.height,
                                         std::move(display_request.texture),false,delivery.ordinal,
                                         options.observe_pad && presented ? progress.indexed_flips : 0,shared_flip},
                                        ++window_sequence,0,0);
                    else if (window && blank && window_sequence)
                        window->present({.blank=true},++window_sequence,0,0);
                }
                value = 0;
            } else if (pc >= web_model_end && pc < extended_end) {
                const auto& ext = extended_import(pc, b.required.module.value_or(""), nid);
                if (ext.gate) check(np.supports(ext.gate) ? np.count(ext.gate) != 0 : modules.loaded(ext.gate),
                                    "extended_module_not_loaded");
                auto& memory = engine.memory();
                switch (ext.service) {
                case ExtendedService::shader_fusion:
                    check(agc.initialized(), "invalid_agc_setup");
                    value = fuse_scoped_shader(engine,shaders,regs,owned_shader);
                    if (!value) ++progress.shader_calls;
                    break;
                case ExtendedService::network:
                    if (nid == services::network_posix_nids[3] && files.owns_fd(uint32_t(regs.rdi)))
                        value = files.dispatch(services::fallback_file_nids[4], memory, regs);
                    else value = network.dispatch(nid, memory, regs, context.error_slot, web);
                    break;
                case ExtendedService::media:
                    if (nid == services::media_savedialog_nids[1]) {
                        value = dialogs.save(nid, modules.loaded(services::ScopedDialogs::save_module_id));
                        break;
                    }
                    value = media.dispatch(nid, memory, regs, intent.is_initialized(),
                                           ajm.valid_context(uint32_t(regs.rdi)), offline.extra_save.is_initialized());
                    break;
                case ExtendedService::json:
                    check(np.json_loaded(), "json_module_not_loaded");
                    value = json_values.dispatch(nid, memory, regs, heap);
                    break;
                case ExtendedService::fiber:
                    value = services::scoped_fiber(nid, memory, regs);
                    break;
                case ExtendedService::kernel:
                    value = system_extra.dispatch(nid, memory, regs,
                        [&](uint32_t fd, uint64_t address, uint64_t size, uint64_t offset) {
                            return files.dispatch(services::fallback_file_nids[2], memory,
                                {.rdi=fd, .rsi=address, .rdx=size, .rcx=offset});
                        }, [&](const auto& args) { return direct.allocate_range(memory,args); }, map_direct);
                    break;
                case ExtendedService::libc: {
                    const auto& ids = services::libc_runtime_nids;
                    value = regs.rax;
                    if (nid == ids[0]) {
                        const auto [x,y] = engine.scalar_args(thread);
                        engine.set_scalar_result(thread, crt.scaled_sinh(x,y));
                    } else if (nid == ids[20] || nid == ids[30])
                        engine.set_double_result(thread, crt.number(memory,regs,nid == ids[30]));
                    else if (nid == ids[28]) crt.trig(memory,regs,engine.double_arg(thread));
                    else value = crt.dispatch(nid,memory,regs,heap,stdout_address,files.owns_stream(regs.rdi));
                    break;
                }
                }
            } else if (pc == user_trap + 226 && b.required.module == "libSceAgc.prx" &&
                       nid == agc_suspend_point_nid) {
                // AnyPS5 7251c7a8 Driver/Queues/Submission.cpp:1131. A suspend
                // boundary consumes a queue serial. All prior scoped work has
                // retired synchronously, so no worker wait or interrupt is due.
                check(agc.initialized(), "invalid_agc_setup");
                history.depth_fill.reset();
                ++progress.serials[0];
                if (progress.stream) progress.stream->suspend(progress.serials[0]);
                ++progress.suspend_points;
                value = 0;
            } else if (const auto idx = services::progression_index(b, pc);
                       idx && services::progression_imports[*idx].group != services::ProviderGroup::basic) {
                const auto& entry = services::progression_imports[*idx];
                if (entry.group == services::ProviderGroup::agc) {
                    check(agc.initialized(), "invalid_agc_setup");
                    for (const auto& [id, pending] : growing)
                        check(id == thread || pending.op.dcb != regs.rdi, "concurrent_agc_growth");
                }
                value = additional.call(entry, engine, thread, regs, !video.validate_wait_vblank(regs.rsi),
                                        intent, offline.extra_save, false, dialogs.save_initialized(), stdout_address);
            } else if (b.required.module == "libc.prx" && nid == services::sinf_nid &&
                primary_scalar(engine, thread, pc, nid, regs))
                value = regs.rax;
            else if (pc == intent_trap && b.required.module == "libSceNpGameIntent.prx" &&
                     nid == services::game_intent_nid)
                value = intent.initialize(engine.memory(), regs.rdi);
            else if (b.required.module == "libSceGameUpdate.prx")
                value = updates.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceNpManager.prx")
                value = manager.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceSysmodule.prx" && nid == ScopedUpdateModule::query_nid) {
                const bool loaded = regs.rdi == ScopedUpdateModule::id ? updates.count != 0 :
                                    np.supports(regs.rdi) ? np.count(regs.rdi) != 0 :
                                    regs.rdi == services::uds_module_id ? uds.loaded() : modules.loaded(regs.rdi);
                value = loaded ? 0 : 0x805a1001;
            } else if (b.required.module == "libSceSysmodule.prx" && nid == ScopedUpdateModule::unload_nid) {
                if (regs.rdi == ScopedUpdateModule::id) value = updates.unload(regs.rdi);
                else if (regs.rdi == services::uds_module_id) value = uds.unload();
                else if (np.supports(regs.rdi)) {
                    value = np.unload(regs.rdi, !json_values.empty());
                    if (!value && !np.count(regs.rdi)) {
                        if (regs.rdi == 0xe7) json = {};
                        if (regs.rdi == 0x9d) media.reset(0x9d);
                    }
                }
                else {
                    value = modules.unload(regs.rdi);
                    if (!value && !modules.loaded(regs.rdi)) {
                        optional.reset(regs.rdi);
                        media.reset(uint32_t(regs.rdi));
                        if (regs.rdi == services::ScopedDialogs::save_module_id) dialogs.reset_save();
                        peripherals.reset(regs.rdi);
                        if (regs.rdi == 0xa5) av.reset();
                        guest_dialogs.reset(uint32_t(regs.rdi));
                        if (regs.rdi == 0x110) trophy = {};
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
                value = json.dispatch(nid, engine.memory(), regs, json_allocator_vptr);
            } else if (b.required.module == "libSceNpCppWebApi.prx" && std::ranges::count(services::scoped_np_nids, nid))
                value = np.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceShare.prx" && std::ranges::count(services::scoped_share_nids, nid))
                value = offline.share(nid);
            else if (b.required.module == "libSceSaveData.native.prx" && nid == services::save_mount_nid)
                value = offline.mount(engine.memory(), regs);
            else if (b.required.module == "libSceSaveData.native.prx" && std::ranges::count(services::scoped_save_nids, nid))
                value = offline.save(nid);
            else if (b.required.module == "libSceNpUniversalDataSystem.prx")
                value = uds.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceAvPlayer.native.prx") {
                check(modules.loaded(0xa5), "av_module_not_loaded");
                value = av.dispatch(nid, engine.memory(), regs);
            }
            else if (b.required.module == "libSceImeDialog.prx" || b.required.module == "libSceNpCommerce.prx" ||
                     b.required.module == "libScePlayerInvitationDialog.prx") {
                const auto id = b.required.module == "libSceImeDialog.prx" ? 0x96 :
                                b.required.module == "libSceNpCommerce.prx" ? 0xa8 : 0x10d;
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
            else if (b.required.module == "libScePad.prx") {
                const auto before = delivery;
                value = pad.dispatch(nid, engine.memory(), regs, monitor);
                if (options.observe_pad && before.ordinal != delivery.ordinal) {
                    const bool edge = window && (before.directions != delivery.directions ||
                                                 before.confirm != delivery.confirm || before.cancel != delivery.cancel);
                    if (edge || delivery.ordinal <= Checkpoints::max_pad_polls) {
                        // Publish one record atomically with respect to Metal callbacks.
                        std::ostringstream line;
                        options.report_pad_delivery(line, before.ordinal, delivery, progress.indexed_flips, edge);
                        std::fputs(line.str().c_str(),stderr);
                    }
                }
            } else if (b.required.module == "libSceUserService.prx" && std::ranges::count(services::scoped_user_nids, nid))
                value = users.dispatch(nid, engine.memory(), regs);
            else if (pc == user_trap + 64 && b.required.module == "libkernel.prx" && nid == services::mprotect_nid)
                value = scoped_detail::protect_image(engine, plan, regs);
            else if (const auto query = services::agc_size_query(b, pc))
                value = services::agc_size(*query, regs);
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
                auto record_op = [&](ScopedContextOp op, bool fallback) {
                    Growth work{};
                    work.caller = progress.caller;
                    work.nid = nid;
                    work.fallback = fallback;
                    work.op = std::move(op);
                    value = growing.contains(thread) ? work.op.record_in_callback(engine)
                                                     : advance_context(work, false);
                    if (!value) growing.emplace(thread, std::move(work));
                    return value != 0;
                };
                auto record = [&](const ScopedContextWords& words, bool fallback = false, uint32_t header = 0) {
                    ScopedContextOp op;
                    if (header) op.begin_range(engine, regs, stack, header);
                    else op.begin(regs.rdi, words);
                    return record_op(std::move(op), fallback);
                };
                auto record_packet = [&](std::vector<uint32_t> words) {
                    ScopedContextOp op;
                    op.begin_packet(regs, stack, {std::move(words)});
                    return record_op(std::move(op), false);
                };
                if (pc >= fallback_base && pc < fallback_end) {
                    const auto& offer = checked_fallback_offer(pc, b);
                    if (offer.nid == scoped_dma_nids[0]) value = scoped_dma_data(engine, regs, stack);
                    else if (offer.nid == scoped_dma_nids[1]) value = scoped_patch_dma_dst(engine, regs);
                    else if (offer.nid == scoped_dma_nids[2]) value = scoped_patch_dma_src(engine, regs);
                    else if (offer.nid == acb_acquire_nid) {
                        value = scoped_acb_acquire(engine, regs, stack);
                        ++progress.acquire_packets;
                    } else if (offer.nid == acb_write_nid) value = scoped_acb_write(engine, regs, stack);
                    else if (offer.nid == acb_dma_nid) value = scoped_acb_dma(engine, regs, stack);
                    else if (offer.nid == acb_wait_nid) value = scoped_acb_wait(engine, regs, stack);
                    else if (std::ranges::count(scoped_index_nids, nid)) value = scoped_index(engine, nid, regs, stack);
                    else if (nid == scoped_register_nids[2]) {
                        if (!record({}, true, 0xc0007900u)) continue;
                    } else if (std::ranges::count(std::span(scoped_register_nids).subspan(1), nid)) value = scoped_registers(engine, nid, regs, stack);
                    else if (std::ranges::count(scoped_copy_nids, nid)) value = scoped_copy(engine, nid, regs, stack);
                    else if (std::ranges::count(scoped_flow_nids, nid)) value = scoped_flow(engine, nid, regs, stack);
                    else if (std::ranges::count(scoped_agc_atomic_nids, nid)) value = scoped_agc_atomic(engine, nid, regs, stack);
                    else if (std::ranges::count(scoped_info_nids, nid)) value = scoped_info(engine, nid, regs, stack);
                    else if (std::ranges::count(scoped_interp_nids, nid)) value = scoped_interp(engine, nid, regs, stack);
                    else if (std::ranges::count(scoped_target_nids, nid)) value = scoped_targets(engine, nid, regs, stack);
                    else if (nid == scoped_prim_nids[1]) value = scoped_prim(engine, nid, regs, stack);
                    else if (nid == acb_flip_nid) value = video.record_flip(engine, regs, stack);
                    else if (offer.nid == context_state_nid) {
                        if (!record(scoped_context_words(uint32_t(regs.rsi)), true)) continue;
                    } else if (offer.nid == instances_nid) {
                        if (!record(scoped_fixed_words(nid, regs).value(), true)) continue;
                    }
                    else throw std::runtime_error("unsupported_scoped_service");
                    ++progress.fallback_calls;
                } else if (const auto operation = scoped_record_operation(pc, nid)) {
                    if (const auto words = scoped_fixed_words(nid, regs)) {
                        if (!record(*words)) continue;
                    } else value = operation(engine, regs);
                } else if (pc == user_trap + 218 && nid == compute_list_nid)
                    value = scoped_sh_pairs(engine, regs);
                else if (pc == user_trap + 170 && nid == prim_nid)
                    value = scoped_prim(engine, nid, regs, stack);
                else if (pc == user_trap + 180 && nid == sh_direct_nid) {
                    if (!record({}, false, 0xc0007600u)) continue;
                } else if (pc == user_trap + 156 && nid == set_flip_nid)
                    value = video.record_flip(engine, regs, stack);
                else if (pc == user_trap + 224 && nid == wait_safe_nid)
                    value = video.record_wait(engine, regs);
                else if (pc == user_trap + 182 && nid == payload_nid)
                    value = scoped_payload(engine, regs);
                else if (pc == user_trap + 198 && nid == event_write_nid) {
                    if (!record(scoped_event_words(regs))) continue;
                } else if (pc == user_trap + 200 && nid == scratch_nop_nid) {
                    if (!record_packet(scoped_nop_words(regs))) continue;
                } else if (pc == user_trap + 202 && nid == scratch_write_nid) {
                    if (!record_packet(scoped_detail::write_data_packet(engine, regs, stack, false))) continue;
                } else if (pc == user_trap + 204 && nid == scratch_release_nid) {
                    const auto words = scoped_release_words(engine, regs, stack);
                    if (!record_packet({words.begin(), words.end()})) continue;
                    ++progress.release_packets;
                } else if (pc == user_trap + 206 && nid == scratch_wait_nid) {
                    auto words = scoped_wait_words(engine, regs, stack);
                    if (words.empty()) value = 0;
                    else if (!record_packet(std::move(words))) continue;
                } else if (pc == user_trap + 210 && nid == patch_wait_nid)
                    value = scoped_patch_wait(engine, regs);
                else if (pc == user_trap + 212 && nid == patch_release_nid)
                    value = scoped_patch_release(engine, regs);
                else if (pc == user_trap + 214 && nid == acquire_nid) {
                    value = agc_acquire_standalone(engine, regs);
                    ++progress.acquire_packets;
                } else throw std::runtime_error("unsupported_scoped_service");
            } else if (b.required.module && scoped_ajm_call(pc, *b.required.module, nid)) {
                value = ajm.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module && scoped_audio_call(pc, *b.required.module, nid)) {
                if (schedule.delay(event, progress.caller, audio.delay_us(nid, regs))) continue;
                value = audio.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libSceVideoOut.prx" && video.handles(pc, nid)) {
                value = video.dispatch(engine, mappings, nid, regs);
                if (!value && nid == scoped_video_nids[4]) {
                    // The virtual display runs at 60000/1001 Hz. Sleep this
                    // worker until the next tick, rechecking the port on wake.
                    constexpr auto period = services::Counter::frequency() * 1001;
                    const auto phase = (counter.read() % period) * 60000 % period;
                    constexpr auto scale = services::Counter::frequency() * 60000;
                    const auto us = ((period - phase) * 1000000 + scale - 1) / scale;
                    if (schedule.delay(event, progress.caller, uint32_t(us))) continue;
                }
            } else if (b.required.module == "libkernel.prx" &&
                       (nid == scoped_usleep_nid || nid == scoped_posix_usleep_nid)) {
                if (schedule.delay(event, progress.caller, uint32_t(regs.rdi))) continue;
                value = 0;
            } else if (b.required.module == "libkernel.prx" &&
                       std::ranges::count(services::scoped_event_flag_nids, nid)) {
                value = flags.dispatch(nid, engine.memory(), regs, regs.fs);
                if (!value && (nid == services::scoped_event_flag_nids[1] || nid == services::scoped_event_flag_nids[2]))
                    schedule.notify_sleepers([&](uint64_t fs) { return flags.ready(fs); });
            } else if (const auto worker_op = scoped_worker_operation(nid);
                       b.required.module == "libkernel.prx" && std::ranges::count(scoped_worker_nids, worker_op)) {
                if (worker_op == scoped_worker_nids[3]) {
                    check(thread != main_thread, "scoped_main_exit");
                    check(!growing.contains(thread), "unfinished_agc_growth");
                    schedule.finish(thread, regs.rdi);
                    ++progress.workers_exited;
                    ++progress.calls;
                    ++progress.worker_calls;
                    continue;
                }
                uint32_t error;
                if (worker_op == scoped_worker_nids[2])
                    error = schedule.join(engine.memory(), regs.fs, regs.rdi, regs.rsi);
                else {
                    ScopedWorkers::Worker child{};
                    uint64_t selected = 0;
                    error = workers.create(attrs, regs, worker_op == scoped_worker_nids[0], child,
                                           nid == services::thread_create_nid ? &selected : nullptr);
                    if (!error) {
                        schedule.start(child, initial, scoped_errno_address, selected);
                        ++progress.workers_started;
                    } else ++progress.worker_create_errors;
                }
                value = scoped_worker_result(nid, error);
            } else if (pc >= fallback_base && pc < fallback_end) {
                if (std::ranges::find(services::scoped_resolver_nids, nid) != services::scoped_resolver_nids.end()) {
                    checked_fallback_offer(pc, b);
                    value = resolver.dispatch(nid, engine.memory(), regs, context.error_slot);
                } else if (nid == scoped_setjmp_nid) {
                    checked_fallback_offer(pc, b);
                    value = scoped_setjmp(engine, thread, regs, progress.caller);
                } else value = fallback_dispatch(kernel, engine.memory(), pc, b, regs,
                    &files, &engine, thread, &random, stdout_address, &attrs, &apr, &queues, context.error_slot,
                    schedule.resuming_queue_timer());
                // Both AMPR completions and user events originate in the fallback providers.
                schedule.notify_queues(queues);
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
                value = file_stat.stat(engine.memory(), regs.rdi, regs.rsi, app.path());
            else if (b.required.module == "libkernel.prx" && nid == services::reserve_virtual_range_nid)
                value = vm.reserve(engine.memory(), regs.rdi, regs.rsi, uint32_t(regs.rdx), regs.rcx);
            else if (b.required.module == "libkernel.prx" && nid == services::munmap_nid)
                value = mappings.overlaps_virtual(regs.rdi, regs.rsi) ? 0x80020010u : vm.munmap(regs.rdi, regs.rsi);
            else if (b.required.module == "libkernel.prx" && pc == scoped_services + 0x414 && nid == scoped_query_nid)
                value = services::scoped_virtual_query(engine.memory(), regs, vm, mappings, direct);
            else if (b.required.module == "libkernel.prx" && nid == services::scoped_map_nid)
                value = map_direct(regs);
            else if (b.required.module == "libkernel.prx" && nid == services::scoped_batch_nid) {
                ++progress.batches;
                value = progress.batch_result = services::scoped_batch(engine, regs, map_direct);
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_direct_nids, nid)) {
                if (nid == services::scoped_direct_nids[2]) {
                    value = mappings.release_direct(engine, direct, regs.rdi, regs.rsi);
                    if (!value && history.depth_fill &&
                        !mappings.covers_virtual(history.depth_fill->address,history.depth_fill->bytes))
                        history.depth_fill.reset();
                    progress.mapped_bytes = mappings.mapped_bytes();
                } else value = direct.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libkernel.prx" &&
                       (std::ranges::count(services::scoped_posix_nids, nid) ||
                        std::ranges::count(services::scoped_pthread_nids, nid))) {
                const auto op = services::scoped_posix::operation(nid);
                const auto result = op == nid ? posix.dispatch_result(nid, engine.memory(), regs, regs.fs)
                                              : posix.dispatch_kernel_result(nid, engine.memory(), regs, regs.fs);
                if (!result) {
                    schedule.park(event, progress.caller);
                    continue;
                }
                value = *result;
                if (!value && (op == services::scoped_posix::cond_signal ||
                               op == services::scoped_posix::cond_broadcast))
                    schedule.notify_sleepers([&](uint64_t fs) { return posix.condition_signalled(fs); });
            } else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_cxx_nids, nid))
                value = cxx.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == services::memset_nid &&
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
            } else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_memory_nids, nid))
                value = services::scoped_memory(nid, heap, engine.memory(), regs);
            else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_wide_nids, nid))
                value = services::scoped_wide(nid, engine.memory(), regs);
            else if (pc == wcscpy_trap && b.required.module == "libc.prx" && nid == services::wcscpy_nid)
                value = services::fallback_libc(nid, engine.memory(), regs);
            else if (pc == swprintf_trap && b.required.module == "libc.prx" && nid == services::swprintf_nid)
                value = services::guest_swprintf(engine.memory(), regs);
            else if (pc == srand_trap && b.required.module == "libc.prx" && nid == services::srand_nid) {
                random.seed(uint32_t(regs.rdi));
                value = regs.rax;
            } else if (b.required.module == "libc.prx" && nid == services::rand_nid)
                value = random.next();
            else if (pc == user_trap + 126 && b.required.module == "libc.prx" && nid == services::qsort_nid)
                value = services::scoped_sort(engine.memory(),regs,[&](uint64_t target, std::span<uint8_t> code) {
                    if (target < image.bias) return false;
                    const auto at = target - image.bias;
                    // As in the profiled comparator, inspect immutable text
                    // through Engine. Guest data reads stay permission checked.
                    if (!std::ranges::any_of(image.module.segments,[&](const auto& s) {
                        return (s.flags & 3) == 1 && at >= s.vaddr && code.size() <= s.filesz &&
                               at - s.vaddr <= s.filesz - code.size();
                    })) return false;
                    engine.read(target,code);
                    return true;
                });
            else if (b.required.module == "libc.prx" && nid == services::strcmp_nid)
                value = services::guest_strcmp(engine.memory(), regs.rdi, regs.rsi);
            else if (b.required.module == "libc.prx" && nid == services::memcmp_nid)
                value = services::scoped_memcmp(engine.memory(), regs.rdi, regs.rsi, regs.rdx);
            else if (b.required.module == "libkernel.prx" && nid == services::counter_frequency_nid)
                value = counter.frequency();
            else if (b.required.module == "libkernel.prx" && nid == services::counter_nid)
                value = counter.read();
            else if (b.required.module == "libc.prx" && nid == services::scoped_vsnprintf_nid)
                value = services::scoped_vsnprintf(engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == services::scoped_printf_nid)
                value = services::scoped_printf(engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == "1D0H2KNjshE") {
                const auto [base, exponent] = engine.scalar_args(thread);
                engine.set_scalar_result(thread, services::scoped_powf(base, exponent));
                value = regs.rax;
            } else if (b.required.module == "libc.prx" && primary_scalar(engine, thread, pc, nid, regs))
                value = regs.rax;
            else if (b.required.module == "libSceSystemService.prx" && nid == services::hide_splash_nid)
                value = system.hide_splash();
            else if (b.required.module == "libSceSystemService.prx" && nid == services::system_status_nid)
                value = system.get(engine.memory(), regs.rdi);
            else if (b.required.module == "libSceSystemService.prx" && nid == services::system_param_nid) {
                value = scoped_system_param(engine.memory(), uint32_t(regs.rdi), regs.rsi);
            } else if (services::save_dialog_initialize_binding(b, pc) || services::save_dialog_update_binding(b, pc))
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
            } else if (std::ranges::any_of(scoped_calls, [&](auto c) { return c.pc == pc; }))
                value = dispatch_scoped(engine, libc, b, pc, regs, &files, &app, &playgo, &dialogs);
            else throw std::runtime_error("unsupported_scoped_service");
        } catch (const services::EqueueWait& wait) {
            if (wait.micros)
                schedule.sleep_until_ready(event, progress.caller,
                    std::chrono::steady_clock::now() + std::chrono::microseconds(wait.micros));
            else schedule.sleep_on_queue(event, progress.caller);
            continue;
        } catch (const std::runtime_error& error) {
            const std::string_view reason(error.what());
            if (reason == "scoped_cond_release") schedule.wake();
            else if (reason == "event_flag_wait" && nid == services::scoped_event_flag_nids[3]) {
                schedule.sleep_until_ready(event, progress.caller, flags.deadline(regs.fs));
                continue;
            } else if (reason != "scoped_lock_wait" && reason != "scoped_join_wait") throw;
            if (reason == "scoped_cond_release" &&
                (services::scoped_posix::operation(nid) == services::scoped_posix::cond_wait ||
                 nid == services::scoped_posix::cond_timedwait))
                schedule.sleep_until_ready(event, progress.caller, posix.condition_deadline(regs.fs));
            else schedule.park(event, progress.caller);
            continue;
        }
        check(engine.memory().read(regs.rsp, bytes) == cpu::CopyResult::ok &&
              std::bit_cast<uint64_t>(bytes) == progress.caller, "changed_scoped_return");
        engine.set_rax(thread, value);
        schedule.wake();
        if (thread != main_thread) ++progress.worker_calls;
        if (!init_trap && !progress.calls) initialized = true;
        ++progress.calls;
        if (presented && options.varied_capture && options.pad_capture_ready(delivery)) {
            const auto ppm = read_scoped_flip(engine, mappings, video, gpu::DisplayCapture::varied_only);
            if (!ppm.empty()) {
                gpu::save_capture(options.varied_capture, ppm);
                progress.saved = true;
                varied_flip = true;
                return;
            }
        }
    }
    throw std::runtime_error("cancelled");
}
}

int run_scoped_live(const char* source, const std::atomic_bool& interrupted, const Checkpoints& options,
                    services::Pad::Source input, Window* window) {
    if ((window && options.pad_stdin) || bool(input) != (options.pad_stdin || window) ||
        (input && options.save) || (options.restored_display && (!options.load || input))) return 2;
    Progress progress;
    progress.capture_path = options.capture;
    std::unique_ptr<cpu::Engine> engine;
    try {
        auto tree = content::open_tree(source);
        const auto entry = content::describe(*tree).entry;
        uint64_t remaining = module_read_budget;
        constexpr std::string_view path = "sce_module/libc.prx";
        const auto image = read_planned_module(*tree, entry, remaining);
        const auto libc = read_planned_module(*tree, path, remaining);
        if (!image || !libc) throw std::runtime_error("missing_scoped_module");
        services::NativeObjects objects(*libc, object_base);
        checkpoint::Hash hash;
        auto module = [&](std::string_view name, const auto& data) {
            if (options.enabled() && data) {
                hash.string(name);
                hash.scalar(data->size());
                hash.add(data->data(), data->size());
            }
        };
        module(entry, image);
        module(path, libc);
        auto plan = loader::plan_typed(entry, [&](std::string_view name) -> std::optional<content::Bytes> {
            if (name == entry) return image;
            if (name == path) return libc;
            auto data = read_planned_module(*tree, name, remaining);
            module(name, data);
            return data;
        }, scoped_profile(&objects));
        if (options.enabled()) {
            // These epochs are a compatibility contract. Bump the relevant
            // one for wire, guest ABI or past service semantics changes.
            hash.string("PS5STATE/4/scoped-abi2/services25-scoped-extensions/unicorn-2.1.4/x86_64");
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
        engine = cpu::unicorn();
        cpu::enable_scoped_vdivss(*engine);
        cpu::enable_scoped_vector_moves(*engine);
        const auto startup = prepare_scoped_entry(*engine, plan, *image, objects);
        services::ScopedProcess process;
        try {
            process = services::scoped_process(plan, *image, &engine->memory());
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "missing_scoped_process") throw;
        }
        auto cxx = process.parameters ? services::ScopedCxx(plan, process.parameters, callbacks + 1)
                                      : services::ScopedCxx(plan, *libc, callbacks + 1);
        try {
            execute(*engine, plan, startup, objects, cxx, process, *tree, progress, interrupted, options, hash.finish(), std::move(input), window);
        } catch (...) {
            // A pending capture must not hide the execution failure.
            try { if (progress.stream) progress.stream->finish(); }
            catch (...) {}
            throw;
        }
        if (progress.stream) progress.stream->finish();
        progress.executed = engine->began_execution();
        if (options.observe) progress.report_trace();
        progress.print(options.restored_display ? "restored_display_saved" :
                       options.varied_capture ? "varied_flip_saved" : "checkpoint_saved");
        return 0;
    } catch (const gpu::Error& error) {
        progress.executed = engine && engine->began_execution();
        progress.print(error.reason);
    } catch (const std::exception& error) {
        progress.executed = engine && engine->began_execution();
        progress.print(error.what());
        if (window && window->closed && std::string_view(error.what()) == "cancelled") return 0;
    }
    if (options.observe) progress.report_trace();
    if (options.failure && progress.executed && progress.events && !interrupted) {
        // Never serialize a provider that may already have partially mutated state.
        // Replay to the dispatch boundary preceding the observed failure.
        auto retry = options;
        retry.failure = false;
        retry.before_event = progress.events;
        retry.expected_prefix = progress.previous_prefix;
        engine.reset();
        return run_scoped_live(source, interrupted, retry, {}, nullptr);
    }
    if (options.enabled()) std::cerr << "checkpoint_failure_event=" << progress.events << '\n';
    return 1;
}
}
