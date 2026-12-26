#include "scoped_schedule.hpp"
#include "scoped_providers.hpp"
#include "checkpoint/archive.hpp"

#include <chrono>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}
}

int main() try {
    {
        using namespace std::chrono_literals;
        using Time = std::chrono::steady_clock::time_point;
        using Timers = std::multimap<Time,int>;
        const Time now{10s};
        Timers timers{{now,1},{now+1s,2},{now+1s,3},{now+2s,4},{Time::max(),5}};
        defer_scoped_timers(timers, now, now+5s, [](int id) { return id != 4; });
        check(timers == Timers{{now,1},{now+2s,4},{now+6s,2},{now+6s,3},{Time::max(),5}},
              "only pending counter timers shift once, preserving order");
    }
    constexpr uint64_t text = 0x400000, data = text + page, slot = data + 64;
    using Word = std::array<uint8_t, 8>;
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    auto read = [&](uint64_t address) {
        Word bytes{};
        check(memory.read(address, bytes) == cpu::CopyResult::ok, "read failed");
        return std::bit_cast<uint64_t>(bytes);
    };
    // Copy the private tdata value to *arg, store arg in that thread's
    // tbss, and return arg. The actual RET must consume the stack link.
    constexpr auto code = std::to_array<uint8_t>({
        0x64,0x48,0x8b,0x04,0x25,0xf0,0xff,0xff,0xff, // mov fs:[-16], rax
        0x48,0x89,0x07,                               // mov rax, [rdi]
        0x64,0x48,0x89,0x3c,0x25,0xf8,0xff,0xff,0xff, // mov rdi, fs:[-8]
        0x48,0x89,0xf8,0xc3                           // mov rdi, rax; ret
    });
    loader::Mapping image{};
    image.bias = text;
    image.module.segments = {{0, 0, code.size(), page, 5}, {page, page, page, page, 6}};
    image.module.tls = loader::Segment{page, page, 8, 16, 4, 16};
    engine->map(text, page, 5);
    engine->write(text, code);
    engine->map(data, page, 6);
    engine->map(callbacks, page, 5);
    constexpr uint64_t seed = 0x123456789abcdeffull;
    engine->write(data, std::bit_cast<Word>(seed));
    ScopedWorkers workers(*engine, image);
    engine->write(data, Word{}); // worker tdata must come from the frozen template
    services::ScopedThreadAttrs attrs;
    ScopedWorkers::Worker first{}, second{};
    cpu::Registers r{.rdi = data + 8, .rsi = slot, .rdx = text, .rcx = data + 24, .r8 = data + 128};
    const auto& ids = services::scoped_posix_attr_nids;
    check(!attrs.dispatch(ids[0], memory, {.rdi = slot}) &&
          !attrs.dispatch(ids[2], memory, {.rdi = slot, .rsi = 16385}), "attribute setup");
    auto reject = [&](cpu::Registers bad, uint32_t error) {
        check(workers.create(attrs, bad, true, first) == error && !first.fs && !read(r.rdi),
              "invalid worker published");
    };
    auto bad = r;
    bad.rdx = text + code.size();
    reject(bad, 22);
    bad.rdx = data;
    reject(bad, 22);
    bad = r;
    bad.rdi = text;
    reject(bad, 14);
    bad = r;
    bad.rsi = data + 128;
    engine->write(bad.rsi, std::bit_cast<Word>(uint64_t{999}));
    reject(bad, 22);
    std::array<uint8_t, 32> name;
    name.fill('x');
    engine->write(r.r8, name);
    engine->write(r.rdi, std::bit_cast<Word>(seed));
    reject(r, 63);
    uint64_t selected = 123;
    auto kernel_create = [&](ScopedWorkers::Worker& worker) {
        constexpr auto nid = "6UgtwV+0zb4";
        return scoped_worker_result(nid, workers.create(attrs, r, scoped_worker_operation(nid) == scoped_worker_nids[0],
                                                       worker, &selected));
    };
    check(kernel_create(first) == 0x8002003fu && !first.fs && !read(r.rdi) && selected == 123,
          "kernel create name error");
    name.back() = 0;
    engine->write(r.r8, name);
    check(!kernel_create(first) && !selected && read(r.rdi) == first.fs &&
          first.top - first.bottom == 32768 && !first.detached, "first worker");
    Word probe{};
    check(memory.write(first.bottom - 8, probe) != cpu::CopyResult::ok &&
          memory.write(first.bottom, probe) == cpu::CopyResult::ok, "stack guard");
    auto run = [&](const auto& worker, uint64_t arg) {
        check(read(worker.fs) == worker.fs && read(worker.fs - 16) == seed &&
              !read(worker.fs - 8) && read(worker.top - 8) == ScopedWorkers::return_trap,
              "bad worker startup");
        const auto exit = engine->run(worker.thread, 64,
            std::chrono::steady_clock::now() + std::chrono::seconds(2));
        check(exit.reason == cpu::Reason::service && exit.trap_pc == ScopedWorkers::return_trap &&
              exit.state.rip == ScopedWorkers::return_trap + 1 && exit.state.rsp == worker.top &&
              exit.state.fs == worker.fs && exit.state.rax == arg && read(arg) == seed &&
              read(worker.fs - 8) == arg, "worker failed to return");
    };
    run(first, r.rcx);
    check(!attrs.dispatch(ids[10], memory, {.rdi = slot, .rsi = 1}), "set detached");
    const auto old_arg = r.rcx;
    r.rdi += 8;
    r.rcx += 8;
    r.r8 = UINT64_MAX; // unnamed POSIX create must ignore r8
    check(!attrs.dispatch(ids[4], memory, {.rdi = slot, .rsi = 0}) &&
          !attrs.dispatch(ids[6], memory, {.rdi = slot, .rsi = 3}), "explicit scheduling");
    check(!workers.create(attrs, r, false, second) && second.policy == 3 && second.priority == 700 &&
          second.detached && second.fs != first.fs &&
          second.thread != first.thread && second.bottom > first.top && read(r.rdi) == second.fs,
          "worker identities");
    run(second, r.rcx);
    check(read(first.fs - 8) == old_arg && read(data) == 0, "shared TLS");
    // Park a live parent on a join. The following INT3 is observable only
    // once its saved event completes, even though the child ran in between.
    constexpr auto parent_pc = text + 128, parent_fs = data + 256;
    engine->write(parent_pc, std::array<uint8_t, 2>{0xcc, 0xcc});
    auto parent = engine->create({.rip = parent_pc, .rsp = data + 512, .fs = parent_fs});
    services::FallbackKernel kernel(nullptr, parent_fs);
    ScopedCallbacks bridge;
    runtime::Session session(*engine, std::array{parent}, 64, 16,
                             std::chrono::steady_clock::now() + std::chrono::seconds(2));
    ScopedSchedule schedule(session, kernel, {parent, parent_fs, data, data + page}, bridge, data + 320);
    const std::array traps{runtime::Trap{parent_pc, parent_pc + 1},
                           runtime::Trap{parent_pc + 1, parent_pc + 2},
                           runtime::Trap{ScopedWorkers::return_trap, ScopedWorkers::return_trap + 1}};
    const auto pending = schedule.next(traps);
    check(pending.thread == parent && pending.exit.trap_pc == parent_pc, "parent did not enter");
    schedule.select(pending);
    check(!schedule.delay(pending, 33, 0), "zero sleep parked");
    const auto before_sleep = std::chrono::steady_clock::now();
    check(schedule.delay(pending, 33, 1000) && !session.has_runnable(), "timer did not park");
    // Consume a parked event, then restore only scheduler state. Neither
    // scheduler retry executes guest code or writes guest memory.
    auto check_retry = [&](uint64_t caller, const services::ScopedEqueue* queues = nullptr) {
        char path[] = "scoped-workers-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "test checkpoint path");
        close(fd);
        check(unlink(path) == 0, "reserve fresh checkpoint path");
        struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
        const auto pc = queues ? parent_pc + 1 : parent_pc;
        auto visit = [&](auto& ar) {
            ar(schedule, workers);
            if (queues && ar.loading()) schedule.restore_queue_waits({}, pc);
        };
        checkpoint::Archive{}.save(path, {}, visit);
        const auto first_try = schedule.next(traps, nullptr, queues, pc);
        check(first_try.thread == parent && first_try.exit.trap_pc == pc, "wrong parked call");
        schedule.validate(caller);
        checkpoint::Archive{}.load(path, {}, visit);
    };
    check_retry(33);
    std::atomic_bool stop{true};
    bool cancelled = false;
    try { schedule.next(traps, &stop); }
    catch (const std::runtime_error& e) { cancelled = std::string_view(e.what()) == "cancelled"; }
    check(cancelled, "sleep ignored cancellation");
    const auto timer = schedule.next(traps);
    check(timer.thread == parent && timer.exit.trap_pc == parent_pc &&
          std::chrono::steady_clock::now() - before_sleep >= std::chrono::microseconds(1000) &&
          !schedule.delay(timer, 33, 1000), "timer resume");
    schedule.validate(33);
    ScopedWorkers::Worker third{};
    r.rcx = data + 384;
    auto set_mask = [&](uint64_t mask) {
        check(!attrs.dispatch_kernel(services::scoped_kernel_attr_nids[14], memory, {.rdi = slot, .rsi = mask}),
              "set kernel affinity");
    };
    r.rsi = slot;
    r.r8 = 0;
    check(!attrs.dispatch(ids[10], memory, {.rdi = slot, .rsi = 0}), "set joinable");
    set_mask(0x2000);
    const auto old_handle = read(r.rdi);
    check(kernel_create(third) == 0x80020016u && !third.fs && read(r.rdi) == old_handle && !selected,
          "empty clipped affinity");
    set_mask(0x2fff);
    check(!kernel_create(third) && selected == 0xfff, "scheduled worker");
    schedule.start(third, bridge, data + 320, selected);
    check(!kernel.dispatch(services::scoped_get_affinity, memory, {.rdi = third.fs, .rsi = data + 464}) &&
          read(data + 464) == 0xfff, "published kernel affinity");
    r.rsi = 0;
    r.r8 = UINT64_MAX;
    auto expect = [](auto call, std::string_view reason) {
        try { call(); } catch (const std::runtime_error& e) {
            if (e.what() == reason) return;
            throw;
        }
        throw std::runtime_error("expected failure");
    };
    constexpr auto result = data + 400;
    auto join = [&] { return schedule.join(memory, parent_fs, third.fs, result); };
    auto kernel_join = [&](uint64_t target) {
        return scoped_worker_result("onNY9Byn-W8", schedule.join(memory, parent_fs, target, result));
    };
    check(kernel_join(0) == 0x80020016u && kernel_join(parent_fs) == 0x8002000bu &&
          kernel_join(UINT64_MAX) == 0x80020003u, "kernel join identity");
    check(schedule.join(memory, parent_fs, 0, result) == 22 &&
          schedule.join(memory, parent_fs, parent_fs, result) == 11 &&
          schedule.join(memory, parent_fs, UINT64_MAX, result) == 3, "join identity");
    expect(join, "scoped_join_wait");
    schedule.park(pending, 42);
    ScopedWorkers::Worker fourth{};
    const auto child_arg = r.rcx;
    r.rcx = data + 392;
    check(!workers.create(attrs, r, false, fourth), "competing worker");
    schedule.start(fourth, bridge, data + 320);
    check(schedule.join(memory, fourth.fs, third.fs, result) == 45, "competing join accepted");
    const auto child = schedule.next(traps);
    check(child.thread == third.thread && child.exit.trap_pc == ScopedWorkers::return_trap &&
          schedule.select(child).error_slot == data + 324 && !read(result) && read(child_arg) == seed,
          "parked parent advanced");
    schedule.finish(child.thread, child.exit.state.rax);
    check(schedule.join(memory, fourth.fs, third.fs, result) == 45 && !read(result),
          "completed result stolen from parked joiner");
    check_retry(42);
    const auto retry = schedule.next(traps);
    check(retry.thread == parent && retry.exit.trap_pc == parent_pc &&
          schedule.select(retry).error_slot == data + 320, "join retry");
    expect([&] { schedule.validate(41); }, "changed_scoped_return");
    schedule.validate(42);
    check(!kernel_join(third.fs) && read(result) == child_arg && join() == 3 &&
          kernel_join(third.fs) == 0x80020003u, "join publication");
    engine->set_rax(parent, 0);
    const auto other = schedule.next(traps);
    check(other.thread == fourth.thread && other.exit.trap_pc == ScopedWorkers::return_trap &&
          schedule.select(other).worker.fs == fourth.fs && other.exit.state.rax == r.rcx,
          "second worker return");
    schedule.finish(other.thread, other.exit.state.rax);
    const auto resumed = schedule.next(traps);
    check(resumed.exit.trap_pc == parent_pc + 1, "parent did not resume");
    schedule.select(resumed);
    check(schedule.join(memory, parent_fs, fourth.fs, text) == 14 &&
          schedule.join(memory, parent_fs, fourth.fs, result) == 3 &&
          read(result) == child_arg, "failed copyout allowed another join");
    services::ScopedPosix conditions;
    constexpr auto lock_slot = data + 416, cond_slot = data + 424;
    auto sync = [&](std::string_view nid) {
        const bool lock = nid == services::scoped_posix::mutex_lock;
        return conditions.dispatch(nid, memory, {.rdi = lock ? lock_slot : cond_slot, .rsi = lock_slot}, parent_fs);
    };
    using namespace services::scoped_posix;
    check(!sync(mutex_lock), "lock before wait");
    expect([&] { sync(cond_wait); }, "scoped_cond_release");
    schedule.sleep_until_ready(resumed, 43);
    schedule.notify_sleepers([&](uint64_t fs) { return conditions.condition_signalled(fs); });
    schedule.wake();
    expect([&] { schedule.next(traps); }, "scoped_workers_blocked");
    check(!conditions.dispatch(cond_signal, memory, {.rdi = cond_slot}, third.fs), "signal parked worker");
    schedule.notify_sleepers([&](uint64_t fs) { return conditions.condition_signalled(fs); });
    schedule.wake();
    const auto notified = schedule.next(traps);
    schedule.validate(43);
    check(notified.thread == parent && !sync(cond_wait), "notified worker did not reacquire");
    services::ScopedEqueue queues;
    const auto& ops = services::scoped_equeue_nids;
    check(!queues.dispatch(ops[0], memory, {.rdi = data + 432, .rsi = data + 440}), "create queue");
    auto idle = resumed;
    idle.exit.state.rdi = read(data + 432);
    const auto handle = idle.exit.state.rdi;
    check(!queues.dispatch(ops[3], memory, {.rdi = handle, .rsi = 9}), "register user event");
    schedule.sleep_on_queue(idle, 44);
    schedule.notify_queues(queues);
    schedule.wake();
    expect([&] { schedule.next(traps); }, "scoped_workers_blocked");
    check(!queues.dispatch(ops[4], memory, {.rdi = handle, .rsi = 9}), "trigger event");
    schedule.notify_queues(queues);
    schedule.wake();
    check(schedule.next(traps).thread == parent, "missing event wake");
    schedule.validate(44);
    // One pending event survives a scheduling-only checkpoint. The long
    // timer must wake early on readiness, without losing its saved caller.
    const auto wait_pc = idle.exit.trap_pc;
    idle.exit.state.r8 = data + 448;
    idle.exit.state.rsi = data + 512;
    idle.exit.state.rdx = 1;
    idle.exit.state.rcx = data + 456;
    auto wait_next = [&](const std::atomic_bool* cancel = nullptr) {
        return schedule.next(traps, cancel, &queues, wait_pc);
    };
    using Clock = std::chrono::steady_clock;
    // Legacy positive waits never owned timers. Neither a parked call
    // nor a selected retry may be treated as a completed timed wait.
    schedule.park(idle, 44);
    expect([&] { schedule.restore_queue_waits({}, wait_pc); }, "checkpoint_missing_equeue_deadline");
    schedule.wake();
    const auto legacy = wait_next();
    check(!schedule.resuming_queue_timer(), "generic retry treated as timeout");
    expect([&] { schedule.restore_queue_waits(legacy, wait_pc); }, "checkpoint_missing_equeue_deadline");
    // Register the longer wait first. The single queued event belongs to
    // the earlier deadline, even across a save between selection and dispatch.
    schedule.start(first, bridge, data + 320);
    auto peer = idle;
    peer.thread = first.thread;
    peer.exit.state.fs = first.fs;
    const auto now = Clock::now();
    schedule.sleep_until_ready(peer, 48, now + std::chrono::seconds(10));
    schedule.sleep_until_ready(idle, 45, now + std::chrono::seconds(5));
    check_retry(45, &queues);
    expect([&] { wait_next(&stop); }, "cancelled");
    std::optional<runtime::Event> selected_wait = wait_next();
    check(schedule.resuming_queue_timer(), "selected timer lost provenance");
    schedule.save_queue_wait(selected_wait);
    check(!selected_wait && !session.has_runnable(), "selected timer still runnable");
    check_retry(45, &queues);
    auto ready = wait_next();
    schedule.validate(45);
    check(!queues.dispatch(ops[7], memory, ready.exit.state, schedule.resuming_queue_timer()) &&
          !queues.can_resume(handle), "timed wait missed event");
    // The peer must remain asleep while an independently due wait expires.
    schedule.sleep_until_ready(idle, 46, Clock::now());
    check_retry(46, &queues);
    selected_wait = wait_next();
    schedule.save_queue_wait(selected_wait);
    check_retry(46, &queues);
    auto expired = wait_next();
    schedule.validate(46);
    check(queues.dispatch(ops[7], memory, expired.exit.state, schedule.resuming_queue_timer()) == 0x8002003cu &&
          uint32_t(read(data + 456)) == 0, "timed wait did not expire");
    check(!queues.dispatch(ops[4], memory, {.rdi = handle, .rsi = 9}), "trigger peer event");
    const auto peer_ready = wait_next();
    schedule.validate(48);
    check(peer_ready.thread == first.thread && schedule.resuming_queue_timer() &&
          !queues.dispatch(ops[7], memory, peer_ready.exit.state, schedule.resuming_queue_timer()) &&
          !queues.can_resume(handle), "restored peer lost its timed wait");
    schedule.finish(first.thread, 0);
    schedule.sleep_until_ready(idle, 47, Clock::now() + std::chrono::seconds(5));
    check(!queues.dispatch(ops[1], memory, {.rdi = handle}), "destroy queue");
    auto closed = wait_next();
    schedule.validate(47);
    check(queues.dispatch(ops[7], memory, closed.exit.state, schedule.resuming_queue_timer()) == 0x80020009u,
          "timed wait missed queue deletion");
    schedule.park(resumed, 43);
    expect([&] { schedule.next(traps); }, "scoped_workers_blocked");
    for (unsigned i = 4; i < ScopedWorkers::max_workers; ++i)
        check(!workers.create(attrs, r, false, second), "premature worker limit");
    const auto last = second.fs;
    check(workers.create(attrs, r, false, second) == 35 && read(r.rdi) == last &&
          second.fs == last, "worker capacity");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
