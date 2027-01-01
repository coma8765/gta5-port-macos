#include "scoped_schedule.hpp"
#include "checkpoint/archive.hpp"
#include "scoped_growth.hpp"
#include "scoped_signal.hpp"
#include "scoped_catch.hpp"
#include "scoped_entry.hpp"
#include "services/scoped_cxx_lifetime.hpp"
#include "services/scoped_posix.hpp"
#include "scoped_np_callbacks.hpp"
#include "services/batch6.hpp"
#include "runtime/session.hpp"

#include <chrono>
#include <iostream>
#include <string_view>

using namespace ps5;
using runtime::live_profile::ScopedCallbacks;
using runtime::live_profile::ScopedGrowth;

namespace {
constexpr uint64_t entry = 0x400000, outer = entry + 0x100, inner = 0x71000000;
constexpr uint64_t stack = 0x500000, top = stack + 4096;
constexpr uint64_t first = 0x70003000, second = first + 16;

void check(bool valid, const char* reason) {
    if (!valid) throw std::runtime_error(reason);
}

void reject(std::string_view expected, auto invoke) {
    try {
        invoke();
    } catch (const std::runtime_error& e) {
        if (expected == e.what()) return;
        throw;
    }
    throw std::runtime_error("invalid callback accepted");
}

void put(cpu::Engine& engine, uint64_t address, uint64_t value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
}

void stub(cpu::Engine& engine, uint64_t pc) {
    engine.write(pc, std::array<uint8_t, 2>{0xcc, 0xc3});
}

void limits() {
    auto engine = cpu::unicorn();
    engine->map(first, 4096, 5);
    engine->map(stack, 4096, 6);
    engine->map(entry, 4096, 5);
    ScopedCallbacks callbacks;
    for (unsigned i = 0; i <= 16; ++i) {
        const auto pc = first + 16 * i;
        stub(*engine, pc);
        callbacks.install(*engine, pc, entry + i);
    }
    auto enter = [&](unsigned i, unsigned level) {
        const auto sp = top - 8 - 32 * level;
        put(*engine, sp, entry + 32);
        callbacks.enter(first + 16 * i, {first + 16 * i + 1, sp, stack}, entry + 32);
    };
    enter(0, 0);
    reject("recursive_scoped_callback", [&] { enter(0, 1); });
    reject("invalid_scoped_callback_nesting", [&] { enter(1, 0); });
    for (unsigned i = 1; i < 16; ++i) enter(i, i);
    reject("scoped_callback_depth", [&] { enter(16, 16); });

    // Invalid aligned allocations bypass guest code without pushing a frame.
    // Check both synchronous error returns and one forwarded allocation.
    constexpr uint64_t guarded = first + 0x300;
    stub(*engine, guarded);
    ScopedCallbacks initial, bridge;
    initial.install(*engine, guarded, outer, true);
    bridge.inherit_slots(initial);
    check(bridge.checks_arguments(guarded) && !bridge.checks_arguments(first), "allocator guard");
    engine->write(outer, std::array<uint8_t, 6>{0xb8,42,0,0,0,0xc3});
    engine->write(entry, std::array<uint8_t, 6>{0xe8,0,0,0,0,0xcc});
    engine->write(entry + 1, std::bit_cast<std::array<uint8_t, 4>>(int32_t(guarded-entry-5)));
    for (auto result : std::array<uint64_t, 3>{0, 22, UINT64_MAX}) {
        const auto thread = engine->create({entry, top, stack});
        runtime::Session session(*engine, std::array{thread}, 4, 64,
                                 std::chrono::steady_clock::now() + std::chrono::seconds(2));
        const runtime::Trap traps[]{{guarded, guarded+1}, {guarded+14, guarded+15}, {entry+5, entry+6}};
        const auto start = session.dispatch(traps);
        check(start.exit.trap_pc == guarded, "allocator entry");
        engine->set_rax(thread, result);
        if (result == UINT64_MAX) {
            bridge.enter(guarded, start.exit.state, entry+5);
            const auto returned = session.dispatch(traps);
            check(bridge.finish(returned.exit.trap_pc, returned.exit.state, engine->memory()), "allocator callback");
        }
        const auto done = session.dispatch(traps);
        check(done.exit.trap_pc == entry+5 && done.exit.state.rsp == top && !bridge.active() &&
              done.exit.state.rax == (result == UINT64_MAX ? 42 : result), "allocator guard return");
    }
}

void typed_catch(bool empty_site, bool cleanup = false) {
    using namespace runtime::live_profile;
    using services::Heap;
    constexpr uint64_t meta = entry + 8192, child = entry + 256, pad = entry + 64, trampoline = entry + 512;
    constexpr uint64_t type = meta + 512, type_slot = meta + 544, personality = meta + 552;
    constexpr uint64_t simple = meta + 64, typed = meta + 96, inner_fde = meta + 160;
    constexpr uint64_t outer_fde = meta + 208, table = meta + 288, inner_table = meta + 320;
    auto e = cpu::unicorn();
    e->map(entry, 4096, 5);
    e->map(meta, 4096, 4);
    e->map(stack, 4096, 6);
    e->map(Heap::base, 4096, 6);
    auto& memory = e->memory();
    auto bytes = [&](uint64_t at, std::initializer_list<uint8_t> data) {
        e->write(at, std::span(data.begin(), data.size()));
    };
    auto dword = [&](uint64_t at, uint32_t value) {
        e->write(at, std::bit_cast<std::array<uint8_t, 4>>(value));
    };
    loader::Plan plan;
    auto& image = plan.modules.emplace_back();
    image.name = "guest.prx";
    image.bias = entry;
    image.module.segments = {{0, 0, 4096, 4096, 5}, {4096, meta-entry, 4096, 4096, 4}};
    image.module.eh_frame_hdr = loader::Segment{4096, meta-entry, 28, 28, 4};
    image.module.relative.push_back({type_slot-entry, int64_t(type-entry)});
    auto& binding = plan.bindings.emplace_back();
    binding.module = image.name;
    binding.symbol = services::gxx_personality_nid;
    binding.required.module = "libc.prx";
    binding.target = personality;
    binding.value = binding.selected.emplace().address = first;
    put(*e, personality, first);
    put(*e, type_slot, type);

    // Generated version 1 header and zR / zPLR records. The child saves
    // RBX and changes it. Catching in the caller must restore its value.
    dword(meta, 0x3b031b01);
    dword(meta+4, simple-meta-4);
    dword(meta+8, 2);
    dword(meta+12, uint32_t(entry-meta));
    dword(meta+16, outer_fde-meta);
    dword(meta+20, uint32_t(child-meta));
    dword(meta+24, inner_fde-meta);
    dword(simple, 20);
    bytes(simple+8, {1,'z','R',0,1,0x78,16,1,0x1b,12,7,8,0x90,1});
    dword(typed, 28);
    bytes(typed+8, {1,'z','P','L','R',0,1,0x78,16,7,0x9b});
    dword(typed+19, personality-typed-19);
    bytes(typed+23, {0x1b,0x1b,12,7,8,0x90,1});
    for (bool handler : {false, true}) {
        const auto fde = handler ? outer_fde : inner_fde;
        const bool lsda = handler || empty_site;
        dword(fde, 28);
        dword(fde+4, fde+4-(lsda ? typed : simple));
        dword(fde+8, uint32_t((handler ? entry : child)-fde-8));
        dword(fde+12, 96);
        bytes(fde+16, {uint8_t(lsda ? 4 : 0)});
        if (lsda) dword(fde+17, (handler ? table : inner_table)-fde-17);
        bytes(fde+(lsda ? 21 : 17), {0x41,14,16,0x86,2,0x43,13,6,0x83,3});
    }
    bytes(table, {0xff,0x9b,13,1,4,0,48,64,1,1,0,0});
    dword(table+12, type_slot-table-12);
    e->write(trampoline, ScopedCatch::code);
    bytes(entry, {0x55,0x48,0x89,0xe5,0x53,0x41,0x54,0x48,0x83,0xec,16,0xbb,42,0,0,0,0xe8});
    dword(entry+17, child-entry-21);
    bytes(child, {0x55,0x48,0x89,0xe5,0x53,0x48,0x83,0xec,8,0xbb,9,0,0,0,0xe8});
    dword(child+15, 64-19);
    stub(*e, child+64);
    stub(*e, pad);
    const auto thread = e->create({.rip=entry, .rsp=top-8, .fs=stack, .rsi=type});
    auto run = [&](uint64_t pc) {
        const auto event = e->run(thread, 96, std::chrono::steady_clock::now() + std::chrono::seconds(2));
        check(event.reason == cpu::Reason::service && event.trap_pc == pc, "wrong guest exception trap");
        return event.state;
    };
    const auto r = run(child+64);
    auto find = [&](auto regs) {
        return ScopedCatchTable(image, plan, memory).find(regs, e->jump_state(thread), child+19, stack, top).front();
    };
    if (empty_site) {
        // Missing coverage and an action with no landing remain terminal.
        bytes(inner_table, {0xff,0x9b,13,1,4,24,24,0,0});
        reject("unsupported_guest_cleanup", [&] { find(r); });
        bytes(inner_table+5, {0,48,48,0});
        check(find(r).landing == child+48 && !find(r).selector, "missing cleanup landing");
        auto mismatch = r;
        ++mismatch.rsi;
        reject("unsupported_guest_catch_type", [&] { find(mismatch); });
        bytes(inner_table+7, {0,1});
        reject("unsupported_guest_cleanup", [&] { find(r); });
        // Only the explicit no-action range covers this call.
        bytes(inner_table+7, {0,0});
    }
    const auto selected = find(r);
    check(selected.sp == top-48 && selected.bp == top-16 && selected.bx == 42 && selected.landing == pad &&
          selected.selector == 1, "bad guest exception restore");
    auto wrong = r;
    ++wrong.rsi;
    reject("unsupported_guest_catch_type", [&] { find(wrong); });
    wrong = r;
    wrong.rbp = top;
    reject("unsupported_guest_unwind_record", [&] { find(wrong); });
    // A cleanup without a provable handler runs off the validated frame chain.
    bytes(table+8, {0});
    reject("unsupported_guest_unwind_record", [&] { find(r); });
    bytes(table+8, {1});
    dword(table+12, UINT32_MAX/2);
    reject("unbacked_guest_unwind_data", [&] { find(r); });
    dword(table+12, type_slot-table-12);
    put(*e, personality, first+1);
    reject("unsupported_guest_unwind_record", [&] { find(r); });
    put(*e, personality, first);
    image.module.segments.back().flags = 6;
    reject("unbacked_guest_unwind_data", [&] { find(r); });
    image.module.segments.back().flags = 4;
    constexpr uint64_t token = Heap::base;
    ScopedCatch unwind;
    if (cleanup) {
        bytes(inner_table+7, {48,0});
        // The guest passes its landing token in RDI to _Unwind_Resume.
        bytes(child+48, {0x48,0x89,0xc7,0xe8});
        dword(child+52, 80-56);
        const auto resume = std::ranges::find_if(scoped_calls, [](auto c) {
            return c.nid == services::unwind_resume_nid;
        });
        check(resume != scoped_calls.end() && !scoped_detail::returning(resume->pc, &plan),
              "standalone resume must remain terminal");
        auto& bound = plan.bindings.emplace_back();
        bound.symbol = services::scoped_catch_nids.front();
        bound.required.module = "libc.prx";
        bound.required.kind = loader::SymbolKind::function;
        bound.value = bound.selected.emplace().address = child+64;
        bound.decision = loader::BindingDecision::bound;
        check(scoped_detail::returning(resume->pc, &plan), "missing cleanup resume return");
        e->write(child+80, scoped_detail::service_stub(resume->pc, &plan));
    }
    unwind.transfer(*e, thread, r, child+19, stack, top, token, trampoline, image, plan);
    if (cleanup) {
        const auto state = run(child+80);
        check(unwind.cleaning(thread) && state.rdi == token && !state.rdx, "wrong cleanup state");
        auto resume = [&](auto regs) { unwind.resume(*e, thread, regs, stack, top, trampoline, image); };
        auto invalid = state;
        ++invalid.rdi;
        reject("invalid_guest_unwind_resume", [&] { resume(invalid); });
        invalid = state;
        ++invalid.fs;
        reject("invalid_guest_unwind_resume", [&] { resume(invalid); });
        resume(state);
        reject("unsupported_libc_unwind_resume", [&] { resume(state); });
    }
    check(!unwind.cleaning(thread), "unfinished cleanup");
    const auto done = run(pad);
    check(done.rax == token && done.rdx == 1 && done.rsp == selected.sp && done.rbp == selected.bp &&
          e->jump_state(thread).rbx == 42, "wrong guest landing state");
}

enum class SignalWait { address, mutex, ready_mutex };
void signal_wait(bool during, bool runnable = false, SignalWait wait = SignalWait::address) {
    using namespace services::scoped_posix;
    const bool mutex = wait != SignalWait::address;
    using namespace runtime::live_profile;
    constexpr uint64_t trampoline = first + 0x380, stop = ScopedSignal::stop(trampoline);
    auto engine = cpu::unicorn();
    engine->map(entry, 4096, 5);
    engine->map(first, 4096, 5);
    engine->map(stack, 4096, 6);
    stub(*engine, first);
    stub(*engine, outer);
    ScopedSignal::install(*engine, trampoline);
    engine->write(entry, std::array<uint8_t, 6>{0xe8,0,0,0,0,0xcc});
    engine->write(entry + 1, std::bit_cast<std::array<uint8_t, 4>>(int32_t(first - (entry + 5))));
    const auto thread = engine->create({.rip=entry, .rsp=top, .fs=stack, .rdi=stack+8, .rsi=2});
    runtime::Session session(*engine, std::array{thread}, 8, 64,
                             std::chrono::steady_clock::now() + std::chrono::seconds(2));
    const runtime::Trap traps[]{{first, first + 1}, {outer, outer + 1}, {stop, stop + 1}, {entry + 5, entry + 6}};
    auto& waits = session.waits;
    auto& memory = engine->memory();
    auto run = [&](uint64_t pc) {
        auto event = waits.next(traps);
        check(event.thread == thread && event.exit.reason == cpu::Reason::service &&
              event.exit.trap_pc == pc, "wrong signal trap");
        return event;
    };
    ScopedSignal signals;
    auto enter = [&](const runtime::Event& e, uint64_t link) {
        signals.enter(*engine, thread, e.exit.state, link, stack, top, trampoline, outer);
    };
    auto start = run(first);
    reject("unsupported_guest_signal_target", [&] { waits.interrupt_wait(thread, enter); });
    unsigned deliveries{};
    auto deliver = [&](uint64_t handler) {
        check(handler == outer && ++deliveries == 1, "wrong or duplicate signal");
        waits.interrupt_wait(thread, enter);
    };
    auto request = [&] {
        signals.request(thread, stack, outer, waits.runnable_for_signal(thread), deliver);
    };
    if (runnable) {
        request();
        request();
        check(!deliveries && signals.active() && signals.active(thread), "runnable signal lost");
        signals.parked(thread + 1, stack, deliver);
        reject("invalid_guest_signal_owner", [&] { signals.parked(thread, stack + 4096, deliver); });
        check(!deliveries && signals.active(thread), "signal owner changed");
    }
    services::ScopedPosix posix;
    constexpr uint64_t owner = stack + 4096;
    if (mutex) {
        check(!posix.dispatch(mutex_lock, memory, start.exit.state, owner), "initial lock");
        reject("scoped_lock_wait", [&] { posix.dispatch(mutex_lock, memory, start.exit.state); });
        waits.park(start, entry + 5);
        if (wait == SignalWait::ready_mutex) waits.wake();
    } else waits.sleep_until_ready(start, entry + 5);
    reject("invalid_guest_signal_entry", [&] { enter(start, entry); });
    if (!runnable) request();
    signals.parked(thread, stack, deliver);
    request();
    check(deliveries == 1, "signal not delivered at wait");
    reject("unsupported_guest_signal_target", [&] { waits.interrupt_wait(thread, enter); });
    std::set<unsigned> active{thread};
    auto archive = [](auto&...) {};
    reject("checkpoint_interrupted_wait", [&] { waits.checkpoint(archive, active, [](auto) { return stack; }); });
    const auto call = run(outer).exit.state;
    check(call.rdi == 30 && call.rsi == call.rsp + 8 && !(call.rsi % 16) &&
          signals.accepts(thread, call, ScopedSignal::link(trampoline)) &&
          !signals.accepts(thread + 1, call, ScopedSignal::link(trampoline)), "signal handler ABI");
    auto word = [&](uint64_t offset) {
        std::array<uint8_t, 8> bytes{};
        check(memory.read(call.rsi + offset, bytes) == cpu::CopyResult::ok, "signal context inaccessible");
        return std::bit_cast<uint64_t>(bytes);
    };
    check(word(0x48) == stack+8 && word(0xe0) == first+1 && word(0xf8) == top-8 &&
          word(0x108) == 0x480 && word(0x480) == stack, "wrong interrupted context");
    auto wake = [&] {
        check(waits.notify_address(first, stack+8, 1) == 1 && !waits.notify_address(first, stack+8, 1),
              "missed or duplicate signal wake");
        waits.wake();
    };
    if (during) wake();
    if (mutex) waits.wake();
    const auto result = run(stop).exit.state;
    reject("unsolicited_guest_signal_return", [&] { signals.finish(memory, thread + 1, result); });
    put(*engine, call.rsi + 0xe0, entry);
    reject("unsupported_guest_signal_context_change", [&] { signals.finish(memory, thread, result); });
    put(*engine, call.rsi + 0xe0, first + 1);
    put(*engine, call.rsp, entry);
    reject("invalid_guest_signal_return", [&] { signals.finish(memory, thread, result); });
    put(*engine, call.rsp, ScopedSignal::link(trampoline));
    signals.finish(memory, thread, result);
    waits.finish_interrupt(thread);
    waits.wake();
    if (!during && !mutex) {
        reject("scoped_workers_blocked", [&] { waits.next(traps); });
        wake();
    }
    auto resumed = run(first);
    waits.validate(entry + 5);
    check(waits.resumed() && !signals.active() && resumed.exit.state.rdi == stack+8, "lost interrupted wait");
    if (mutex) {
        reject("scoped_lock_wait", [&] { posix.dispatch(mutex_lock, memory, resumed.exit.state); });
        waits.park(resumed, entry + 5);
        check(!posix.dispatch(mutex_unlock, memory, start.exit.state, owner), "owner unlock");
        waits.wake();
        resumed = run(first);
        waits.validate(entry + 5);
        check(!posix.dispatch(mutex_lock, memory, resumed.exit.state), "lock after owner release");
    }
    engine->set_rax(thread, 0);
    auto done = run(entry + 5);
    check(done.exit.state.rsp == top && !done.exit.state.rax, "lost guest signal caller");
}

void np_notifications() {
    using namespace runtime::live_profile;
    constexpr uint64_t trampoline = first + 0x200, stop = ScopedNotification::stop(trampoline);
    constexpr uint64_t user = 0x123456789abcdef0, reach = outer + 32;
    auto engine = cpu::unicorn();
    engine->map(entry, 4096, 5);
    engine->map(first, 4096, 5);
    engine->map(stack, 4096, 6);
    stub(*engine, first);
    ScopedNotification::install(*engine, trampoline);
    engine->write(entry, std::array<uint8_t, 1>{0xe8});
    engine->write(entry + 1, std::bit_cast<std::array<uint8_t, 4>>(int32_t(first - (entry + 5))));
    engine->write(entry + 5, std::array<uint8_t, 1>{0xcc});
    // Both guest callbacks return zero in AL. A void callback ignores it.
    for (auto pc : {outer, reach}) engine->write(pc, std::array<uint8_t, 4>{0xcc, 0x31, 0xc0, 0xc3});
    const auto thread = engine->create({entry, top, stack});
    runtime::Session session(*engine, std::array{thread}, 6, 64,
                             std::chrono::steady_clock::now() + std::chrono::seconds(2));
    const runtime::Trap traps[]{{first, first + 1}, {outer, outer + 1}, {reach, reach + 1},
                                {stop, stop + 1}, {entry + 5, entry + 6}};
    auto run = [&](uint64_t pc) {
        const auto event = session.dispatch(traps);
        check(event.thread == thread && event.exit.reason == cpu::Reason::service &&
              event.exit.trap_pc == pc, "wrong NP trap");
        return event.exit.state;
    };
    services::ScopedNpManager manager;
    services::Batch6 batch;
    services::ScopedOffline offline;
    auto& memory = engine->memory();
    check(!batch.session6("hw5KNqAAels", memory, {.rdi=reach, .rsi=user+1}, manager, offline) &&
          manager.dispatch("qQJfO8HAiaY", memory, {.rdi=outer, .rsi=user}) == 1, "NP registration");
    ScopedNpCallbacks notifications;
    auto advance = [&](auto regs, bool resume) {
        return notifications.advance(manager, *engine, thread, regs, entry + 5, stack, top, trampoline,
                                     resume, [](uint64_t pc) { return pc == outer || pc == reach; });
    };
    const auto start = run(first);
    check(advance(start, false), "missing NP state");
    for (auto pc : {outer, reach}) {
        const auto call = run(pc);
        check(call.rdi == services::ScopedUser::initial_user && call.rsi == (pc == outer) &&
              call.rdx == user + (pc == reach) && call.rsp == start.rsp - 32, "NP callback ABI");
        check(notifications.accepts(thread, call, ScopedNotification::callback_link(trampoline)) &&
              !notifications.accepts(thread + 1, call, ScopedNotification::callback_link(trampoline)), "NP callback ownership");
        auto result = run(stop);
        auto stale = result;
        ++stale.fs;
        reject("invalid_np_callback_return", [&] { advance(stale, true); });
        check(advance(result, true) == (pc == outer), "NP callback order");
    }
    check(!notifications.active() && !advance(start, false), "NP callback repeated");
    reject("unsolicited_np_callback_return", [&] { advance(start, true); });
    engine->set_rax(thread, 0);
    check(run(entry + 5).rsp == top, "NP caller link lost");
    check(manager.dispatch("qQJfO8HAiaY", memory, {.rdi=stack}) == 2, "NP target registration");
    reject("invalid_np_callback_target", [&] { advance(start, false); });
}

void growth(bool success) {
    constexpr uint64_t trampoline = first + 0x100, stop = ScopedGrowth::stop(trampoline);
    constexpr uint64_t dcb = 0x9000000000, user = 0x123456789abcdef0;
    constexpr uint32_t requested = 0x80000005;
    auto engine = cpu::unicorn();
    engine->map(entry, 4096, 5);
    engine->map(first, 4096, 5);
    engine->map(stack, 4096, 6);
    engine->map(dcb, 4096, 6);
    stub(*engine, first);
    ScopedGrowth::install(*engine, trampoline);
    engine->write(entry, std::array<uint8_t, 1>{0xe8});
    engine->write(entry + 1, std::bit_cast<std::array<uint8_t, 4>>(int32_t(first - (entry + 5))));
    engine->write(entry + 5, std::array<uint8_t, 1>{0xcc});
    // Pause inside the guest callback to inspect its ABI. Return a dirty
    // upper byte in both cases so the bool result depends only on AL.
    engine->write(outer, std::array<uint8_t, 7>{0xcc, 0xb8, uint8_t(success), 0xff, 0, 0, 0xc3});
    const auto thread = engine->create({entry, top, stack});
    runtime::Session session(*engine, std::array{thread}, 4, 64,
                             std::chrono::steady_clock::now() + std::chrono::seconds(2));
    const runtime::Trap traps[]{{first, first + 1}, {outer, outer + 1},
                                {stop, stop + 1}, {entry + 5, entry + 6}};
    auto run = [&](uint64_t pc) {
        const auto event = session.dispatch(traps);
        check(event.thread == thread && event.exit.reason == cpu::Reason::service &&
              event.exit.trap_pc == pc && event.exit.state.rip == pc + 1, "wrong growth trap");
        return event.exit.state;
    };
    ScopedGrowth frame;
    const auto start = run(first);
    reject("invalid_agc_growth_entry", [&] {
        frame.enter(*engine, thread, start, entry + 5, start.rsp - 24, top,
                    trampoline, outer, dcb, requested, user);
    });
    frame.enter(*engine, thread, start, entry + 5, stack, top, trampoline, outer, dcb, requested, user);
    check(frame.active(), "growth frame missing");
    const auto call = run(outer);
    check(call.rsp == start.rsp - 32 && call.fs == stack && call.rdi == dcb &&
          call.rsi == requested && call.rdx == user, "wrong growth callback arguments");
    const auto result = run(stop);
    check(result.rsp == start.rsp && result.rax == 0xff00u + success, "bad growth return");
    auto stale = result;
    ++stale.fs;
    reject("invalid_agc_growth_return", [&] { frame.finish(engine->memory(), stale); });
    auto finish = [&] { frame.finish(engine->memory(), result); };
    if (success) finish();
    else reject("agc_growth_failed", finish);
    check(!frame.active(), "growth frame still active");
    reject("invalid_agc_growth_return", finish);
    std::array<uint8_t, 8> link{};
    engine->read(start.rsp, link);
    check(std::bit_cast<uint64_t>(link) == entry + 5, "growth caller link lost");
    if (!success) return;
    engine->set_rax(thread, dcb + 64);
    const auto after = run(entry + 5);
    check(after.rsp == top && after.fs == stack && after.rax == dcb + 64, "growth caller state lost");
}

void execute(bool tail, const char* restore = nullptr) {
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    engine->map(entry, 4096, 5);
    engine->map(inner, 4096, 5);
    engine->map(stack, 4096, 6);
    engine->map(first, 4096, 5);
    stub(*engine, first);
    stub(*engine, second);
    stub(*engine, second + 16);
    ScopedCallbacks initial;
    for (auto pc : {first - 16, first + 1, first + 4096, UINT64_MAX})
        reject("invalid_scoped_callback_slot", [&] { initial.install(*engine, pc, outer); });
    for (auto target : std::array<uint64_t, 4>{0, first, 1ull << 31, UINT64_MAX})
        reject("invalid_scoped_callback_target", [&] { initial.install(*engine, first, target); });
    reject("invalid_scoped_callback_stub", [&] { initial.install(*engine, first + 64, outer); });
    engine->write(first + 15, std::array<uint8_t, 1>{0xcc});
    reject("invalid_scoped_callback_stub", [&] { initial.install(*engine, first, outer); });
    std::array<uint8_t, 16> before{};
    engine->read(first, before);
    check(before[0] == 0xcc && before[1] == 0xc3 && before[15] == 0xcc && !initial.installed(first),
          "rejected install changed slot");
    engine->write(first + 15, std::array<uint8_t, 1>{0});

    // Real guest calls exercise both signs of rel32. The inner callback
    // returns a marker in RAX. The outer guest consumes it before returning.
    auto branch = [&](uint64_t pc, uint64_t target, uint8_t op) {
        engine->write(pc, std::array<uint8_t, 1>{op});
        const auto delta = int32_t(int64_t(target) - int64_t(pc + 5));
        engine->write(pc + 1, std::bit_cast<std::array<uint8_t, 4>>(delta));
    };
    branch(entry, first, 0xe8);
    engine->write(entry + 5, std::array<uint8_t, 1>{0xcc});
    constexpr auto service = second + 16;
    if (tail) {
        branch(outer, second, 0xe9); // callback -> callback
        branch(inner, service, 0xe9); // callback -> ordinary service
    } else {
        engine->write(outer, std::array<uint8_t, 4>{0x48, 0x83, 0xec, 8});
        branch(outer + 4, second, 0xe8);
        engine->write(outer + 9, std::array<uint8_t, 7>{0x48, 0x83, 0xc4, 8, 0xff, 0xc0, 0xc3});
        engine->write(inner, std::array<uint8_t, 6>{0xb8, 41, 0, 0, 0, 0xc3});
    }
    initial.install(*engine, first, outer);
    initial.install(*engine, second, inner);
    check(initial.installed(first) && initial.installed(second) && !initial.installed(first + 14),
          "invalid install registry");
    reject("invalid_scoped_callback_slot", [&] { initial.install(*engine, first, outer); });
    reject("unsolicited_scoped_callback_return", [&] { initial.finish(first + 14, {}, memory); });
    check(!initial.finish(first, {}, memory) && !initial.finish(0, {}, memory), "claimed unrelated trap");

    const auto thread = engine->create({entry, top, stack, 7});
    runtime::Session session(*engine, std::array{thread}, 4, 64,
                             std::chrono::steady_clock::now() + std::chrono::seconds(2));
    const runtime::Trap traps[]{{first, first + 1}, {first + 14, first + 15},
                                {second, second + 1}, {second + 14, second + 15},
                                {service, service + 1}, {entry + 5, entry + 6}};
    auto run = [&](uint64_t expected) {
        const auto event = session.dispatch(traps);
        check(event.thread == thread && event.exit.reason == cpu::Reason::service &&
              event.exit.trap_pc == expected && event.exit.state.rip == expected + 1, "wrong guest trap");
        return event.exit.state;
    };
    services::FallbackKernel kernel(nullptr, stack);
    runtime::live_profile::ScopedSchedule contexts(session, kernel, {thread, stack, stack, top}, initial, stack);
    auto visit = [&](auto& ar) {
        engine->checkpoint_state(ar);
        ar(contexts, kernel);
    };
    if (restore) {
        checkpoint::Archive{}.load(restore, {}, visit);
        for (auto pc : {second + 14, first + 14}) {
            auto event = session.waits.next(traps);
            auto& bridge = contexts.select(event).bridge;
            check(event.exit.trap_pc == pc && bridge.finish(pc, event.exit.state, memory),
                  "restored callback order");
        }
        const auto after = run(entry + 5);
        check(after.rsp == top && after.rax == 42 && after.fs == stack, "restored caller state");
        return;
    }
    const auto entry_event = session.waits.next(traps);
    check(entry_event.thread == thread && entry_event.exit.trap_pc == first, "wrong outer trap");
    auto& callbacks = contexts.select(entry_event).bridge;
    const auto start = entry_event.exit.state;
    check(start.rsp == top - 8 && start.rax == 7, "bad outer call");
    reject("invalid_scoped_callback_slot", [&] { callbacks.install(*engine, second + 16, inner); });
    reject("invalid_scoped_callback_entry", [&] { callbacks.enter(first, start, entry + 6); });
    callbacks.enter(first, start, entry + 5);
    const auto nested = run(second);
    check(nested.rsp == top - (tail ? 24 : 40) && nested.rax == 7, "bad nested call");
    check(callbacks.accepts_tail(nested, first + 10) == tail, "wrong tail classification");
    check(callbacks.accepts_nested_call(nested) == !tail, "wrong nested service classification");
    if (tail) {
        auto wrong = nested;
        ++wrong.fs;
        check(!callbacks.accepts_tail(wrong, first + 10), "foreign FS accepted");
        reject("invalid_scoped_callback_nesting", [&] { callbacks.enter(second, wrong, first + 10); });
        wrong = nested;
        wrong.rsp -= 16;
        put(*engine, wrong.rsp, first + 10);
        check(!callbacks.accepts_tail(wrong, first + 10), "copied return link accepted");
        reject("invalid_scoped_callback_nesting", [&] { callbacks.enter(second, wrong, first + 10); });
        put(*engine, nested.rsp, outer + 9);
        check(!callbacks.accepts_tail(nested, first + 10) && !callbacks.accepts_nested_call(nested), "changed link accepted");
        reject("invalid_scoped_callback_nesting", [&] { callbacks.enter(second, nested, outer + 9); });
        put(*engine, nested.rsp, first + 10);
        put(*engine, start.rsp, entry);
        check(!callbacks.accepts_tail(nested, first + 10), "changed caller accepted");
        put(*engine, start.rsp, entry + 5);
    }
    const auto caller = tail ? first + 10 : outer + 9;
    callbacks.enter(second, nested, caller);
    callbacks.validate_owner(nested.fs);
    reject("checkpoint_callback_owner", [&] { callbacks.validate_owner(nested.fs + 1); });
    if (tail) {
        const auto ordinary = run(service);
        check(callbacks.accepts_tail(ordinary, second + 10) &&
              !callbacks.accepts_tail(ordinary, first + 10) && !callbacks.accepts_tail(nested, first + 10),
              "tail continuation was not exclusive to innermost frame");
        engine->set_rax(thread, 42);
    }
    // Both callback frames are live. Rebuild the engine and slot ownership
    // from scratch and execute both guest returns before resuming this run.
    if (!tail) {
        char path[] = "scoped-callback-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "callback checkpoint path");
        close(fd);
        check(unlink(path) == 0, "reserve callback checkpoint");
        struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
        checkpoint::Archive{}.save(path, {}, visit);
        execute(false, path);
    }
    const auto reply = run(second + 14);
    check(reply.rax == (tail ? 42 : 41), "nested result lost");
    auto bad = reply;
    auto invalid = [&] {
        reject("invalid_scoped_callback_return", [&] { callbacks.finish(second + 14, bad, memory); });
    };
    bad.rsp += 16;
    invalid();
    bad = reply;
    ++bad.fs;
    invalid();
    bad = reply;
    ++bad.rip;
    invalid();
    bad = reply;
    reject("invalid_scoped_callback_return", [&] { callbacks.finish(first + 14, reply, memory); });
    auto other = cpu::unicorn();
    reject("unsolicited_scoped_callback_return", [&] { callbacks.finish(second + 14, reply, other->memory()); });
    put(*engine, reply.rsp, entry);
    invalid();
    put(*engine, reply.rsp, caller);
    put(*engine, reply.rsp - 16, first + 10);
    invalid();
    put(*engine, reply.rsp - 16, second + 10);
    check(callbacks.finish(second + 14, reply, memory), "missed nested callback");
    const auto done = run(first + 14);
    check(done.rax == 42 && callbacks.finish(first + 14, done, memory), "missed outer callback");
    reject("unsolicited_scoped_callback_return", [&] { callbacks.finish(first + 14, done, memory); });
    check(!callbacks.accepts_tail(nested, first + 10), "retired tail accepted");
    const auto after = run(entry + 5);
    check(after.rsp == top && after.rax == 42 && after.fs == stack, "caller state lost");
}
}

int main() try {
    limits();
    execute(false);
    execute(true);
    typed_catch(false);
    typed_catch(true);
    typed_catch(true, true);
    signal_wait(false);
    signal_wait(true);
    signal_wait(false, true);
    signal_wait(true, true);
    signal_wait(false, false, SignalWait::ready_mutex);
    signal_wait(false, true, SignalWait::mutex);
    np_notifications();
    growth(false);
    growth(true);
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
