#include "runtime/session.hpp"

#include <bit>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

enum class Mode { cancel_launch, cancel_join, stale_join, detach, complete };

void run(uint32_t base, uint32_t tls, Mode mode) {
    auto engine = cpu::unicorn();
    const uint32_t pad = base + 0x4000, output = pad + 64, table = pad + 80;
    const uint32_t entry = base + 0x100, sentinel = base + 0x200;
    const uint32_t construct = base + 0x300, launch = construct + 2, release = launch + 2;
    const uint32_t destroy = release + 2, join = destroy + 2;
    const std::array<Trap, 5> traps{{{construct, construct + 1}, {launch, launch + 1},
                                    {release, release + 1}, {destroy, destroy + 1}, {join, join + 1}}};
    engine->map(base, 4096, 5);
    engine->map(pad, 0x4000, 6);
    auto put = [&](uint64_t address, uint64_t value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes;
        engine->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    require(!word(output) && !word(pad + 32), "dirty guest memory");
    put(pad, table);
    put(table, entry);
    put(pad + 128, pad + 128);
    for (auto trap : traps) engine->write(trap.pc, std::array<uint8_t, 2>{0xcc, 0xc3});

    // Direct CALLs to INT3/RET stubs leave real return addresses on each stack.
    uint32_t pc = base;
    auto emit = [&](std::initializer_list<uint8_t> code) {
        engine->write(pc, {code.begin(), code.size()});
        pc += code.size();
    };
    auto call = [&](uint32_t target) {
        emit({0xe8});
        engine->write(pc, std::bit_cast<std::array<uint8_t, 4>>(target - (pc + 4)));
        pc += 4;
        return pc;
    };
    if (mode == Mode::stale_join) call(join);
    call(construct);
    const auto launched = call(launch);
    emit({0xc6, 0x47, 33, 1}); // parent woke
    call(destroy);
    emit({0x48, 0x8b, 0x3e, 0x31, 0xf6}); // rdi = *output, esi = 0
    const auto joined = call(join);
    emit({0x88, 0x47, 8}); // save join status in the TCB scratch byte
    call(join); // stale handle
    pc = entry;
    emit({0x48, 0x83, 0xec, 8, 0xc6, 0x47, 32, 1}); // align stack, record entry
    const auto released = call(release);
    emit({0xc6, 0x47, 34, 1, 0x48, 0x83, 0xc4, 8, 0xc3}); // finish, unwind, RET

    const bool stale = mode == Mode::stale_join;
    const auto parent = engine->create({base, pad + 0x4000, pad + 128, 7, stale ? tls : pad, 0, stale ? 0u : output});
    Session session(*engine, std::array{parent}, 64, 64,
                    std::chrono::steady_clock::now() + std::chrono::seconds(3));
    auto service = [&](uint32_t target) {
        auto e = session.dispatch(traps);
        require(e.exit.reason == cpu::Reason::service && e.exit.trap_pc == target, "unexpected service");
        return e;
    };
    auto stopped = [](const Event& e, unsigned thread, uint64_t pc) {
        require(e.thread == thread && e.exit.reason == cpu::Reason::stopped && e.exit.state.rip == pc,
                "wrong guest return");
    };
    auto reject_join = [&](const Event& event) {
        try {
            session.join_worker(event);
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) == "unknown_join_worker") return;
            throw;
        }
        throw std::runtime_error("stale join accepted");
    };
    require(!session.completed_joins(), "inherited joins");
    if (stale) return reject_join(service(join));
    session.construct_pad(service(construct).exit.state.rdi);
    const auto start = service(launch);
    session.launch_worker(start, entry, tls, sentinel);
    require(word(output) == tls && word(tls) == tls, "worker identity");
    // A general wake must not complete a directed launch handoff.
    session.waits.wake();
    const auto signal = session.waits.next(traps);
    require(signal.exit.reason == cpu::Reason::service && signal.exit.trap_pc == release,
            "unrelated wake released launch parent");
    require(signal.thread != parent && signal.exit.state.fs == tls && word(pad + 32) == 1 &&
            !word(pad + 24), "guest entry or parent suspension");
    if (mode == Mode::cancel_launch) {
        engine->cancel();
        require(session.dispatch(traps).exit.reason == cpu::Reason::cancelled &&
                !session.completed_joins() && word(pad + 32) == 1, "cancelled worker resumed");
        return;
    }
    session.signal_worker(signal);
    const auto parked = session.dispatch({}, released);
    stopped(parked, signal.thread, released);
    stopped(session.resume_launch(parked, pad), parent, launched);
    require(word(pad + 24) == 1 && word(pad + 32) == 1, "release handshake");
    session.destroy_pad(service(destroy).exit.state.rdi);
    const auto wait = service(join);
    require(word(pad + 32) == 0x101 && !session.completed_joins(), "worker ran before join");
    constexpr auto detach = "L7f7zYwBvZA";
    if (mode == Mode::detach) {
        auto slot = wait;
        slot.exit.state.rdi = pad + 256;
        slot.exit.state.rax = 42;
        require(session.worker_call("5Lf51jvohTQ", slot) == 42, "void destroy changed RAX");
        put(pad + 256, 1);
        try {
            session.worker_call("5Lf51jvohTQ", slot);
            throw std::runtime_error("unowned mutex accepted");
        } catch (const std::runtime_error& e) {
            require(std::string_view(e.what()) == "invalid_mutex_handle", "wrong destroy failure");
        }
        auto invalid = wait;
        invalid.exit.state.rdi = 0;
        require(session.worker_call(detach, invalid) == 4, "null detach accepted");
        auto detached = wait;
        detached.exit.state.rsi = 42; // not an output parameter
        require(!session.worker_call(detach, detached), "detach failed");
        require(session.worker_call(detach, detached) == 4, "duplicate detach accepted");
    } else session.join_worker(wait);
    if (mode == Mode::cancel_join) {
        std::atomic_bool stop{true};
        session.bind_cancellation(stop);
        const auto ticks = session.ticks();
        require(session.dispatch({}, sentinel).exit.reason == cpu::Reason::cancelled &&
                session.ticks() == ticks && !session.completed_joins() && word(pad + 32) == 0x101, "cancelled join completed");
        return;
    }
    const auto done = session.dispatch({}, sentinel);
    stopped(done, signal.thread, sentinel);
    require(word(pad + 32) == 0x10101, "worker body skipped");
    put(tls + 8, 0xff);
    stopped(session.resume_join(done), parent, joined);
    const auto duplicate = service(join);
    require(!word(tls + 8) && session.completed_joins() == 1 && session.switches() == 4, "join result");
    require(session.worker_call(detach, duplicate) == 4, "retired detach accepted");
    reject_join(duplicate);
}
}

int main() try {
    run(0x100000, 0x400000, Mode::cancel_launch);
    run(0x100000, 0x400000, Mode::cancel_join);
    run(0x100000, 0x400000, Mode::stale_join);
    run(0x100000, 0x400000, Mode::detach);
    run(0x100000, 0x400000, Mode::complete);
    run(0x200000, 0x600000, Mode::complete);
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
