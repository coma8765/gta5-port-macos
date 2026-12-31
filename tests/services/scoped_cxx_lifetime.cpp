#include "services/scoped_cxx_lifetime.hpp"
#include "scoped_once.hpp"
#include "services/scoped_system_extra.hpp"

#include "scoped_service_fixture.hpp"
#include <string>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped_cxx_lifetime line " + std::to_string(line));
}
void rejects(std::string_view why, auto action) {
    try { action(); }
    catch (const std::runtime_error& e) {
        check(why == e.what());
        return;
    }
    check(false);
}
void lifetime(cpu::Engine& e) {
    using namespace services;
    Heap heap;
    ScopedCxxLifetime objects;
    const auto& [once, create, release, retain, drop, current, handler, destroy] = scoped_cxx_lifetime_nids;
    e.map(Heap::base, 4096, 6);
    auto call = [&](auto nid, uint64_t arg, uint64_t fs = 16) {
        return objects.dispatch(nid, e.memory(), {.fs = fs, .rax = 71, .rdi = arg}, heap);
    };
    rejects("exception_allocation_exhausted", [&] { call(create, UINT64_MAX); });
    rejects("exception_allocation_write_denied", [&] { call(create, 4097); });
    check(!objects.active() && !heap.owns(Heap::base));
    check(!call(current, 0) && !call(handler, 0));
    check(call(release, 0) == 71 && call(retain, 0) == 71 && call(drop, 0) == 71);
    rejects("unsupported_cxx_lifetime", [&] { call(once, 0); });
    const auto p = call(create, 24);
    check(objects.active() && p % 16 == 0 && heap.contains(p, 24) && !heap.contains(p, 25));
    rejects("invalid_heap_free", [&] { heap.free(p); });
    rejects("invalid_exception_object", [&] { call(retain, p + 1); });
    rejects("invalid_exception_object", [&] { call(destroy, p + 24); });
    check(call(retain, p, 32) == 71 && call(destroy, p) == 71);
    rejects("exception_still_referenced", [&] { call(release, p); });
    check(call(drop, p) == 71 && heap.contains(p, 24));
    check(call(drop, p, 32) == 71 && !objects.active() && !heap.contains(p, 1));
    rejects("invalid_exception_object", [&] { call(drop, p); });
    rejects("invalid_exception_object", [&] { call(destroy, p); });
    const auto other = heap.malloc(32);
    rejects("invalid_exception_object", [&] { call(release, other); });
    const auto empty = call(create, 0);
    check(empty && empty != other && call(release, empty) == 71 && !objects.active());
    const auto primary = call(create, 8);
    cpu::Registers r{.fs=16, .rdi=primary, .rsi=32};
    uint64_t token{};
    auto transfer = [&](auto address) { token = address; };
    ++r.fs;
    rejects("invalid_guest_throw", [&] { objects.raise(r, heap, transfer); });
    --r.fs;
    r.rdx = 1;
    rejects("unsupported_exception_destructor", [&] { objects.raise(r, heap, transfer); });
    r.rdx = 0;
    rejects("no_handler", [&] {
        objects.raise(r, heap, [](auto) { throw std::runtime_error("no_handler"); });
    });
    check(!objects.handling(16) && !token);
    objects.raise(r, heap, transfer);
    check(objects.uncaught(16) && !objects.uncaught(32) && !call(current, 0));
    rejects("unsupported_nested_guest_catch", [&] { objects.raise(r, heap, transfer); });
    rejects("exception_still_caught", [&] { call(drop, primary); });
    rejects("invalid_guest_begin_catch", [&] { objects.begin(r); });
    r.rdi = token;
    r.fs = 32;
    rejects("invalid_guest_begin_catch", [&] { objects.begin(r); });
    r.fs = 16;
    rejects("invalid_guest_end_catch", [&] { objects.end(e.memory(), r, heap); });
    check(objects.begin(r) == primary && !objects.uncaught(16) && objects.handling(16));
    rejects("invalid_guest_begin_catch", [&] { objects.begin(r); });
    const auto outer_token = token;
    r.rdi = primary;
    rejects("invalid_guest_throw", [&] { objects.raise(r, heap, transfer); });
    const auto inner = call(create, 8);
    r.rdi = inner;
    rejects("no_handler", [&] {
        objects.raise(r, heap, [](auto) { throw std::runtime_error("no_handler"); });
    });
    check(!objects.uncaught(16) && call(current, 0) == primary);
    check(call(drop, primary) == 71);
    objects.raise(r, heap, transfer);
    check(token != outer_token && objects.uncaught(16) && !objects.handling(32));
    rejects("invalid_guest_end_catch", [&] { objects.end(e.memory(), r, heap); });
    r.rdi = outer_token;
    rejects("invalid_guest_begin_catch", [&] { objects.begin(r); });
    r.rdi = token;
    check(objects.begin(r) == inner && call(current, 0) == inner);
    // A separate thread can finish a handler without disturbing either frame.
    const auto parallel = call(create, 8, 32);
    cpu::Registers other_thread{.fs=32, .rdi=parallel, .rsi=32};
    objects.raise(other_thread, heap, transfer);
    other_thread.rdi = token;
    check(objects.begin(other_thread) == parallel);
    objects.end(e.memory(), other_thread, heap);
    check(!objects.handling(32) && !heap.contains(parallel, 1));
    rejects("exception_still_caught", [&] { call(drop, primary); });
    r.rdi = primary;
    rejects("invalid_guest_throw", [&] { objects.raise(r, heap, transfer); });
    check(!call(current, 0, 32));
    objects.end(e.memory(), r, heap);
    check(objects.handling(16) && !objects.uncaught(16) && heap.contains(inner, 8));
    check(call(drop, inner) == 71 && !heap.contains(inner, 1));
    check(!call(current, 0, 32) && call(current, 0) == primary);
    objects.end(e.memory(), r, heap);
    check(!objects.handling(16) && objects.active() && !call(current, 0));
    rejects("invalid_guest_end_catch", [&] { objects.end(e.memory(), r, heap); });
    check(call(drop, primary) == 71 && !objects.active());

    // A guest cleanup ends the old handler before resuming the new throw.
    const auto old = call(create, 8);
    r.rdi = old;
    objects.raise(r, heap, transfer);
    r.rdi = token;
    check(objects.begin(r) == old);
    rejects("invalid_guest_end_catch", [&] { objects.end(e.memory(), r, heap, true); });
    const auto next = call(create, 8);
    r.rdi = next;
    objects.raise(r, heap, transfer);
    objects.end(e.memory(), r, heap, true);
    check(!heap.contains(old, 1) && objects.uncaught(16) && heap.contains(next, 8));
    rejects("invalid_guest_end_catch", [&] { objects.end(e.memory(), r, heap, true); });
    r.rdi = token;
    check(objects.begin(r) == next);
    objects.end(e.memory(), r, heap);
    check(!objects.active() && !objects.handling(16));
    check(heap.owns(other, 32));
}

void initialize(ps5::test::ServiceFixture& e) {
    using runtime::live_profile::ScopedOnce;
    constexpr uint64_t code = 0x400000, callback = code + 96, stub = code + 128;
    constexpr uint64_t data = 0x1234560000, top = data + 4096, arg = data + 80, flag = data + 16;
    constexpr unsigned owner = 0, waiter = 1;
    ScopedOnce once;
    e.map(data, 4096, 6);
    auto entry_for = [&](unsigned id) {
        cpu::Registers r{.rsp=top-8-id*512, .fs=id+1, .rdi=flag, .rsi=callback, .rdx=arg};
        check(services::scoped_io::put(e.memory(), r.rsp, code + 5));
        return r;
    };
    auto word = [&](uint64_t at) {
        uint64_t value;
        check(services::scoped_io::get(e.memory(), at, value));
        return value;
    };
    auto callback_frame = [&](unsigned id, cpu::Registers entry) {
        check(e.rax.at(id) == callback && word(entry.rsp) == stub && word(entry.rsp-16) == arg);
        entry.rsp -= 32;
        check(services::scoped_io::put(e.memory(), entry.rsp, stub + 15));
        check(once.accepts(id, entry, stub + 15));
        return entry;
    };
    auto returned = [&](cpu::Registers r, uint64_t result) {
        return cpu::Registers{.rip=once.stop(stub)+1, .rsp=r.rsp+32, .fs=r.fs, .rax=result};
    };
    auto start = [&](unsigned thread, cpu::Registers r, uint64_t caller = code + 5) {
        return once.begin(e, thread, r, caller, data, top, stub, [](uint64_t target) { return target == callback; });
    };
    const auto entry = entry_for(owner);
    const auto second = entry_for(waiter);
    auto invalid = entry;
    for (auto inaccessible : std::array<uint64_t, 4>{0, UINT64_MAX, top - 1, code + 512}) {
        invalid.rdi = inaccessible;
        check(!start(owner, invalid) && !once.active());
    }
    invalid = entry;
    invalid.rsi = data;
    rejects("invalid_once_target", [&] { start(owner, invalid); });
    invalid = entry;
    invalid.rdi = entry.rsp - 16;
    rejects("invalid_once_entry", [&] { start(owner, invalid); });
    rejects("invalid_once_entry", [&] { start(owner, entry, code + 6); });
    check(start(owner, entry) && once.active(owner) && !once.active(waiter));
    rejects("recursive_scoped_once", [&] { start(owner, entry); });
    rejects("scoped_lock_wait", [&] { start(waiter, second); });
    // Only the low 32 bits of the callback's return value publish the flag.
    const auto failed = returned(callback_frame(owner, entry), 1ull << 32);
    rejects("unsolicited_once_return", [&] { once.resume(e, waiter, failed, data, top); });
    auto stale = failed;
    ++stale.fs;
    rejects("invalid_once_return", [&] { once.resume(e, owner, stale, data, top); });
    check(!once.resume(e, owner, failed, data, top));
    check(!e.rax[owner] && word(entry.rsp) == code + 5 && !word(flag) && !once.active());

    // Retry on the waiter. Its callback can tail-call another initializer.
    check(start(waiter, second));
    auto nested = callback_frame(waiter, second);
    nested.rdi = flag + 4;
    check(start(waiter, nested, stub + 15));
    const auto inner = callback_frame(waiter, nested);
    check(once.resume(e, waiter, returned(inner, 3), data, top) == 1);
    check(once.active(waiter) && word(flag) == (1ull << 32));
    check(once.resume(e, waiter, returned(nested, 1), data, top) == 1);
    check(e.rax[waiter] == 1 && word(second.rsp) == code + 5 && word(flag) == (1ull << 32) + 1);
    check(!start(owner, entry) && !once.active());
}
}

int main() {
    ps5::test::ServiceFixture engine;
    lifetime(engine);
    initialize(engine);
}
