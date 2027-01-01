#include "scoped_schedule.hpp"
#include "scoped_once.hpp"
#include "runtime/service_index.hpp"
#include "services/progression.hpp"
#include "services/scoped_equeue.hpp"
#include "services/guest_clock.hpp"
#include "scoped_thread_exit.hpp"
#include "scoped_providers.hpp"
#include "checkpoint/archive.hpp"

#include <chrono>
#include <iostream>
#include <sstream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

// Run real RETs through the once trampoline. Two parked imports must retry
// in order on both wakes, including the wake while the outer flag is busy.
void once_waiters(bool changed) {
    constexpr uint64_t text = 0x400000, data = text + page, stub = text + 256;
    constexpr auto outer = text + 32, alternate = text + 64, inner = text + 96;
    constexpr auto caller = text + 16, stop = ScopedOnce::stop(stub);
    auto engine = cpu::unicorn();
    engine->map(text, page, 5);
    engine->map(data, page, 6);
    engine->write(text, std::to_array<uint8_t>({0xcc, 0xc3}));
    engine->write(caller, std::to_array<uint8_t>({0xcc}));
    // Increment a target-specific counter and tail-call once on the next
    // flag. Forward the argument so the nested body can record its own call.
    auto body = [&](uint64_t pc, uint8_t counter) {
        engine->write(pc, std::to_array<uint8_t>({
            0xff,0x46,counter, 0x48,0x89,0xf7, 0x48,0x89,0xf2, 0xbe}));
        engine->write(pc+10, std::bit_cast<std::array<uint8_t,4>>(uint32_t(inner)));
        engine->write(pc+14, std::to_array<uint8_t>({0xcc,0xc3}));
    };
    body(outer, 4);
    body(alternate, 8);
    engine->write(inner, std::to_array<uint8_t>({0xff,0x46,12, 0xb8,1,0,0,0, 0xc3}));
    ScopedOnce once;
    once.install(*engine, stub);
    loader::Mapping image{};
    image.bias = text;
    image.module.segments = {{0, 0, 128, page, 5}};
    auto executable = [&](uint64_t pc) { return ScopedThreadExit::executable(image, pc); };
    auto& memory = engine->memory();
    auto word = [&](uint64_t address) {
        uint32_t value{};
        check(services::scoped_io::get(memory, address, value), "once read");
        return value;
    };
    std::array<unsigned, 3> ids{};
    for (unsigned i = 0; i < ids.size(); ++i) {
        cpu::Registers r{.rip=text, .rsp=data+page-8-i*512, .fs=data+64*(i+1),
                         .rdi=data, .rsi=changed && !i ? alternate : outer, .rdx=data+4};
        check(services::scoped_io::put(memory, r.rsp, caller), "once caller");
        ids[i] = engine->create(r);
    }
    runtime::Session session(*engine, ids, 64, 32, std::chrono::steady_clock::now()+std::chrono::seconds(2));
    std::atomic_bool cancel{};
    session.bind_cancellation(cancel);
    auto& waits = session.waits;
    const auto nested = (changed ? alternate : outer) + 14;
    const std::array traps{runtime::Trap{text,text+1}, runtime::Trap{caller,caller+1},
                           runtime::Trap{nested,nested+1}, runtime::Trap{stop,stop+1}};
    auto next = [&](unsigned i, uint64_t pc) {
        auto event = waits.next(traps);
        check(event.thread == ids[i] && event.exit.trap_pc == pc && event.exit.state.fs == data+64*(i+1),
              "once wake order or TLS");
        return event;
    };
    auto start = [&](const runtime::Event& e, uint64_t link) {
        waits.validate(link);
        return once.begin(*engine, e.thread, e.exit.state, link, data, data+page, stub, executable);
    };
    check(start(next(0, text), caller), "once owner");
    auto park = [&](bool retry) {
        for (unsigned i : {1, 2}) {
            auto event = next(i, text);
            check(waits.resumed() == retry, "once replay");
            try {
                start(event, caller);
                throw std::runtime_error("once contender entered");
            } catch (const std::runtime_error& error) {
                check(std::string_view(error.what()) == "scoped_lock_wait", "once contention");
            }
            waits.park(event, caller);
        }
    };
    park(false);
    check(start(next(0, nested), stub+15), "nested once");
    for (bool outer_return : {false, true}) {
        auto event = next(0, stop);
        check(!word(data) && word(data+4) == outer_return, "early once publication");
        check(once.resume(*engine, ids[0], event.exit.state, data, data+page) == 1 &&
              once.active() != outer_return, "once completion");
        waits.wake();
        if (!outer_return) park(true);
    }
    cancel = true;
    try {
        waits.next(traps);
        throw std::runtime_error("cancelled once retry");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "cancelled", "once cancellation");
    }
    cancel = false;
    for (unsigned i : {1, 2}) {
        check(!start(next(i, text), caller) && waits.resumed(), "published once reentered");
        engine->set_rax(ids[i], 1);
    }
    for (unsigned i : {0, 1, 2}) check(next(i, caller).exit.state.rax == 1, "once result");
    check(word(data) == 1 && word(data+4) == 1 && word(data+8) == !changed &&
          word(data+12) == changed && word(data+16) == 1, "once guest effects");
}

void address_waits() {
    constexpr uint64_t text = 0x400000, word = text + page, error = word + 16;
    auto engine = cpu::unicorn();
    engine->map(text, page, 5);
    engine->map(word, page, 6);
    engine->write(text, std::array<uint8_t, 1>{0xcc});
    auto& memory = engine->memory();
    check(services::scoped_io::put(memory, word, uint64_t{1} << 32), "address word");
    std::array<unsigned, 3> threads{};
    for (unsigned i = 0; i < threads.size(); ++i) {
        cpu::Registers r{.rip=text, .fs=word+64*(i+1)};
        r.rdi = word;
        r.rsi = 2;
        r.rdx = uint64_t{1} << 32;
        threads[i] = engine->create(r);
    }
    runtime::Session session(*engine, threads, 64, 16, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    auto& waits = session.waits;
    const std::array traps{runtime::Trap{text, text+1}};
    auto call = [&](const runtime::Event& event) {
        return services::scoped_umtx(memory, error, waits, event, 42);
    };
    runtime::Event action{};
    for (auto id : threads) {
        auto pending = waits.next(traps);
        check(pending.thread == id && !call(pending), "word wait must block");
        action = pending;
    }
    auto& r = action.exit.state;
    r.rdx = 0;
    check(call(action) == 0, "word comparison truncated");
    r.rdi = 0;
    uint32_t code{};
    check(call(action) == UINT32_MAX && services::scoped_io::get(memory, error, code) && code == 14,
          "null wait errno");
    r.rsi = 3;
    check(call(action) == UINT32_MAX, "null wake");
    r.rdi = word;
    check(!waits.notify_address(text+1, word, 1) && !waits.notify_address(text, word+8, 1),
          "unrelated address or import woke waiter");
    auto resume = [&](unsigned expected) {
        waits.wake();
        const auto event = waits.next(traps);
        waits.validate(42);
        check(event.thread == expected && call(event) == 0, "wait not completed in order");
    };
    waits.interrupt_wait(threads[1], [&](const auto& e, auto caller) {
        check(e.thread == threads[1] && caller == 42, "wrong interrupted wait");
    });
    check(call(action) == 0, "zero count wake");
    resume(threads[0]);
    check(waits.notify_address(text, word, 1) == 1, "bounded wake");
    // The second wake belongs to the interrupted waiter but cannot enqueue
    // a running handler. Another wake may release the third thread first.
    check(waits.notify_address(text, word, 5) == 1, "remaining waiter");
    resume(threads[2]);
    waits.finish_interrupt(threads[1]);
    resume(threads[1]);
    check(!waits.notify_address(text, word, 1), "duplicate wake");
}

void timed_address_waits() {
    constexpr uint64_t text = 0x400000, word = text + page, error = word + 16, timeout = word + 32;
    auto engine = cpu::unicorn();
    engine->map(text, page, 5);
    engine->map(word, page, 6);
    engine->write(text, std::array<uint8_t, 1>{0xcc});
    auto& memory = engine->memory();
    check(services::scoped_io::put(memory, word, uint64_t{7}), "timed word");
    auto limit = [&](uint32_t us) { check(services::scoped_io::put(memory, timeout, us), "timeout input"); };
    auto thread = [&](uint64_t fs, bool timed) {
        return engine->create({.rip=text, .fs=fs, .rdi=word, .rsi=2, .rdx=7, .r8=timed ? timeout : 0});
    };
    const std::array ids{thread(word+64, true), thread(word+128, false), thread(word+192, true)};
    runtime::Session session(*engine, std::array{ids[0], ids[1]}, 64, 16, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    auto& waits = session.waits;
    const std::array traps{runtime::Trap{text, text+1}};
    auto call = [&](const runtime::Event& e) { return services::scoped_umtx(memory, error, waits, e, 42); };
    auto failed = [&](const runtime::Event& e, uint32_t expected) {
        uint32_t code{};
        check(call(e) == UINT32_MAX && services::scoped_io::get(memory, error, code) && code == expected,
              "timed wait errno");
    };
    const auto first = waits.next(traps);
    auto other = first;
    other.exit.state.r8 = UINT64_MAX;
    failed(other, 14);
    limit(0);
    other = first;
    ++other.exit.state.rdx;
    check(call(other) == 0, "word mismatch must precede timeout");
    failed(first, 60);
    limit(1000000);
    check(!call(first), "timed wait must block");
    const auto second = waits.next(traps);
    check(second.thread == ids[1] && !call(second), "untimed worker cannot progress");
    check(!waits.notify_address(text, word + 8, 1) && waits.notify_address(text, word, 1) == 1,
          "timed wake identity");

    waits.wake();
    const auto resumed = waits.next(traps);
    waits.validate(42);
    check(resumed.thread == ids[0] && call(resumed) == 0, "timed FIFO wake");
    check(waits.notify_address(text, word, 1) == 1, "untimed FIFO wake");
    waits.wake();
    const auto ordinary = waits.next(traps);
    waits.validate(42);
    check(ordinary.thread == ids[1] && call(ordinary) == 0, "untimed FIFO return");
    check(!waits.notify_address(text, word, 1), "duplicate timed notification");

    using namespace std::chrono_literals;
    const services::GuestClock clock(4);
    runtime::Session expiry(*engine, std::array{ids[2]}, 64, 16, std::chrono::steady_clock::now() + 2s);
    auto& timer = expiry.waits;
    const auto third = timer.next(traps);
    limit(1000);
    const auto before = services::GuestClock::steady_now();
    check(!services::scoped_umtx(memory, error, timer, third, 42), "timer must block");
    const auto expired = timer.next(traps);
    timer.validate(42);
    uint32_t code{};
    check(expired.thread == ids[2] && services::GuestClock::steady_now() - before >= 1ms, "early timeout");
    check(services::scoped_umtx(memory, error, timer, expired, 42) == UINT32_MAX &&
          services::scoped_io::get(memory, error, code) && code == 60, "timeout errno");
    check(!timer.notify_address(text, word, 1), "expired timer woke twice");

    // A handler can wait on the same word while its original untimed
    // wait still owns the first position. Only the nested wait can expire.
    runtime::Session nested(*engine, std::array{ids[2]}, 64, 16, std::chrono::steady_clock::now() + 2s);
    auto& interrupted = nested.waits;
    auto original = third;
    original.exit.state.r8 = 0;
    original.exit.state.rsp = word + 256;
    interrupted.sleep_until_ready(original, 11);
    interrupted.interrupt_wait(ids[2], [](const auto&, uint64_t) {});
    interrupted.sleep_on_address(third, 22, 1000);
    check(interrupted.notify_address(text, word, 1) == 1, "original lost its wake");
    const auto inner = interrupted.next(traps);
    interrupted.validate(22);
    check(inner.exit.state.r8 == timeout && interrupted.address_timed_out(), "nested deadline lost");
    interrupted.finish_interrupt(ids[2]);
    interrupted.wake();
    const auto outer = interrupted.next(traps);
    interrupted.validate(11);
    check(!outer.exit.state.r8 && !interrupted.address_timed_out(), "outer wake became a timeout");
}

void scaled_timer() {
    using namespace std::chrono_literals;
    using Host = std::chrono::steady_clock;
    using Guest = services::GuestClock;
    const Guest clock(4);
    constexpr uint64_t text = 0x400000, fs = 0x410000;
    auto engine = cpu::unicorn();
    engine->map(text, page, 5);
    engine->write(text, std::array<uint8_t, 1>{0xcc});
    const auto id = engine->create({.rip=text, .fs=fs});
    runtime::Session session(*engine, std::array{id}, 64, 16, Host::now() + 2s);
    const std::array traps{runtime::Trap{text, text + 1}};
    const auto event = session.waits.next(traps);
    services::Counter counter;
    const auto ticks = counter.read();
    const auto start = Host::now();
    check(session.waits.delay(event, 33, 3000) && !session.has_runnable(), "scaled timer not parked");
    const auto resumed = session.waits.next(traps);
    check(Host::now() - start >= 12ms - 1us, "scaled sleep returned early");
    check(counter.read() - ticks >= services::Counter::frequency() * 3 / 1000, "scaled TSC elapsed");
    check(resumed.thread == id && !session.waits.delay(resumed, 33, 3000), "scaled timer double park");
    session.waits.validate(33);

    services::ScopedEqueue queues;
    auto sleep = event;
    std::atomic_bool cancel{};
    runtime::Session serial(*engine, std::array{id}, 64, 16, Host::now() + 2s);
    serial.bind_cancellation(cancel);
    auto delay = [&](uint32_t us) {
        sleep.exit.state.rdi = us;
        return serial.waits.serialized_wait(sleep, 34, [&] {
            return runtime::kernel_wait(serial.waits, queues, engine->memory(), runtime::KernelWait::sleep, sleep, 34);
        });
    };
    check(!delay(0), "zero sleep failed");
    const auto began = Guest::steady_now();
    check(!delay(500) && !delay(500) && Guest::steady_now() - began >= 1ms,
          "serialized sleep lost guest deadline or skipped second delay");
    unsigned deadlines{};
    const auto target = Guest::steady_now() + 1ms;
    check(!serial.waits.serialized_wait(sleep, 35, [&]() -> std::optional<uint32_t> {
        if (serial.waits.sleep_until(sleep, 35, [&] { ++deadlines; return target; })) return {};
        return 0;
    }) && deadlines == 1 && Guest::steady_now() >= target, "absolute sleep rearmed on retry");
    // This many whole seconds becomes zero if the microsecond delay is
    // narrowed to 32 bits. Cancellation must still interrupt the timer.
    constexpr uint64_t seconds = 1ull << 26;
    check(serial.waits.delay(sleep, 36, seconds * 1000000) && !serial.has_runnable(),
          "whole-second sleep wrapped into a zero delay");
    cancel = true;
    try {
        serial.waits.next(traps);
        throw std::runtime_error("cancelled sleep completed");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "cancelled", "wrong sleep cancellation");
    }
}
}

int main() try {
    once_waiters(false);
    once_waiters(true);
    address_waits();
    timed_address_waits();
    scaled_timer();
    check(services::GuestClock::divisor() == 1, "scaled timer leaked");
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
    std::array<loader::Mapping, 3> images{};
    auto& image = images.front();
    image.bias = text;
    image.module.segments = {{0, 0, code.size(), page, 5}, {page, page, page, page, 6}};
    image.module.tls = loader::Segment{page, page, 8, 16, 4, 16};
    // Module 2 has no TLS. Module 3 needs a second page below the unchanged main block.
    auto& dependency = images[1];
    dependency.bias = 0x600000;
    dependency.module.segments = {{0, 0, code.size(), page, 5}};
    engine->map(dependency.bias, page, 5);
    engine->write(dependency.bias, code);
    auto& library = images.back();
    library.bias = 0x500000;
    library.module.segments = {{0, 0, page, page, 6}};
    library.module.tls = loader::Segment{0, 0, 8, 16, 4, 8192};
    engine->map(text, page, 5);
    engine->write(text, code);
    engine->map(data, page, 6);
    engine->map(callbacks, page, 5);
    constexpr uint64_t seed = 0x123456789abcdeffull;
    engine->write(data, std::bit_cast<Word>(seed));
    engine->map(library.bias, page, 6);
    engine->write(library.bias, std::bit_cast<Word>(~seed));
    ScopedWorkers workers(*engine, images);
    engine->write(data, Word{}); // worker tdata must come from the frozen template
    engine->write(library.bias, Word{});
    services::ScopedThreadAttrs attrs;
    ScopedWorkers::Worker first{}, second{};
    cpu::Registers r{.rdi = data + 8, .rsi = slot, .rdx = text, .rcx = data + 24, .r8 = data + 128};
    const auto& ids = services::scoped_posix_attr_nids;
    check(!attrs.dispatch(ids[0], memory, {.rdi = slot}) &&
          !attrs.dispatch(ids[2], memory, {.rdi = slot, .rsi = 16385}), "attribute setup");
    {
        auto conflict = images;
        conflict[1].bias = 0x200000000ull;
        conflict[1].module.segments = {{0, 0, 0, page, 4}};
        ScopedWorkers blocked(*engine, conflict);
        check(blocked.create(attrs, r, false, first) == 35 && !first.fs && !read(r.rdi),
              "worker stack overlaps dependency");
    }
    auto reject = [&](cpu::Registers bad, uint32_t error) {
        check(workers.create(attrs, bad, true, first) == error && !first.fs && !read(r.rdi),
              "invalid worker published");
    };
    auto bad = r;
    bad.rdx = text + code.size();
    reject(bad, 22);
    bad.rdx = data;
    reject(bad, 22);
    for (auto target : {dependency.bias + code.size(), dependency.bias + page, library.bias, callbacks}) {
        bad.rdx = target;
        reject(bad, 22);
    }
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
        const auto base = workers.tls_layout().resolve(worker.fs, 3, 0);
        check(base == worker.fs - 8192 && !(base % 8192) && read(base) == ~seed && !read(base + 8),
              "bad worker dependency TLS");
        engine->write(base + 8, std::bit_cast<Word>(arg));
        const auto exit = engine->run(worker.thread, 64,
            std::chrono::steady_clock::now() + std::chrono::seconds(2));
        check(exit.reason == cpu::Reason::service && exit.trap_pc == ScopedWorkers::return_trap &&
              exit.state.rip == ScopedWorkers::return_trap + 1 && exit.state.rsp == worker.top &&
              exit.state.fs == worker.fs && exit.state.rax == arg && read(arg) == seed &&
              read(worker.fs - 8) == arg, "worker failed to return");
        return exit.state;
    };
    const auto first_return = run(first, r.rcx);
    check(!attrs.dispatch(ids[10], memory, {.rdi = slot, .rsi = 1}), "set detached");
    const auto old_arg = r.rcx;
    r.rdi += 8;
    r.rcx += 8;
    r.r8 = UINT64_MAX; // unnamed POSIX create must ignore r8
    check(!attrs.dispatch(ids[4], memory, {.rdi = slot, .rsi = 0}) &&
          !attrs.dispatch(ids[6], memory, {.rdi = slot, .rsi = 3}), "explicit scheduling");
    // A POSIX worker may start in a resident dependency with the same
    // per-thread TLS and return trampoline as the main executable.
    r.rdx = dependency.bias;
    check(!workers.create(attrs, r, false, second) && second.policy == 3 && second.priority == 700 &&
          second.detached && second.fs != first.fs &&
          second.thread != first.thread && second.bottom > first.top && read(r.rdi) == second.fs,
          "worker identities");
    const auto second_return = run(second, r.rcx);
    r.rdx = text;
    check(read(first.fs - 8) == old_arg && read(data) == 0 &&
          read(workers.tls_layout().resolve(first.fs, 3, 8)) == old_arg &&
          read(workers.tls_layout().resolve(second.fs, 3, 8)) == r.rcx, "shared TLS");
    auto expect = [](auto call, std::string_view reason) {
        try { call(); } catch (const std::runtime_error& e) {
            if (e.what() == reason) return;
            throw;
        }
        throw std::runtime_error("expected failure");
    };
    // Reuse the guest function as a destructor. Its stores reveal the order,
    // argument and TLS identity, and its return value must not replace the join result.
    ScopedThreadExit exits, second_exits;
    constexpr auto a = data + 1024, b = a + 8, c = b + 8;
    auto add = [&](ScopedThreadExit& queue, uint64_t arg) {
        check(!queue.add(image, {.rdi = text, .rsi = arg, .rdx = data}), "exit registration");
    };
    add(exits, a);
    add(second_exits, c);
    for (const auto addr : std::array<uint64_t, 4>{0, text + code.size(), data, UINT64_MAX})
        expect([&] { exits.add(image, {.rdi = addr}); }, "invalid_thread_exit_target");
    add(exits, b);
    check(exits.size() == 2 && second_exits.size() == 1 && !exits.active() &&
          !read(a) && !read(b) && !read(c), "registration had side effects");
    auto begin = [&](ScopedThreadExit& queue, const auto& worker, const auto& state) {
        return queue.begin(*engine, worker.thread, state, worker.bottom, worker.top, state.rax);
    };
    auto step = [&](ScopedThreadExit& queue, const auto& worker, uint64_t arg) {
        const auto event = engine->run(worker.thread, 64,
            std::chrono::steady_clock::now() + std::chrono::seconds(2));
        check(event.reason == cpu::Reason::service && event.trap_pc == ScopedThreadExit::stop &&
              event.state.fs == worker.fs && read(worker.fs - 8) == arg && read(arg) == seed,
              "destructor did not return on its owning thread");
        return queue.resume(*engine, worker.thread, event.state);
    };
    check(begin(exits, first, first_return) && exits.active(), "exit callbacks did not start");
    checkpoint::Archive archive;
    expect([&] { exits.checkpoint(archive); }, "checkpoint_pending_thread_exit");
    expect([&] { begin(exits, first, first_return); }, "recursive_thread_exit");
    expect([&] { exits.resume(*engine, second.thread, second_return); }, "invalid_thread_exit_return");
    check(!step(exits, first, b) && !read(a) && !read(c), "exit order");
    check(begin(second_exits, second, second_return) && step(second_exits, second, c) == second_return.rax &&
          !second_exits.active() && read(first.fs - 8) == b, "exit queue leaked across threads");
    check(step(exits, first, a) == first_return.rax && !exits.active() && !exits.size() &&
          !begin(exits, first, first_return), "exit callbacks repeated or changed result");
    ScopedThreadExit full;
    for (unsigned i = 0; i < ScopedThreadExit::limit; ++i) add(full, a);
    expect([&] { add(full, a); }, "thread_exit_limit");

    // A pthread_exit import has a RET after the service trap. It must enter
    // the same trampoline without returning to the abandoned caller.
    constexpr auto exit_pc = text + 96, object = data + 1056;
    engine->write(exit_pc, std::array<uint8_t, 2>{0xcc, 0xc3});
    auto explicit_worker = second;
    explicit_worker.thread = engine->create({.rip = exit_pc, .rsp = second.top - 8, .fs = second.fs});
    const auto exit_request = engine->run(explicit_worker.thread, 4,
        std::chrono::steady_clock::now() + std::chrono::seconds(2));
    check(exit_request.reason == cpu::Reason::service && exit_request.trap_pc == exit_pc, "pthread_exit entry");
    add(second_exits, object);
    auto enter = [&](const cpu::Registers& state) {
        return second_exits.begin(*engine, explicit_worker.thread, state,
                                  second.bottom, second.top, 42, true);
    };
    auto forged = exit_request.state;
    forged.rip = exit_pc;
    expect([&] { enter(forged); }, "invalid_thread_exit_entry");
    check(enter(exit_request.state) && step(second_exits, explicit_worker, object) == 42,
          "pthread_exit callback return");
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
    runtime::ServiceIndex traps;
    traps.insert({parent_pc, parent_pc + 1});
    traps.insert({parent_pc + 1, parent_pc + 2});
    traps.insert({ScopedWorkers::return_trap, ScopedWorkers::return_trap + 1});
    std::atomic_bool stop{};
    session.bind_cancellation(stop);
    auto expect_cancel = [&] {
        stop = true;
        expect([&] { session.waits.next(traps); }, "cancelled");
        stop = false;
    };
    expect_cancel();
    const auto pending = session.waits.next(traps);
    check(pending.thread == parent && pending.exit.trap_pc == parent_pc, "parent did not enter");
    add(schedule.select(pending).exits, a);
    check(!session.waits.delay(pending, 33, 0), "zero sleep parked");
    const auto before_sleep = std::chrono::steady_clock::now();
    check(session.waits.delay(pending, 33, 1000) && !session.has_runnable(), "timer did not park");
    // Consume a parked event, then restore only scheduler state. Neither
    // scheduler retry executes guest code or writes guest memory.
    auto check_retry = [&](uint64_t caller) {
        char path[] = "scoped-workers-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "test checkpoint path");
        close(fd);
        check(unlink(path) == 0, "reserve fresh checkpoint path");
        struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
        auto visit = [&](auto& ar) { ar(schedule, workers); };
        checkpoint::Archive{}.save(path, {}, visit);
        add(schedule.select(pending).exits, b);
        // A fresh session must rebuild the pending call and callback owner.
        // The engine stays stopped at the INT3 throughout these retries.
        services::FallbackKernel fresh_kernel(nullptr, parent_fs);
        runtime::Session fresh(*engine, std::array{parent}, 64, 16,
                               std::chrono::steady_clock::now() + std::chrono::seconds(2));
        ScopedSchedule restored(fresh, fresh_kernel, {parent, parent_fs, data, data + page}, bridge, data + 320);
        checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(restored, workers); });
        runtime::WorkerEvidence evidence;
        restored.observe(evidence, true);
        std::ostringstream parked;
        evidence.report(parked);
        check(parked.str().find(R"("origin":"restored","state":"parked")") != std::string::npos,
              "missing restored waiter");
        evidence.boundary(1);
        const auto replay = fresh.waits.next(traps);
        evidence.service(replay.thread, 0);
        std::ostringstream resumed;
        evidence.report(resumed);
        check(resumed.str().find(R"("state":"runnable")") != std::string::npos &&
              resumed.str().find(R"("dispatches":0,)") != std::string::npos &&
              resumed.str().find(R"("saved_resumes":1,)") != std::string::npos,
              "saved waiter counted as fresh CPU work");
        check(replay.thread == parent && replay.exit.trap_pc == parent_pc &&
              restored.select(replay).exits.size() == 1, "fresh session lost parked call");
        fresh.waits.validate(caller);
        const auto first_try = session.waits.next(traps);
        check(first_try.thread == parent && first_try.exit.trap_pc == parent_pc, "wrong parked call");
        session.waits.validate(caller);
        checkpoint::Archive{}.load(path, {}, visit);
        check(schedule.select(pending).exits.size() == 1, "pending destructor checkpoint");
    };
    check_retry(33);
    expect_cancel();
    const auto timer = session.waits.next(traps);
    check(timer.thread == parent && timer.exit.trap_pc == parent_pc &&
          std::chrono::steady_clock::now() - before_sleep >= std::chrono::microseconds(1000) &&
          !session.waits.delay(timer, 33, 1000), "timer resume");
    session.waits.validate(33);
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
    constexpr auto result = data + 400;
    auto join = [&] { return schedule.join(memory, parent_fs, third.fs, result); };
    auto thrd_detach = [&](uint64_t fs) {
        return services::thrd_detach_result(schedule.detach(fs));
    };
    auto kernel_join = [&](uint64_t target) {
        return scoped_worker_result("onNY9Byn-W8", schedule.join(memory, parent_fs, target, result));
    };
    check(kernel_join(0) == 0x80020016u && kernel_join(parent_fs) == 0x8002000bu &&
          kernel_join(UINT64_MAX) == 0x80020003u, "kernel join identity");
    check(schedule.join(memory, parent_fs, 0, result) == 22 &&
          schedule.join(memory, parent_fs, parent_fs, result) == 11 &&
          schedule.join(memory, parent_fs, UINT64_MAX, result) == 3, "join identity");
    expect(join, "scoped_join_wait");
    check(schedule.detach(0) == 22 && schedule.detach(UINT64_MAX) == 3 &&
          schedule.detach(third.fs) == 22, "detach stole a pending join");
    check(thrd_detach(0) == 4 && thrd_detach(UINT64_MAX) == 4 && thrd_detach(third.fs) == 4 &&
          schedule.live_worker(third.fs) && !schedule.live_worker(third.fs)->detached && !read(result),
          "libc detach stole a pending join");
    session.waits.sleep_until_ready(pending, 42);
    ScopedWorkers::Worker fourth{};
    const auto child_arg = r.rcx;
    r.rcx = data + 392;
    check(!workers.create(attrs, r, false, fourth), "competing worker");
    schedule.start(fourth, bridge, data + 320);
    check(schedule.join(memory, fourth.fs, third.fs, result) == 45, "competing join accepted");
    session.waits.wake();
    const auto child = session.waits.next(traps);
    check(child.thread == third.thread, "unrelated wake retried join before worker exit");
    check(child.exit.trap_pc == ScopedWorkers::return_trap &&
          schedule.select(child).error_slot == data + 324 && !read(result) && read(child_arg) == seed,
          "parked parent advanced");
    auto& pending_exits = schedule.select(child).exits;
    constexpr auto older = data + 1088, newer = older + 8;
    add(pending_exits, older);
    add(pending_exits, newer);
    expect([&] { schedule.finish(child.thread, child.exit.state.rax); }, "worker_destructors_pending");
    check(begin(pending_exits, third, child.exit.state), "joined worker exit callback");
    check(!step(pending_exits, third, newer) && !read(older) && !read(result),
          "join or older destructor ran early");
    expect_cancel();
    expect([&] { pending_exits.checkpoint(archive); }, "checkpoint_pending_thread_exit");
    expect([&] { schedule.finish(child.thread, child_arg); }, "worker_destructors_pending");
    check(read(third.fs - 8) == newer && !read(older) && !read(result), "interrupted exit changed TLS or join");
    const auto saved_result = step(pending_exits, third, older);
    check(!pending_exits.active() && !pending_exits.size() && read(newer) == seed &&
          !begin(pending_exits, third, child.exit.state), "joined destructor repeated");
    check(saved_result == child_arg && !read(result), "early worker result publication");
    schedule.finish(child.thread, *saved_result);
    check(schedule.detach(third.fs) == 22, "detach stole completed result from joiner");
    check(schedule.join(memory, fourth.fs, third.fs, result) == 45 && !read(result),
          "completed result stolen from parked joiner");
    check_retry(42);
    expect_cancel();
    const auto retry = session.waits.next(traps);
    check(retry.thread == parent && retry.exit.trap_pc == parent_pc &&
          schedule.select(retry).error_slot == data + 320, "join retry");
    expect([&] { session.waits.validate(41); }, "changed_scoped_return");
    session.waits.validate(42);
    check(!kernel_join(third.fs) && read(result) == child_arg && join() == 3 &&
          kernel_join(third.fs) == 0x80020003u, "join publication");
    check(schedule.detach(third.fs) == 3 && thrd_detach(third.fs) == 4 && read(result) == child_arg,
          "detach accepted joined thread or changed join result");
    engine->set_rax(parent, 0);
    const auto other = session.waits.next(traps);
    check(other.thread == fourth.thread && other.exit.trap_pc == ScopedWorkers::return_trap &&
          schedule.select(other).worker.fs == fourth.fs && other.exit.state.rax == r.rcx,
          "second worker return");
    schedule.finish(other.thread, other.exit.state.rax);
    const auto resumed = session.waits.next(traps);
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
    session.waits.sleep_until_ready(resumed, 43);
    for (bool live : {true, false}) {
        ScopedWorkers::Worker target{};
        check(!workers.create(attrs, r, false, target), "detach worker creation");
        schedule.start(target, bridge, data + 320);
        check(schedule.live_stack(target.bottom) && !schedule.live_stack(target.top), "live stack bounds");
        const auto* owner = schedule.live_worker(target.fs);
        check(owner && thrd_detach(uint32_t(target.fs)) == 4 && !owner->detached,
              "truncated guest handle detached a worker");
        if (live) check(!thrd_detach(target.fs) && thrd_detach(target.fs) == 4 && owner->detached,
                        "detach live thread");
        const auto returned = session.waits.next(traps);
        check(returned.thread == target.thread && returned.exit.trap_pc == ScopedWorkers::return_trap,
              "detach changed worker execution");
        schedule.finish(target.thread, returned.exit.state.rax);
        check(!schedule.live_stack(target.bottom), "retired stack stayed live");
        if (!live) check(!thrd_detach(target.fs), "detach exited thread");
        check(thrd_detach(target.fs) == 4 && schedule.detach(target.fs) == 22 &&
              schedule.join(memory, parent_fs, target.fs, result) == 22 && read(result) == child_arg,
              "detached thread accepted a second owner");
    }
    session.waits.notify_sleepers([&](uint64_t fs) { return conditions.condition_signalled(fs); });
    session.waits.wake();
    expect([&] { session.waits.next(traps); }, "scoped_workers_blocked");
    check(!conditions.dispatch(cond_signal, memory, {.rdi = cond_slot}, third.fs), "signal parked worker");
    session.waits.notify_sleepers([&](uint64_t fs) { return conditions.condition_signalled(fs); });
    session.waits.wake();
    const auto notified = session.waits.next(traps);
    session.waits.validate(43);
    check(notified.thread == parent && !sync(cond_wait), "notified worker did not reacquire");
    services::ScopedEqueue queues;
    const auto& ops = services::scoped_equeue_nids;
    check(!queues.dispatch(ops[0], memory, {.rdi = data + 432, .rsi = data + 440}), "create queue");
    auto idle = resumed;
    idle.exit.state.rdi = read(data + 432);
    const auto handle = idle.exit.state.rdi;
    check(!queues.dispatch(ops[3], memory, {.rdi = handle, .rsi = 9}), "register user event");
    session.waits.sleep_on_queue(idle, 44);
    session.waits.notify_queues(queues);
    session.waits.wake();
    expect([&] { session.waits.next(traps); }, "scoped_workers_blocked");
    check(!queues.dispatch(ops[4], memory, {.rdi = handle, .rsi = 9}), "trigger event");
    session.waits.notify_queues(queues);
    session.waits.wake();
    check(session.waits.next(traps).thread == parent, "missing event wake");
    session.waits.validate(44);
    auto& request = idle.exit.state;
    request.rsi = data + 640;
    request.rdx = 1;
    request.rcx = data + 672;
    request.r8 = data + 680;
    auto receive = [&] { return queues.dispatch(ops[7], memory, request); };
    check(!receive(), "consume previous notification");
    for (uint64_t timeout : {500u, 30000000u}) {
        check(memory.write(request.r8, std::bit_cast<Word>(timeout)) == cpu::CopyResult::ok, "set timeout");
        check(!runtime::kernel_wait(session.waits, queues, memory, runtime::KernelWait::queue, idle, 45), "queue did not park");
        if (timeout > 500) {
            check(!queues.dispatch(ops[4], memory, {.rdi = handle, .rsi = 9}), "timed event");
            session.waits.notify_queues(queues);
            session.waits.wake();
        }
        check(session.waits.next(traps).thread == parent, "missing timed queue wake");
        session.waits.validate(45);
        check(receive() == (timeout == 500 ? 0x8002003cu : 0u) && !queues.has_timed_waits(),
              "timed queue completion");
    }
    runtime::Session serial(*engine, std::array{parent}, 64, 16,
                            std::chrono::steady_clock::now() + std::chrono::seconds(2));
    auto serial_receive = [&] {
        return serial.waits.serialized_wait(idle, 46, [&] {
            return runtime::kernel_wait(serial.waits, queues, memory, runtime::KernelWait::queue, idle, 46);
        });
    };
    check(memory.write(request.r8, std::bit_cast<Word>(uint64_t{500})) == cpu::CopyResult::ok, "timeout");
    check(serial_receive() == 0x8002003cu && !queues.has_timed_waits(), "serialized queue timeout");
    check(!queues.dispatch(ops[4], memory, {.rdi = handle, .rsi = 9}) && !serial_receive(),
          "serialized queue signal");
    session.waits.park(resumed, 43);
    expect([&] { session.waits.next(traps); }, "scoped_workers_blocked");
    // Simulate a delayed notification after restart with the same thread
    // identity. Each launch must wake only its own saved import.
    runtime::Session next_session(*engine, std::array{parent}, 64, 16,
                                  std::chrono::steady_clock::now() + std::chrono::seconds(2));
    next_session.waits.park(resumed, 99);
    session.waits.wake();
    expect([&] { next_session.waits.next(traps); }, "scoped_workers_blocked");
    next_session.waits.wake();
    check(next_session.waits.next(traps).thread == parent, "restart lost its own notification");
    next_session.waits.validate(99);
    for (unsigned i = 6; i < ScopedWorkers::max_workers; ++i)
        check(!workers.create(attrs, r, false, second), "premature worker limit");
    const auto last = second.fs;
    check(workers.create(attrs, r, false, second) == 35 && read(r.rdi) == last &&
          second.fs == last, "worker capacity");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
