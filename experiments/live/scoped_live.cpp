#include "scoped_live.hpp"
#include "scoped_release.hpp"
#include "scoped_packets.hpp"
#include "scoped_dma.hpp"
#include "scoped_patch.hpp"
#include "scoped_video.hpp"
#include "scoped_shader_image.hpp"
#include "../gpu/save.hpp"
#include "scoped_entry.hpp"
#include "services/scoped_batch.hpp"
#include "services/scoped_shader.hpp"
#include "scoped_schedule.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/module_read.hpp"
#include "runtime/session.hpp"
#include "services/init_env.hpp"
#include "services/game_intent.hpp"
#include "services/save_stat.hpp"
#include "services/scoped_stat.hpp"
#include "services/scalar_math.hpp"

#include <iostream>
#include <thread>
#include <unordered_map>

namespace ps5::runtime::live_profile {
namespace {
struct Progress {
    uint64_t workers_started{}, worker_create_errors{}, workers_exited{}, worker_calls{};
    uint64_t fallback_calls{}, calls{}, pc{}, trap{}, caller{}, fault{};
    uint64_t map_prot{}, map_bytes{}, map_result{}, mapped_bytes{}, rejected_at_bytes{};
    uint64_t fill_bytes{}, batches{}, batch_result{};
    const char* capture_path{};
    const char* submission = "not_reached";
    bool saved{};
    std::array<uint32_t, compute_end> serials{};
    uint32_t guest_queue{}, first_opcode{};
    uint64_t retired_submissions{}, retired_releases{}, suspend_points{};
    uint64_t release_packets{}, acquire_packets{};
    uint64_t command_words{}, agc_version{}, defaults_queries{}, shader_calls{};
    std::string nid;
    bool executed{};
    uint64_t busiest_return{}, busiest_count{}, window_end{};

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
             const std::atomic_bool& interrupted) {
    using scoped_detail::check;
    services::ScopedVm vm;
    services::ScopedDirect direct;
    services::ScopedMap mappings;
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
    services::ScopedPad pad;
    services::ScopedUser users;
    services::ScopedWeb web;
    services::ScopedOffline offline;
    services::ScopedNp np;
    services::GameIntent intent;
    services::ScopedJson json;
    services::ScopedNpManager manager;
    ScopedUpdateModule updates;
    services::ScopedModules modules;
    services::ScopedOptional optional;
    services::ScopedTrophy trophy;
    ScopedUds uds;
    services::ScopedAgc agc;
    services::ScopedShader shaders;
    services::SystemStatus system;
    services::ScopedDialogs dialogs;
    services::ScopedPosix posix;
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
    const auto main_thread = engine.create(startup.entry);
    const std::array threads{main_thread};
    // Startup can generate sample buffers with tens of millions of scalar
    // imports while workers run. Keep the independent wall-clock deadline.
    Session session(engine, threads, 100000, 100'000'000,
                    std::chrono::steady_clock::now() + std::chrono::seconds(360));
    // Session::dispatch can execute many budget slices between services.
    std::jthread cancel([&](std::stop_token stop) {
        while (!stop.stop_requested() && !interrupted)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (interrupted) engine.cancel();
    });
    const auto& image = plan.modules.front();
    ScopedSchedule schedule(session, kernel, {main_thread, scoped_fs, top - scoped_stack_size, top, false},
                            initial, scoped_errno_address);
    // Retain only the busiest caller in the last completed 4096-call
    // window. This bounds diagnostic storage regardless of session length.
    std::unordered_map<uint64_t, unsigned> recent;
    unsigned window = 0;
    while (!interrupted) {
        const auto event = schedule.next(allowed, &interrupted);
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
        if (pc == ScopedWorkers::return_trap) {
            check(thread != main_thread && regs.rsp == context.worker.top, "invalid_worker_return");
            schedule.finish(thread, regs.rax);
            ++progress.workers_exited;
            continue;
        }
        check(pc != callbacks && pc != callbacks + 1, "scoped_exit");
        check(pc != json_pure_virtual, "json_allocator_pure_virtual");
        check(!objects.traps().contains(pc), "unsupported_virtual_call");
        if (bridge.finish(pc, regs, engine.memory())) {
            if (init_trap && pc == init_trap + 14)
                cxx.complete_initializer(process.initialize);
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
        if (++window == 4096) {
            const auto top_site = std::max_element(recent.begin(), recent.end(),
                [](auto a, auto b) { return a.second < b.second || (a.second == b.second && a.first > b.first); });
            progress.busiest_return = top_site->first;
            progress.busiest_count = top_site->second;
            progress.window_end += window;
            window = 0;
            recent.clear();
        }
        const bool worker_tail = thread != main_thread && !bridge.active() &&
            regs.rsp == context.worker.top - 8 && progress.caller == ScopedWorkers::return_trap;
        check(worker_tail || bridge.accepts_tail(regs, progress.caller) || (bridge.accepts_nested_call(regs) &&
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
            if (b.required.module == "libSceAgcDriver.prx" && (nid == submit_dcb_nid || compute)) {
                progress.submission = "rejected";
                progress.guest_queue = compute ? uint32_t(regs.rdi) : 0;
                progress.first_opcode = 0;
                progress.command_words = 0;
                auto capture = compute ? scoped_submit_acb(engine, mappings, b, pc, progress.caller, regs)
                                       : scoped_submit(engine, mappings, b, pc, progress.caller, regs);
                progress.first_opcode = (capture.commands.words.front() >> 8) & 0xff;
                auto& serial = progress.serials.at(progress.guest_queue);
                capture.sequence = serial + 1;
                progress.submission = "captured";
                progress.command_words = capture.commands.words.size();
                if (progress.capture_path) {
                    gpu::save_capture(progress.capture_path, gpu::encode_submission(capture));
                    progress.saved = true;
                    throw std::runtime_error("scoped_submission_pending_execution");
                }
                progress.retired_releases += execute_scoped_releases(engine, mappings, capture, [] {
                    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
                    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 10);
                }, compute ? regs.rsi : regs.rdi);
                ++serial;
                if (compute) ++progress.fallback_calls;
                ++progress.retired_submissions;
                progress.submission = "release_only";
                value = 0;
            } else if (pc == user_trap + 226 && b.required.module == "libSceAgc.prx" &&
                       nid == agc_suspend_point_nid) {
                // AnyPS5 7251c7a8 Driver/Queues/Submission.cpp:1131. A suspend
                // boundary consumes a queue serial. All prior scoped work has
                // retired synchronously, so no worker wait or interrupt is due.
                check(agc.initialized(), "invalid_agc_setup");
                ++progress.serials[0];
                ++progress.suspend_points;
                value = 0;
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
                const bool loaded = regs.rdi == ScopedUpdateModule::id ? updates.count != 0 : modules.loaded(regs.rdi);
                value = loaded ? 0 : 0x805a1001;
            } else if (b.required.module == "libSceSysmodule.prx" && nid == ScopedUpdateModule::unload_nid) {
                if (regs.rdi == ScopedUpdateModule::id) value = updates.unload(regs.rdi);
                else {
                    value = modules.unload(regs.rdi);
                    if (!value && !modules.loaded(regs.rdi)) {
                        optional.reset(regs.rdi);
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
            else if (b.required.module == "libSceSaveData.native.prx" && std::ranges::count(services::scoped_save_nids, nid))
                value = offline.save(nid);
            else if (b.required.module == "libSceNpUniversalDataSystem.prx")
                value = uds.dispatch(nid, engine.memory(), regs);
            else if (b.required.module && scoped_web_call(pc, *b.required.module, nid))
                value = web.dispatch(nid, engine.memory(), regs, context.error_slot);
            else if (b.required.module == "libScePad.prx")
                value = pad.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libSceUserService.prx" && std::ranges::count(services::scoped_user_nids, nid))
                value = users.dispatch(nid, engine.memory(), regs);
            else if (pc == user_trap + 64 && b.required.module == "libkernel.prx" && nid == services::mprotect_nid)
                value = scoped_detail::protect_image(engine, plan, regs);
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
                const ScopedStackBounds stack{context.worker.bottom, context.worker.top};
                if (pc >= fallback_base && pc < fallback_end) {
                    const auto& offer = checked_fallback_offer(pc, b);
                    if (offer.nid == scoped_dma_nids[0]) value = scoped_dma_data(engine, regs, stack);
                    else if (offer.nid == scoped_dma_nids[1]) value = scoped_patch_dma_dst(engine, regs);
                    else if (offer.nid == scoped_dma_nids[2]) value = scoped_patch_dma_src(engine, regs);
                    else throw std::runtime_error("unsupported_scoped_service");
                    ++progress.fallback_calls;
                } else if (pc == user_trap + 182 && nid == payload_nid)
                    value = scoped_payload(engine, regs);
                else if (pc == user_trap + 198 && nid == event_write_nid)
                    value = scoped_event_write(engine, regs);
                else if (pc == user_trap + 200 && nid == scratch_nop_nid)
                    value = scoped_nop(engine, regs, stack);
                else if (pc == user_trap + 202 && nid == scratch_write_nid)
                    value = scoped_write_data(engine, regs, stack);
                else if (pc == user_trap + 204 && nid == scratch_release_nid) {
                    value = scoped_release_mem(engine, regs, stack);
                    ++progress.release_packets;
                } else if (pc == user_trap + 206 && nid == scratch_wait_nid)
                    value = scoped_wait_reg_mem(engine, regs, stack);
                else if (pc == user_trap + 210 && nid == patch_wait_nid)
                    value = scoped_patch_wait(engine, regs);
                else if (pc == user_trap + 212 && nid == patch_release_nid)
                    value = scoped_patch_release(engine, regs);
                else if (pc == user_trap + 214 && nid == acquire_nid) {
                    value = agc_acquire_standalone(engine, regs);
                    ++progress.acquire_packets;
                } else throw std::runtime_error("unsupported_scoped_service");
            } else if (b.required.module == "libSceVideoOut.prx" && video.handles(pc, nid))
                value = video.dispatch(engine, mappings, nid, regs);
            else if (b.required.module == "libkernel.prx" && nid == scoped_usleep_nid) {
                if (schedule.delay(event, progress.caller, uint32_t(regs.rdi))) continue;
                value = 0;
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(scoped_worker_nids, nid)) {
                if (nid == scoped_worker_nids[3]) {
                    check(thread != main_thread, "scoped_main_exit");
                    schedule.finish(thread, regs.rdi);
                    ++progress.workers_exited;
                    ++progress.calls;
                    ++progress.worker_calls;
                    continue;
                }
                if (nid == scoped_worker_nids[2])
                    value = schedule.join(engine.memory(), regs.fs, regs.rdi, regs.rsi);
                else {
                    ScopedWorkers::Worker child{};
                    value = workers.create(attrs, regs, nid == scoped_worker_nids[0], child);
                    if (!value) {
                        schedule.start(child, initial, scoped_errno_address);
                        ++progress.workers_started;
                    } else ++progress.worker_create_errors;
                }
            } else if (pc >= fallback_base && pc < fallback_end) {
                value = fallback_dispatch(kernel, engine.memory(), pc, b, regs, &files, &engine, thread, &random, stdout_address, &attrs, &apr, &queues, context.error_slot);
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
            else if (b.required.module == "libkernel.prx" && nid == services::scoped_map_nid)
                value = map_direct(regs);
            else if (b.required.module == "libkernel.prx" && nid == services::scoped_batch_nid) {
                ++progress.batches;
                value = progress.batch_result = services::scoped_batch(engine, regs, map_direct);
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_direct_nids, nid)) {
                if (nid == services::scoped_direct_nids[2] && direct.valid_span(regs.rdi, regs.rsi) &&
                    mappings.overlaps_physical(regs.rdi, regs.rsi))
                    value = 0x80020010u; // EBUSY, active mapping
                else value = direct.dispatch(nid, engine.memory(), regs);
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_posix_nids, nid)) {
                value = posix.dispatch(nid, engine.memory(), regs, regs.fs);
                if (!value && (nid == services::scoped_posix::cond_signal ||
                               nid == services::scoped_posix::cond_broadcast))
                    schedule.notify_conditions(posix);
            } else if (b.required.module == "libkernel.prx" && std::ranges::count(services::scoped_pthread_nids, nid))
                value = posix.dispatch_kernel(nid, engine.memory(), regs, regs.fs);
            else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_cxx_nids, nid))
                value = cxx.dispatch(nid, engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == services::memset_nid &&
                     regs.rdx > services::max_memset_bytes && mappings.overlaps_virtual(regs.rdi, regs.rdx)) {
                progress.fill_bytes = regs.rdx;
                check(vm.contains(regs.rdi, regs.rdx), "cross_reservation_fill");
                value = mappings.fill(engine.memory(), regs.rdi, regs.rsi, regs.rdx);
                progress.fill_bytes = 0;
            } else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_memory_nids, nid))
                value = services::scoped_memory(nid, heap, engine.memory(), regs);
            else if (b.required.module == "libc.prx" && std::ranges::count(services::scoped_wide_nids, nid))
                value = services::scoped_wide(nid, engine.memory(), regs);
            else if (b.required.module == "libc.prx" && nid == services::rand_nid)
                value = random.next();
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
                engine.set_scalar_result(thread, services::guest_powf(base, exponent));
                value = regs.rax;
            } else if (b.required.module == "libc.prx" && primary_scalar(engine, thread, pc, nid, regs))
                value = regs.rax;
            else if (b.required.module == "libSceSystemService.prx" && nid == services::hide_splash_nid)
                value = system.hide_splash();
            else if (b.required.module == "libSceSystemService.prx" && nid == services::system_status_nid)
                value = system.get(engine.memory(), regs.rdi);
            else if (b.required.module == "libSceSystemService.prx" && nid == services::system_param_nid) {
                value = scoped_system_param(engine.memory(), uint32_t(regs.rdi), regs.rsi);
            } else if (b.required.module == "libSceCommonDialog.prx" && nid == services::common_dialog_initialize_nid)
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
        } catch (const std::runtime_error& error) {
            const std::string_view reason(error.what());
            if (reason == "scoped_cond_release") schedule.wake();
            else if (reason != "scoped_lock_wait" && reason != "scoped_join_wait" &&
                reason != "equeue_would_block") throw;
            if (reason == "scoped_cond_release" &&
                (nid == services::scoped_posix::cond_wait || nid == services::scoped_posix::cond_timedwait))
                schedule.sleep_on_condition(event, progress.caller, posix.condition_deadline(regs.fs));
            else if (reason == "equeue_would_block" && !regs.r8)
                schedule.sleep_on_queue(event, progress.caller);
            else schedule.park(event, progress.caller);
            continue;
        }
        check(engine.memory().read(regs.rsp, bytes) == cpu::CopyResult::ok &&
              std::bit_cast<uint64_t>(bytes) == progress.caller, "changed_scoped_return");
        engine.set_rax(thread, value);
        schedule.wake();
        if (thread != main_thread) ++progress.worker_calls;
        ++progress.calls;
    }
    throw std::runtime_error("cancelled");
}
}

int run_scoped_live(const char* source, const std::atomic_bool& interrupted, const char* capture_path) {
    Progress progress;
    progress.capture_path = capture_path;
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
        auto plan = loader::plan_typed(entry, [&](std::string_view name) -> std::optional<content::Bytes> {
            if (name == entry) return image;
            if (name == path) return libc;
            return read_planned_module(*tree, name, remaining);
        }, scoped_profile(&objects));
        engine = cpu::unicorn();
        const auto startup = prepare_scoped_entry(*engine, plan, *image, objects);
        services::ScopedProcess process;
        try {
            process = services::scoped_process(plan, *image, &engine->memory());
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "missing_scoped_process") throw;
        }
        auto cxx = process.parameters ? services::ScopedCxx(plan, process.parameters, callbacks + 1)
                                      : services::ScopedCxx(plan, *libc, callbacks + 1);
        execute(*engine, plan, startup, objects, cxx, process, *tree, progress, interrupted);
    } catch (const gpu::Error& error) {
        progress.executed = engine && engine->began_execution();
        progress.print(error.reason);
    } catch (const std::exception& error) {
        progress.executed = engine && engine->began_execution();
        progress.print(error.what());
    }
    return 1;
}
}
