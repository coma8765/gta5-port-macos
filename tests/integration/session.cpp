#include "fixtures.hpp"
#include "runtime/session.hpp"
#include "runtime/service_index.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <unordered_map>

namespace {
using namespace ps5::runtime;

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

static_assert(!std::is_copy_constructible_v<Session> && !std::is_copy_assignable_v<Session>);

using Clock = std::chrono::steady_clock;
namespace cpu = ps5::cpu;

struct DispatchEngine : cpu::Engine {
    bool cancelled{};
    bool began_execution() const override { return false; }
    void cancel() override { cancelled = true; }

    cpu::GuestMemory& memory() override { throw std::logic_error("unexpected memory access"); }
    void map(uint64_t, uint64_t, unsigned) override { throw std::logic_error("unexpected map"); }
    void write(uint64_t, std::span<const uint8_t>) override { throw std::logic_error("unexpected write"); }
    void read(uint64_t, std::span<uint8_t>) override { throw std::logic_error("unexpected read"); }
    unsigned create(cpu::Registers) override { throw std::logic_error("unexpected create"); }
    void set_r11(unsigned, uint64_t) override { throw std::logic_error("unexpected set_r11"); }
};

struct LateEngine final : DispatchEngine {
    explicit LateEngine(cpu::Reason result) : result(result) {}
    cpu::Reason result;

    cpu::Exit run(unsigned, uint64_t, Clock::time_point deadline, uint64_t) override {
        std::this_thread::sleep_until(deadline);
        return {result, {.rip = 0x401234, .rax = 42}, result == cpu::Reason::service ? "int3" : "",
                0x401233};
    }
};

void late_exits() {
    constexpr Trap allowed[]{{0x401233, 0x401234}};
    for (auto reason : {cpu::Reason::service, cpu::Reason::stopped}) {
        LateEngine engine(reason);
        Session session(engine, std::array{7u, 8u}, 10, 2,
                        Clock::now() + std::chrono::milliseconds(30));
        auto [thread, exit] = session.dispatch(allowed, reason == cpu::Reason::stopped ? 0x401234 : 0);
        check(engine.cancelled && exit.reason == cpu::Reason::cancelled && exit.detail == "deadline" &&
              thread == 7 && exit.state.rip == 0x401234 && exit.state.rax == 42, "late exit");
    }
}

struct ReturnEngine final : DispatchEngine {
    Clock::time_point limit = Clock::time_point::max();
    unsigned attempts{}, runs{};
    bool decline{}, yield_once{};
    cpu::Reason result = cpu::Reason::stopped;

    std::optional<cpu::Exit> try_checked_service_ret(unsigned id, uint64_t quantum,
            Clock::time_point deadline, uint64_t stop, const cpu::Exit& trap) override {
        ++attempts;
        check(id == 7 && quantum == 1 && deadline == limit && stop == 42 &&
              trap.reason == cpu::Reason::service && trap.state.rsp == 16, "return arguments");
        if (decline) return std::nullopt;
        if (deadline != Clock::time_point::max()) std::this_thread::sleep_until(deadline);
        return cpu::Exit{result, {.rip = stop, .rsp = 24, .fs = 9, .rax = 77}, std::string(60, 'a')};
    }

    cpu::Exit run(unsigned id, uint64_t quantum, Clock::time_point deadline, uint64_t stop) override {
        check(quantum == 1 && deadline == limit && stop == 42, "ordinary dispatch arguments");
        ++runs;
        return {yield_once && runs == 1 ? cpu::Reason::budget : cpu::Reason::stopped,
                {.rip = stop, .rax = id}, {}};
    }
};

void checked_return_controls() {
    using cpu::Reason;
    const Event trap{7, {Reason::service, {.rsp = 16}, "int3"}};
    for (bool measure : {false, true}) {
        ReturnEngine engine;
        Session s(engine, std::array{7u}, 1, 1, engine.limit);
        s.enable_fast_service_ret();
        Clock::duration elapsed{};
        if (measure) s.measure_engine_time(elapsed);
        auto event = trap;
        event = s.dispatch({}, 42, &event);
        check(event.thread == 7 && event.exit.reason == Reason::stopped &&
              event.exit.detail == std::string(60, 'a') && event.exit.state.rip == 42 &&
              event.exit.state.rsp == 24 && event.exit.state.fs == 9 && event.exit.state.rax == 77 &&
              s.ticks() == 1 && s.fast_service_ret_count() == 1 && !engine.runs && !engine.cancelled,
              "committed return");
        const auto exhausted = s.dispatch({}, 42, &trap);
        check(exhausted.thread == 7 && exhausted.exit.reason == Reason::cancelled &&
              exhausted.exit.detail == "dispatch_limit" && exhausted.exit.state.rax == 77 &&
              exhausted.exit.state.rsp == 24 && engine.attempts == 1 && engine.cancelled,
              "return at dispatch limit");
    }
    for (bool late : {false, true}) {
        ReturnEngine engine;
        engine.limit = late ? Clock::now() + std::chrono::milliseconds(30) : Clock::time_point{};
        Session s(engine, std::array{7u}, 1, 1, engine.limit);
        Clock::duration elapsed{};
        s.measure_engine_time(elapsed);
        s.enable_fast_service_ret();
        auto out = s.dispatch({}, 42, &trap);
        check(engine.cancelled && out.exit.reason == Reason::cancelled && out.exit.detail == "deadline" &&
              out.exit.state.rax == (late ? 77 : 0) && engine.attempts == late && !engine.runs &&
              s.ticks() == late && s.fast_service_ret_count() == late &&
              (elapsed > Clock::duration::zero()) == late, "return deadline");
    }

    enum class Case { disabled, missing, wrong_thread, multiple, decline };
    for (auto mode : {Case::disabled, Case::missing, Case::wrong_thread, Case::multiple, Case::decline}) {
        ReturnEngine engine;
        engine.decline = engine.yield_once = mode == Case::decline;
        Session s(engine, std::array{7u}, 1, 6, engine.limit);
        if (mode != Case::disabled) s.enable_fast_service_ret();
        if (mode == Case::multiple) { s.enqueue(8); s.enqueue(9); }
        auto in = trap;
        if (mode == Case::wrong_thread) in.thread = 8;
        const unsigned calls = mode == Case::multiple ? 6 : 1;
        for (unsigned i = 0; i < calls; ++i) {
            auto out = s.dispatch({}, 42, mode == Case::missing ? nullptr : &in);
            check(out.exit.reason == Reason::stopped && out.thread == 7 + i % 3 &&
                  out.exit.state.rax == out.thread, "ordinary rotation");
        }
        check(engine.attempts == engine.decline && !s.fast_service_ret_count() && !engine.cancelled &&
              engine.runs == calls + engine.decline && s.ticks() == engine.runs &&
              s.switches() == calls - 1, "return eligibility or retry");
    }
    for (auto reason : {Reason::budget, Reason::service, Reason::fault, Reason::cancelled}) {
        ReturnEngine engine;
        engine.result = reason;
        Session s(engine, std::array{7u}, 1, 2, engine.limit);
        s.enable_fast_service_ret();
        auto out = s.dispatch({}, 42, &trap);
        check(engine.attempts == 1 && s.fast_service_ret_count() == 1, "repeated return");
        if (reason == Reason::budget) {
            check(s.ticks() == 2 && engine.runs == 1 && !engine.cancelled &&
                  out.exit.reason == Reason::stopped, "return budget continuation");
        } else {
            check(s.ticks() == 1 && !engine.runs && engine.cancelled, "return cancellation");
            if (reason == Reason::service)
                check(out.exit.reason == Reason::fault && out.exit.detail == "unknown_service",
                      "return bypassed trap validation");
            else check(out.exit.reason == reason, "return reason changed");
        }
    }
}

void scheduling_controls() {
    using cpu::Reason;
    constexpr uint64_t base = 0x400000;
    constexpr uint8_t program[]{0x90, 0xcc, 0xcc}; // nop, int3, int3
    constexpr Trap allowed[]{{base + 1, base + 2}, {base + 2, base + 3}};
    for (unsigned limit : {0u, 1u, 10u}) {
        auto engine = cpu::unicorn();
        engine->map(base, 4096, 5);
        engine->write(base, program);
        auto first = engine->create({base});
        auto second = engine->create({base + 1});
        auto deadline = Clock::now() + std::chrono::seconds(1);
        Session session(*engine, std::array{first, second}, limit == 1 ? 1 : 2, limit, deadline);
        if (limit < 2) {
            auto [thread, exit] = session.dispatch(allowed);
            check(exit.reason == Reason::cancelled && exit.detail == "dispatch_limit" &&
                  session.ticks() == limit && thread == first &&
                  exit.state.rip == (limit ? base + 1 : 0), "dispatch limit context");
            continue;
        }

        try {
            Session invalid(*engine, std::array{first, first, second}, 2, limit, deadline);
            throw std::runtime_error("accepted duplicate thread");
        } catch (const std::invalid_argument& error) {
            check(std::string_view(error.what()) == "duplicate_thread", "wrong schedule error");
        }
        auto event = session.dispatch(allowed);
        check(event.thread == first && event.exit.reason == Reason::service, "first context");
        session.retire(first);
        for (auto trap : allowed) {
            event = session.dispatch(allowed);
            check(event.thread == second && event.exit.reason == Reason::service &&
                  event.exit.trap_pc == trap.pc, "retired context ran again");
        }
    }
}

void indexed_dispatch_controls() {
    using namespace ps5::cpu;
    constexpr uint64_t base = 0x400000;
    constexpr uint8_t program[]{0xcc, 0xcc, 0xcc, 0xcc};
    const std::array traps{Trap{base, base + 1}, Trap{base + 1, base + 2},
                           Trap{base + 2, base + 4}, Trap{base + 2, base + 3}};
    const DynamicImport ordinary{.binding = nullptr, .service = {}, .matches = true, .ordinary = true};
    const std::unordered_map<uint64_t, DynamicImport> imports{
        {base, ordinary}, {base + 1, {}}, {base + 3, ordinary}};
    const auto* flag = std::getenv("PS5_SERVICE_INDEX");
    auto configured = configured_service_index(true, true, traps, imports);
    check(configured.has_value() == (flag && std::string_view(flag) == "1"), "index option");
    check(!configured_service_index(false, true, traps, imports) &&
          !configured_service_index(true, false, traps, imports), "index prerequisites");
    ServiceIndex direct(traps, imports);
    auto& index = configured ? *configured : direct;
    check(index.find(base) && index.ordinary() == &imports.at(base), "ordinary lookup");
    check(index.find(base + 1) && !index.ordinary(), "stale ordinary on special trap");
    check(index.find(base + 2) && !index.ordinary(), "trap without import");
    check(index.find(base) && !index.find(base + 3) && !index.ordinary(), "unlisted import");

    auto run = [&](unsigned offset, bool indexed) {
        auto engine = unicorn();
        engine->map(base, 4096, 5);
        engine->write(base, program);
        unsigned threads[]{engine->create({.rip = base + offset, .rax = 42, .rdi = 17})};
        Session session(*engine, threads, 1, 4, Clock::now() + std::chrono::seconds(1));
        auto event = indexed ? session.dispatch({}, 0, nullptr, &index) : session.dispatch(traps);
        check(session.ticks() == 1 && event.thread == threads[0], "indexed scheduling");
        if (offset >= 2)
            check(session.dispatch().exit.reason == Reason::cancelled, "resumed rejected trap");
        return event.exit;
    };
    for (unsigned i = 0; i < 4; ++i) {
        auto reference = run(i, false);
        auto actual = run(i, true);
        check(actual.reason == reference.reason && actual.detail == reference.detail &&
              actual.trap_pc == reference.trap_pc && actual.state.rip == reference.state.rip &&
              actual.state.rax == reference.state.rax && actual.state.rdi == reference.state.rdi,
              "indexed service diverged");
        if (i < 2) check(actual.reason == Reason::service, "rejected allowed trap");
        if (i == 2) check(actual.detail == "invalid_resume_pc", "duplicate bypassed first trap");
        if (i == 3) check(actual.detail == "unknown_service", "import bypassed allowlist");
    }
}

void dispatch_controls() {
    using namespace ps5::cpu;
    constexpr uint64_t base = 0x400000;
    constexpr uint8_t program[]{0xcc, 0xcc, 0xcd, 3, 0x0f, 5, 0xeb, 0xfe};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto reject = [&](unsigned offset, Trap allowed, Reason reason, std::string_view detail) {
        auto engine = unicorn();
        engine->map(base, 4096, 5);
        engine->write(base, program);
        unsigned threads[]{engine->create({base + offset})};
        Session session(*engine, threads, 1, 4, deadline);
        auto exit = session.dispatch(std::array{allowed}).exit;
        check(exit.reason == reason && exit.detail == detail, "unexpected exit: " + exit.detail);
        check(session.dispatch().exit.reason == Reason::cancelled, "resumed rejected exit");
    };
    reject(1, {base, base + 1}, Reason::fault, "unknown_service");
    reject(0, {base, base + 2}, Reason::fault, "invalid_resume_pc");
    reject(2, {base + 2, base + 3}, Reason::fault, "unsupported_interrupt");
    reject(4, {}, Reason::fault, "unsupported_syscall");
    reject(6, {}, Reason::cancelled, "dispatch_limit");

    auto engine = unicorn();
    unsigned threads[]{engine->create({base}), engine->create({base})};
    try {
        Session session(*engine, threads, 1, 4, deadline, true);
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) == "parallel_unsupported") return;
        throw;
    }
    throw std::runtime_error("accepted parallel execution");
}

void rejected_copy() {
    using namespace ps5::cpu;
    auto engine = unicorn();
    constexpr uint64_t page = 4096;
    engine->map(page, page, 6);
    ps5::services::Files files;
    files.preopen(7, {10, 11, 12, 13, 14});
    auto& memory = engine->memory();
    check(files.read(memory, 7, UINT64_MAX, 0) == 0, "empty read");
    check(files.read(memory, 7, page, 1) == 1, "first byte");
    check(files.read(memory, 7, UINT64_MAX, 4) == -14, "overflow");
    check(files.read(memory, 7, 2 * page - 2, 4) == -14, "gap");
    engine->map(2 * page, page, 4);
    check(files.read(memory, 7, 2 * page - 2, 4) == -14, "read-only page");
    std::array<uint8_t, 4> bytes{};
    check(memory.read(2 * page - 2, bytes) == CopyResult::ok &&
          bytes == std::array<uint8_t, 4>{}, "partial file copy");
    check(files.read(memory, 7, page, UINT64_MAX) == 4 &&
          memory.read(page, bytes) == CopyResult::ok &&
          bytes == std::array<uint8_t, 4>{11, 12, 13, 14}, "file retry");
}

Bytes read(const ps5::content::Tree& tree, const std::string& name) {
    auto file = tree.stat(name);
    check(file && !file->directory && file->size <= 65536, "invalid fixture file " + name);
    return tree.read(name, 0, file->size);
}

Observation compare(const std::filesystem::path& root, Fixture fixture) {
    const bool b = fixture == Fixture::B;
    const std::string name = b ? "B" : "A";
    auto files = ps5::content::open_tree(root);
    auto app = ps5::content::open_tree(root / name);
    auto raw = run_raw(fixture, read(*files, name + ".bin"),
                       b ? read(*files, "service.bin") : Bytes{});
    auto loaded = run_loaded(fixture, *app,
                             b ? read(*app, "libfixture.so") : Bytes{});
    check(raw == loaded, name + " raw and loaded observations differ");
    check(loaded.service == (b ? "test.error" : "test.sum"), name + " service mismatch");
    check(loaded.stack_pointer == 0x7ffeffd0 && loaded.fs == (b ? 0x60000000 : 0),
          name + " invalid stack or TLS");
    check(loaded.resume_pc == (b ? 0x8012ba : 0x400009) && loaded.eax == (b ? 13 : 42),
          name + " unexpected service exit");
    check(loaded.service_tick == 2, name + " unexpected dispatch count before service");
    if (b) {
        check(loaded.caller_result == -22 && loaded.ticks > loaded.service_tick,
              "B did not return -22 to its caller");
    } else {
        check(!loaded.caller_result && loaded.ticks == loaded.service_tick,
              "A continued after service");
    }
    std::cout << name << " " << loaded.service << " eax=" << loaded.eax
              << " ticks=" << loaded.ticks;
    if (loaded.caller_result) std::cout << " caller=" << *loaded.caller_result;
    std::cout << '\n';
    return loaded;
}

void reject_export(const std::filesystem::path& root, const Bytes& wrong, std::string_view expected) {
    auto app = ps5::content::open_tree(root / "B");
    try {
        run_loaded(Fixture::B, *app, wrong);
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) == expected) return;
        throw;
    }
    throw std::runtime_error("accepted invalid library as a provider of fixture_error");
}
}

int main(int argc, char** argv) try {
    if (argc == 4 && std::string_view(argv[2]) == "--read") {
        auto directory = ps5::content::open_tree(std::filesystem::path(argv[1]) / "C");
        auto image = ps5::content::open_tree(argv[3]);
        auto before = compare(argv[1], Fixture::A);
        run_read(*directory, ReadCase::complete);
        run_read(*image, ReadCase::cancel);
        run_read(*image, ReadCase::complete);
        run_read(*directory, ReadCase::unregistered);
        check(compare(argv[1], Fixture::A) == before, "C contaminated next session");
        return 0;
    }
    check(argc == 2 || argc == 3, "expected synthetic fixture root");
    const std::filesystem::path root = argv[1];
    if (argc == 3) {
        auto provider = ps5::content::open_tree(argv[2]);
        reject_export(root, read(*provider, "object.so"), "incompatible_callable");
        return 0;
    }
    late_exits();
    checked_return_controls();
    scheduling_controls();
    dispatch_controls();
    indexed_dispatch_controls();
    rejected_copy();
    auto first = compare(root, Fixture::A);
    compare(root, Fixture::B);
    check(compare(root, Fixture::A) == first, "session state leaked from B");
    auto files = ps5::content::open_tree(root);
    reject_export(root, read(*files, "wrong.so"), "missing fixture_error export");
    check(compare(root, Fixture::A) == first, "failed load contaminated next session");
    return 0;
} catch (const std::runtime_error& error) {
    std::cerr << "session: " << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
} catch (const std::exception& error) {
    std::cerr << "session: " << error.what() << '\n';
    return 1;
}
