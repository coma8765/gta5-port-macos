#include "scoped_schedule.hpp"
#include "services/progression.hpp"

#include <chrono>
#include <iostream>
#include <set>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

void exercise(cpu::Engine& engine) {
    constexpr uint64_t text = 0x400000, data = text + page, output = data + 32, attr = data + 48;
    constexpr uint64_t parent_fs = data + 64, result = data + 128, errors = data + 512;
    constexpr uint64_t seed = 0x1122334455667788ull;
    // Read the frozen template, return arg plus the initial R11 value, and
    // dirty R11. A stale CPU context or stale TLS changes the next return.
    const auto code = std::to_array<uint8_t>({
        0x64,0x48,0x8b,0x04,0x25,0xf0,0xff,0xff,0xff, // mov rax,fs:[-16]
        0x48,0x01,0xf8,                               // add rax,rdi
        0x4c,0x01,0xd8,                               // add rax,r11
        0x49,0x89,0xfb,0xc3                           // mov r11,rdi; ret
    });
    loader::Mapping image{};
    image.bias = text;
    image.module.segments = {{0, 0, code.size(), page, 5}, {page, page, page, page, 6}};
    image.module.tls = loader::Segment{page, page, 8, 16, 4, 16};
    engine.map(text, page, 5);
    engine.write(text, code);
    engine.map(data, page, 6);
    engine.map(callbacks, page, 5);
    auto& memory = engine.memory();
    using Word = std::array<uint8_t, 8>;
    auto read = [&](uint64_t address) {
        Word bytes{};
        check(memory.read(address, bytes) == cpu::CopyResult::ok, "guest read");
        return std::bit_cast<uint64_t>(bytes);
    };
    engine.write(data, std::bit_cast<Word>(seed));
    ScopedWorkers workers(engine, image);
    engine.write(data, Word{});
    const auto main = engine.create({.rip = text, .rsp = data + page - 8, .fs = parent_fs});
    services::FallbackKernel kernel(nullptr, parent_fs);
    runtime::Session session(engine, std::array{main}, 128, 1024,
        std::chrono::steady_clock::now() + std::chrono::seconds(60));
    ScopedCallbacks initial;
    ScopedSchedule schedule(session, kernel, {main, parent_fs, data, data + page}, initial, errors);
    session.retire(main); // Only the generated children run guest code here.
    services::ScopedThreadAttrs attrs;
    auto set = [&](unsigned index, uint64_t value) {
        check(!attrs.dispatch(services::scoped_posix_attr_nids[index], memory,
                              {.rdi = attr, .rsi = value}), "attribute update");
    };
    set(0, 0);
    set(2, 16384);
    std::set<uint64_t> issued;
    auto create = [&](uint64_t arg, uint32_t error = 0, uint64_t target = output) {
        const auto old = read(target);
        cpu::Registers regs{.rdi = target, .rsi = attr, .rdx = text, .rcx = arg};
        check(schedule.create(workers, attrs, regs, false, initial, errors) == error, "create result");
        const auto handle = read(target);
        if (!error) {
            check(issued.insert(handle).second && read(handle) == handle && read(handle - 16) == seed &&
                  read(handle - 8) == 0, "stale identity or TLS");
        } else check(handle == old, "failed create published a handle");
        return handle;
    };
    uint64_t previous_tid = 0;
    std::set<unsigned> slots;
    const std::array traps{runtime::Trap{ScopedWorkers::return_trap, ScopedWorkers::return_trap + 1}};
    auto finish = [&](uint64_t arg, uint64_t fs, uint64_t stack_size) {
        auto event = session.waits.next(traps);
        check(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == ScopedWorkers::return_trap &&
              event.exit.state.fs == fs && event.exit.state.rax == seed + arg, "stale registers or TLS");
        const auto& context = schedule.select(event);
        const auto& w = context.worker;
        slots.insert(event.thread);
        check(w.top - w.bottom == stack_size && event.exit.state.rsp == w.top && !read(w.bottom),
              "incorrect stack size or dirty stack");
        Word scratch{};
        check(memory.write(w.bottom - 8, scratch) != cpu::CopyResult::ok &&
              memory.read(w.top, scratch) != cpu::CopyResult::ok, "stack guard failure");
        check(!(read(context.error_slot) & 0xffffffff), "stale errno");
        const auto tid = kernel.dispatch(services::scoped_tid_nid, memory, {});
        check(tid > previous_tid, "stale kernel tid");
        previous_tid = tid;
        engine.write(w.bottom, std::bit_cast<Word>(seed));
        engine.write(w.fs - 16, Word{});
        engine.write(w.fs - 8, std::bit_cast<Word>(seed));
        engine.write(context.error_slot, std::array<uint8_t,4>{1,2,3,4});
        schedule.finish(event.thread, event.exit.state.rax);
        return w.bottom;
    };
    auto join = [&](uint64_t fs, uint64_t address = result) {
        return schedule.join(memory, parent_fs, fs, address);
    };
    auto thrd_detach = [&](uint64_t fs) {
        return services::thrd_detach_result(schedule.detach(fs));
    };

    std::array<uint64_t, ScopedWorkers::max_workers> handles{};
    // POSIX creation consumes the same attribute handle as the kernel setter.
    auto mask = [&](uint64_t value) {
        check(!attrs.dispatch_kernel(services::scoped_kernel_attr_nids[14], memory,
                                     {.rdi = attr, .rsi = value}), "kernel affinity attribute");
    };
    auto verify_mask = [&](uint64_t handle, uint64_t expected) {
        check(!kernel.dispatch(services::scoped_get_affinity, memory,
                               {.rdi = handle, .rsi = result}) && read(result) == expected,
              "wrong guest worker affinity");
    };
    handles[0] = create(1);
    verify_mask(handles[0], services::FallbackKernel::clip_affinity(UINT64_MAX));
    mask(0x203c);
    handles[1] = create(2);
    verify_mask(handles[1], 0x3c);
    mask(0x2000);
    create(3, 22);
    mask(0x3c);
    for (unsigned i = 2; i < handles.size(); ++i) handles[i] = create(i + 1);
    create(65, 35); // All slots runnable.
    try {
        join(handles[0]);
        throw std::runtime_error("expected parked join");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "scoped_join_wait", "unexpected join failure");
    }
    uint64_t bottom{};
    for (unsigned i = 0; i < handles.size(); ++i) {
        const auto start = finish(i + 1, handles[i], 16384);
        if (!i) bottom = start;
    }
    create(65, 35); // Exited but every join still owns its result.
    check(!join(handles[0]) && read(result) == seed + 1, "lost first join");
    create(65, 14, bottom);
    create(65, 14, handles[0]);
    check(read(bottom) == seed, "failed create destroyed old stack");
    auto old = handles[0];
    for (unsigned i = 65; i <= 160; ++i) {
        const bool detached = i % 2;
        // Rotate between detached at creation, detached while running,
        // and detached after exit. All three release the same slot.
        const bool born_detached = i % 4 == 1, detach_live = i % 8 == 3, detach_exited = i % 8 == 7;
        const uint64_t size = detached ? 32768 : 16384;
        set(10, born_detached);
        set(2, size);
        mask(detached ? 1 : 2);
        const auto next = create(i);
        verify_mask(next, detached ? 1 : 2);
        const auto* owner = schedule.live_worker(next);
        Word word{};
        check(memory.read(old, word) == cpu::CopyResult::unmapped && join(old) == 3 &&
              thrd_detach(old) == 4 && owner && owner->detached == born_detached,
              "old identity aliased new worker");
        if (detach_live) check(!thrd_detach(next), "live detach failed");
        create(i + 1, 35); // Detach alone cannot free an executing worker.
        check(finish(i, next, size) == bottom, "slot not reused");
        if (detach_exited) check(!thrd_detach(next), "exited detach failed");
        if (detached) check(thrd_detach(next) == 4 && join(next) == 22, "detached join");
        else if (i == 66) check(join(next, text) == 14 && join(next) == 3, "failed join copyout");
        else check(!join(next) && read(result) == seed + i, "wrong join value");
        old = next;
    }
    for (unsigned i = 1; i < handles.size(); ++i)
        check(!join(handles[i]) && read(result) == seed + i + 1, "pending result overwritten");
    schedule.validate_slots(workers, main, errors, 160, 160);
    try {
        schedule.validate_slots(workers, main, errors, 160, 159);
        throw std::runtime_error("inconsistent worker counters accepted");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "checkpoint_worker_identity", "unexpected validation error");
    }
    check(slots.size() == handles.size() && issued.size() == 160, "unbounded CPU context growth");
    std::cout << issued.size() << " distinct handles, " << slots.size() << " CPU slots\n";
}
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    auto engine = std::string_view(argv[1]) == "fex" ? cpu::fexcore() : cpu::unicorn();
    exercise(*engine);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
