#include "runtime/bounded.hpp"
#include "constructor_services.hpp"
#include "services/game_intent.hpp"
#include "services/video_out.hpp"
#include "services/user_service.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/session.hpp"

#include <bit>

#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <climits>
#include <fstream>
#include <stdexcept>
#include <thread>

using namespace ps5;
using namespace ps5::runtime;
using Bytes = std::vector<uint8_t>;

static void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Pin the generated C ELF before applying layout-specific edits or executing it.
static Bytes fixture(const char* path) {
    std::ifstream file(path, std::ios::binary);
    Bytes elf(2520);
    file.read(reinterpret_cast<char*>(elf.data()), elf.size());
    require(file && file.peek() == EOF, "unexpected fixture C size");
    constexpr std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> expected{
        0x1d, 0xbe, 0xc6, 0x04, 0x91, 0x63, 0x73, 0x9f, 0x69, 0xea, 0x23, 0xba, 0x85, 0x2c, 0x7d, 0x8e,
        0xc4, 0xc1, 0x0c, 0x3d, 0xa2, 0xf9, 0x85, 0xf1, 0x9f, 0x30, 0x6f, 0xff, 0x0b, 0x98, 0xee, 0xf6};
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest;
    CC_SHA256(elf.data(), CC_LONG(elf.size()), digest.data());
    require(digest == expected, "unexpected fixture C digest");
    return elf;
}

static void boundary(const Result& result, uint64_t pc, const char* reason,
                     std::string_view expected_module) {
    require(result.executed && result.dispatches > 0 && result.stage == "boundary" &&
            result.reason == reason && result.module == "eboot.bin" &&
            result.target == "fixture_read", "wrong boundary evidence");
    const auto& id = result.target_identity;
    require(id && id->module == expected_module && id->abi == 0 && id->version == "v1" &&
            id->kind == loader::SymbolKind::function && id->identifier == "fixture_read",
            "wrong target identity");
    const auto& state = result.exit.state;
    require(result.exit.trap_pc == pc && state.rip == pc + 1, "wrong trap or resume PC");
    // The first CALL in C.S must still have its return address and original
    // arguments. The three-byte read destination sits in this sentinel word.
    constexpr uint64_t stack = 0x7ffeffc0; // argc=1 and argv[0]="eboot.bin"
    require(state.rsp == stack - 24 && result.return_pc == 0x8012ac &&
            state.rax == 3 && state.rdi == stack - 2 && state.r11 == stack - 15 &&
            result.caller_word == 0x5555555555555555, "read returned or modified guest state");
}

// Inject failures at exact dispatch boundaries while Unicorn runs the guest.
class ObservedEngine final : public cpu::Engine {
    std::unique_ptr<cpu::Engine> cpu_ = cpu::unicorn();
    unsigned runs{};
public:
    unsigned budgets{};
    std::chrono::steady_clock::time_point wake{};
    bool fail_restore{};
    unsigned contexts{};
    uint64_t cancel_at{};
    std::chrono::steady_clock::time_point observed_deadline{};
    std::stop_source stop_source;
    cpu::GuestMemory& memory() override { return cpu_->memory(); }
    void map(uint64_t a, uint64_t n, unsigned flags) override { cpu_->map(a, n, flags); }
    void write(uint64_t a, std::span<const uint8_t> data) override { cpu_->write(a, data); }
    void read(uint64_t a, std::span<uint8_t> data) override { cpu_->read(a, data); }
    unsigned create(cpu::Registers r) override { ++contexts; return cpu_->create(r); }
    void set_r11(unsigned t, uint64_t v) override { cpu_->set_r11(t, v); }
    bool began_execution() const override { return cpu_->began_execution(); }
    void cancel() override { cpu_->cancel(); }
    cpu::Exit run(unsigned thread, uint64_t budget, std::chrono::steady_clock::time_point deadline,
                  uint64_t stop) override {
        if (fail_restore && ++runs == 3) throw std::runtime_error("restore_failed");
        observed_deadline = deadline;
        auto exit = cpu_->run(thread, budget, deadline, stop);
        if (wake != std::chrono::steady_clock::time_point{} && exit.reason == cpu::Reason::budget &&
            ++budgets == 2)
            std::this_thread::sleep_until(wake);
        if (cancel_at && exit.reason == cpu::Reason::stopped && exit.state.rip == cancel_at)
            stop_source.request_stop();
        return exit;
    }
};

// The worker reaches its own INT3 only after two full quanta. Hold the
// second budget exit until the sleeper is due, independent of CPU speed.
static void budget_wakeup() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    constexpr uint64_t pc = 0x100000;
    constexpr std::array<Trap, 2> traps{{{pc, pc + 1}, {pc + 5, pc + 6}}};
    ObservedEngine engine;
    engine.map(pc, 4096, 5);
    engine.write(pc, Bytes{0xcc, 0x90, 0x90, 0x90, 0x90, 0xcc});
    const auto sleeper = engine.create({.rip = pc});
    const auto worker = engine.create({.rip = pc + 1});
    Session session(engine, std::array{sleeper, worker}, 2, 8, Clock::now() + 5s);
    const auto pending = session.waits.next(traps);
    require(pending.thread == sleeper && pending.exit.reason == cpu::Reason::service, "missing sleeper");
    engine.wake = Clock::now() + 100ms;
    session.waits.sleep_until_ready(pending, 42, engine.wake);
    const auto resumed = session.waits.next(traps);
    require(engine.budgets == 2 && resumed.thread == sleeper && resumed.exit.trap_pc == pc &&
            resumed.exit.state.rip == pc + 1 && session.ticks() == 3, "budget retry delayed sleeper");
    session.waits.validate(42);
    require(!session.waits.delay(resumed, 42, 1), "lost pending return");
    const auto next = session.waits.next(traps);
    require(next.thread == worker && next.exit.trap_pc == pc + 5 && session.ticks() == 4 &&
            session.switches() == 1, "timer repeated or displaced worker");
}

// Enter at generated INT3/RET stubs, supplying the checked submission
// sequence at the renewal boundary. Exercise real RETs with exact stops.
static void submission_budget_checks() {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    constexpr uint64_t pc = 0x100000, stack = 0x200000;
    constexpr std::array<Trap, 3> traps{{{pc, pc + 1}, {pc + 2, pc + 3}, {pc + 4, pc + 5}}};
    enum class Mode { normal, clockless, cancel, expired, overflow, launch, launch_cap, launch_cancel };
    for (auto mode : {Mode::normal, Mode::clockless, Mode::cancel, Mode::expired, Mode::overflow,
                      Mode::launch, Mode::launch_cap, Mode::launch_cancel}) {
        ObservedEngine engine;
        engine.map(pc, 4096, 5);
        engine.map(stack, 4096, 6);
        engine.write(pc, Bytes{0xcc, 0xc3, 0xcc, 0xc3, 0xcc});
        engine.write(stack, std::bit_cast<std::array<uint8_t, 16>>(std::array{pc + 2, pc + 4}));
        const auto thread = engine.create({.rip = pc, .rsp = stack});
        const bool launch = mode == Mode::launch || mode == Mode::launch_cap || mode == Mode::launch_cancel;
        const auto startup = launch ? Clock::time_point::max()
                           : mode == Mode::expired ? Clock::time_point{} : Clock::now() + 5s;
        Session session(engine, std::array{thread}, 8, mode == Mode::launch_cap ? 1u : 2u, startup, false, true);
        if (mode == Mode::normal) session.set_frame_budget(2, 8s, 1);
        else if (mode == Mode::overflow) session.set_frame_budget(UINT_MAX, 8s, {}, true);
        else session.set_frame_budget(2, 8s, 1, true);
        auto event = session.dispatch(traps);
        if (mode == Mode::expired) {
            require(event.exit.reason == cpu::Reason::cancelled && event.exit.detail == "deadline" &&
                    !session.ticks(), "clockless launch bypassed startup deadline");
            continue;
        }
        require(engine.observed_deadline == startup && session.current_deadline() == startup &&
                !session.submission_budget_renewals(), "changed startup budget before first submission");
        if (mode == Mode::launch_cap || mode == Mode::launch_cancel) {
            require(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == pc &&
                    session.ticks() == 1, "clockless launch missed first trap");
            const bool cap = mode == Mode::launch_cap;
            if (!cap) engine.cancel();
            const auto end = session.dispatch({}, traps[1].pc);
            require(end.exit.reason == cpu::Reason::cancelled && end.exit.state.rip == pc + 1 &&
                    end.exit.detail == (cap ? "dispatch_limit" : "cancelled") && session.ticks() == (cap ? 1u : 2u) &&
                    session.current_deadline() == startup && !session.submission_budget_renewals(),
                    "clockless launch bypassed dispatch cap or cancellation before renewal");
            continue;
        }
        if (mode == Mode::overflow) {
            require(event.exit.reason == cpu::Reason::service && session.ticks() == 1, "missing initial trap");
            try {
                session.renew_frame_budget(Clock::now(), 1);
            } catch (const std::runtime_error& error) {
                require(std::string_view(error.what()) == "live_frame_dispatch_overflow" &&
                        session.current_deadline() == startup && !session.submission_budget_renewals(),
                        "overflow altered frame budget");
                continue;
            }
            throw std::runtime_error("clockless dispatch overflow accepted");
        }
        for (unsigned sequence : {1u, 2u}) {
            require(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == traps[sequence - 1].pc &&
                    session.ticks() == 2 * sequence - 1, "wrong generated submission or cumulative ticks");
            const auto completed = Clock::now();
            session.renew_frame_budget(completed, sequence);
            const auto expected = mode == Mode::normal ? completed + (sequence == 1 ? 120s : 8s)
                                                       : Clock::time_point::max();
            require(session.current_deadline() == expected && session.submission_budget_renewals() == sequence,
                    "wrong frame deadline or renewal count");
            if (mode == Mode::cancel) engine.cancel();
            const auto ret = session.dispatch({}, traps[sequence].pc);
            if (mode == Mode::cancel) {
                require(ret.exit.reason == cpu::Reason::cancelled && ret.exit.detail == "cancelled" &&
                        ret.exit.state.rip == pc + 1, "clockless RET bypassed cancellation");
                break;
            }
            require(ret.exit.reason == cpu::Reason::stopped && ret.exit.state.rip == traps[sequence].pc &&
                    ret.exit.state.rsp == stack + 8 * sequence && engine.observed_deadline == expected,
                    "renewed RET missed exact stop or deadline");
            event = session.dispatch(traps);
            require(engine.observed_deadline == expected, "renewed deadline lost after RET");
        }
        if (mode == Mode::cancel) continue;
        require(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == pc + 4,
                "renewed dispatch allowance cut short");
        const auto end = session.dispatch();
        require(end.exit.reason == cpu::Reason::cancelled && end.exit.detail == "dispatch_limit" &&
                end.exit.state.rip == pc + 5 && session.ticks() == 5, "exceeded renewed dispatch allowance");
    }
}

// A generated CALL through a typed slot, followed by a second, unresolved
// CALL. Only a real RET can restore the stack and reach the second boundary.
static void init_env_checks() {
    enum class Case { valid, denied, version, collision, stack, opcode, slot, restore };
    auto run = [](Case test, Limits limits = {}) {
        constexpr uint64_t trap = 0x5000, next = 0x5010;
        auto engine = std::make_unique<ObservedEngine>();
        engine->fail_restore = test == Case::restore;
        engine->map(0x1000, 4096, 5);
        engine->map(0x2000, 8192, 6);
        engine->write(0x1000, Bytes{0xff, 0x15, 0xfa, 0x0f, 0, 0,   // call *0x2000
                                    0xff, 0x15, 0xfc, 0x0f, 0, 0}); // call *0x2008
        engine->map(trap, 4096, 5);
        engine->write(trap, Bytes{0xcc, uint8_t(test == Case::opcode ? 0x90 : 0xc3)});
        engine->write(next, Bytes{0xcc});
        using Word = std::array<uint8_t, 8>;
        engine->write(0x2000, std::bit_cast<Word>(trap));
        engine->write(0x2008, std::bit_cast<Word>(next));

        loader::Binding first;
        first.symbol = "bzQExy189ZI#B#C";
        first.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, first.symbol};
        first.selected = loader::Provider{first.required, loader::ProviderSource::runtime, trap};
        first.decision = loader::BindingDecision::bound;
        first.type = 7;
        first.value = trap;
        first.target = test == Case::slot ? 0x2008 : 0x2000;
        if (test == Case::version) first.selected->identity.version = "257/2";
        loader::Binding second;
        second.deferred = true;
        second.symbol = "later";
        PreparedStartup startup;
        startup.entry = {.rip = 0x1000, .rsp = 0x4000, .rax = 0xabcdef, .rdi = 9,
                         .r11 = 13, .rsi = 17};
        startup.targets = {{trap, &first}, {next, &second}};
        if (test == Case::collision) startup.targets.emplace(trap + 1, &second);
        if (test != Case::denied) startup.init_env = InitEnv{trap, test == Case::stack ? 0x1007u : 0x1006u};
        Result result;
        result.post_join.begin(1, 10, 2);
        result.post_join.finish(0, 20, 2);
        result.pixel_writer_rejection = "invalid_stream_pixel_frame";
        result.event_caller_rejection = "caller_frame_mismatch";
        result.sampler_handoff = SamplerHandoffChecks{"match", "mismatch"};
        result.post_sampler_copy = PostSamplerCopyChecks{"match", "mismatch"};
        result.uc_copy_contract = "both";
        result.restore_checks = {true, true, true, true, true, true, true, true, true, true, true, true, true};
        run_prepared(*engine, startup, result, limits,
                     std::chrono::steady_clock::now() + std::chrono::seconds(1));
        require(!result.post_join.joined.slices && !result.post_join.stop.slices, "reused stale join timing");
        const auto& checks = result.restore_checks;
        require(!result.pixel_writer_rejection && !result.event_caller_rejection && !result.sampler_handoff &&
                !result.post_sampler_copy && !result.uc_copy_contract &&
                !checks.stream_restore && !checks.next && !checks.pending &&
                !checks.context && !checks.command_buffer && !checks.source && !checks.target &&
                !checks.topology && !checks.wrapper && !checks.pixel_topology && !checks.pixel_helper_return &&
                !checks.pixel_packet_bytes && !checks.pixel_packet_end, "reused stale UC evidence");
        Word bytes{};
        engine->read(0x3ff8, bytes);
        if (result.executed && !result.init_env_returned && test != Case::restore)
            require(std::bit_cast<uint64_t>(bytes) == 0x1006 && result.exit.state.rsp == 0x3ff8 &&
                    result.exit.state.rax == 0xabcdef, "failed service mutated guest state");
        return result;
    };
    auto success = [&] {
        auto result = run(Case::valid);
        require(result.init_env_returned && result.reason == "unresolved_call" &&
                result.target == "later" && result.return_pc == 0x100c &&
                result.exit.state.rsp == 0x3ff8 && result.exit.state.rax == 0xabcdef &&
                result.exit.state.rdi == 9 && result.exit.state.r11 == 13 &&
                result.exit.state.rsi == 17, "invalid state after _init_env");
    };
    success();
    auto fault = run(Case::restore, {.max_dispatches = 3});
    require(fault.init_env_returned && fault.dispatches == 3 &&
            fault.exit.reason == cpu::Reason::fault && fault.reason == "restore_failed",
            "lost verified return after backend exception");
    require(run(Case::denied).reason == "service_boundary", "implicit _init_env registration");
    for (auto test : {Case::version, Case::collision}) {
        auto result = run(test);
        require(!result.executed && result.reason == "invalid_init_env_binding",
                "unsafe _init_env binding");
    }
    for (auto test : {Case::stack, Case::opcode, Case::slot}) {
        auto result = run(test);
        require(!result.init_env_returned && result.reason == "invalid_init_env_return",
                "unsafe _init_env return");
    }
    for (unsigned budget : {1, 2}) {
        auto limit = run(Case::valid, {.max_dispatches = budget});
        require(limit.reason == "dispatch_limit" && limit.dispatches == budget &&
                limit.init_env_returned == (budget == 2), "_init_env reset budget");
    }
    std::stop_source stop;
    stop.request_stop();
    auto cancelled = run(Case::valid, {.cancel = stop.get_token()});
    require(!cancelled.executed && cancelled.reason == "cancelled", "cancelled _init_env ran");
    success();
}

static void atexit_checks() {
    enum class Case { valid, callback, stack, guard, overflow_success, opcode, cancel_exit, cancel_guard, fault };
    auto run = [](Case test, Limits limits = {}) {
        constexpr uint64_t entry = 0x1000, slot = 0x2000, trap = 0x5000;
        constexpr unsigned count = 65;
        auto engine = std::make_unique<ObservedEngine>();
        engine->map(entry, 4096, 5);
        engine->map(slot, 8192, 6);
        engine->map(trap, 4096, 5);
        engine->write(trap, Bytes{0xcc, 0x44, 0x89, 0xd8, 0xc3}); // INT3, mov eax,r11d, RET
        if (test == Case::opcode) engine->write(trap + 1, Bytes{0x90});
        engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(trap));

        loader::Binding binding;
        binding.symbol = "8G2LB+A3rzg#B#C";
        binding.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, binding.symbol};
        binding.selected = loader::Provider{binding.required, loader::ProviderSource::runtime, trap};
        binding.decision = loader::BindingDecision::bound;
        binding.type = 7;
        binding.value = trap;
        binding.target = slot;
        PreparedStartup startup;
        startup.entry = {.rip = entry, .rsp = 0x4000, .rax = 0xabcdef, .r11 = 0x1234};
        startup.targets = {{trap, &binding}};
        startup.atexit = AtexitSite{trap, {}, 0};
        auto& site = *startup.atexit;
        site.normal_exit = true;
        site.landing = 0x5100;
        site.allocation_limit = test == Case::overflow_success ? 65 : 64;

        // UD2 makes any failed guest assertion visible as a CPU fault. Each
        // callback checks its own LIFO position before incrementing the marker.
        auto check_marker = [](uint8_t expected) {
            return Bytes{0x80, 0x3c, 0x25, 0, 0x21, 0, 0, expected, // cmp byte [0x2100], expected
                         0x74, 2, 0x0f, 0x0b};                    // je ok, ud2
        };
        auto pc = entry;
        for (unsigned i = 0; i < count; ++i) {
            const uint64_t callback = 0x1800 + 24 * i;
            const auto argument = callback + (test == Case::callback && !i ? 24 : 0);
            Bytes call{0xbf, uint8_t(argument), uint8_t(argument >> 8), 0, 0, // mov edi,callback
                       0xff, 0x14, 0x25, 0, 0x20, 0, 0};                      // call [0x2000]
            site.calls.emplace_back(pc + call.size() + (test == Case::stack && !i), callback);
            // Registration 65 fails when storage cannot grow. Its callback
            // must never execute, and all earlier registrations must survive.
            const bool failed = i == site.allocation_limit;
            call.insert(call.end(), {0x83, 0xf8, uint8_t(failed ? 0xff : 0), // cmp eax,-1 or 0
                                     0x74, 2, 0x0f, 0x0b});
            engine->write(pc, call);
            pc += call.size();
            auto body = check_marker(uint8_t(site.allocation_limit - 1 - i));
            body.insert(body.end(), {0xfe, 0x04, 0x25, 0, 0x21, 0, 0, 0xc3}); // inc byte [0x2100], ret
            if (test == Case::fault && i == 63) {
                body.pop_back();
                body.insert(body.end(), {0x0f, 0x0b}); // UD2 after the marker write
            }
            engine->write(callback, failed ? Bytes{0x0f, 0x0b} : body);
        }
        auto no_callbacks_yet = check_marker(0);
        engine->write(pc, no_callbacks_yet);
        site.stop_pc = pc + no_callbacks_yet.size();
        engine->write(site.stop_pc, Bytes{0x0f, 0x0b});
        if (test == Case::guard || test == Case::cancel_guard) site.guard = site.calls[63].second;
        if (test == Case::cancel_exit || test == Case::cancel_guard) {
            engine->cancel_at = site.stop_pc;
            limits.cancel = engine->stop_source.get_token();
        }

        Result result;
        run_prepared(*engine, startup, result, limits,
                     std::chrono::steady_clock::now() + std::chrono::seconds(1));
        std::array<uint8_t, 1> marker{};
        engine->read(0x2100, marker);
        if (engine->cancel_at) {
            std::array<uint8_t, 8> word{};
            engine->read(0x3ff8, word);
            require(engine->stop_source.stop_requested() && result.reason == "cancelled" &&
                    result.exit.reason == cpu::Reason::cancelled && result.atexit_returns == 65 &&
                    engine->contexts == 1 && std::bit_cast<uint64_t>(word) == site.calls.back().first,
                    "exit cancellation lost or callback frame prepared");
        }
        if (limits.max_dispatches == 1) {
            // Unicorn restores the cancelled context without executing an instruction.
            auto saved = engine->run(0, 1, std::chrono::steady_clock::time_point::max(), 0);
            require(saved.reason == cpu::Reason::cancelled && saved.state.r11 == 0 &&
                    result.reason == "dispatch_limit" && result.dispatches == 1 &&
                    result.exit.state.r11 == saved.state.r11, "stale R11 at dispatch limit");
        }
        if (test == Case::fault)
            require(marker[0] == 1 && result.reason == "invalid_instruction" &&
                    result.exit.reason == cpu::Reason::fault && !result.callbacks_returned,
                    "fault after guest write counted as a callback return");
        else
            require(marker[0] == result.callbacks_returned, "guest callback count mismatch");
        return result;
    };
    auto success = [&] {
        auto result = run(Case::valid);
        require(result.reason == "normal_exit" && result.atexit_returns == 65 &&
                result.callbacks_returned == 64, "atexit return or callback order");
    };
    success();
    auto overflow = run(Case::overflow_success);
    require(overflow.reason == "normal_exit" && overflow.callbacks_returned == 65,
            "dynamic registration failed");
    for (auto test : {Case::callback, Case::stack, Case::opcode}) {
        auto rejected = run(test);
        require(rejected.reason == "invalid_atexit_call" && !rejected.atexit_returns &&
                !rejected.callbacks_returned && rejected.exit.state.rax == 0xabcdef &&
                rejected.exit.state.rsp == 0x3ff8, "invalid atexit call changed state");
    }
    run(Case::cancel_exit);
    run(Case::cancel_guard);
    run(Case::valid, {.max_dispatches = 1});
    run(Case::fault);
    auto guarded = run(Case::guard);
    require(guarded.reason == "guarded_exit_callback" && guarded.atexit_returns == 65 &&
            !guarded.callbacks_returned, "guarded callback executed");
    auto limited = run(Case::valid, {.max_dispatches = 2});
    require(limited.reason == "dispatch_limit" && limited.atexit_returns == 1 &&
            !limited.callbacks_returned, "atexit ran a callback at budget exhaustion");
    std::stop_source stop;
    stop.request_stop();
    auto cancelled = run(Case::valid, {.cancel = stop.get_token()});
    require(cancelled.reason == "cancelled" && !cancelled.executed &&
            !cancelled.callbacks_returned, "cancelled atexit ran");
    success();
}

int main(int argc, char** argv) {
    require(argc == 2, "expected generated C ELF");
    auto elf = fixture(argv[1]);
    loader::Reader read = [&](std::string_view name) -> std::optional<Bytes> {
        if (name == "eboot.bin") return elf;
        return std::nullopt;
    };
    auto eager = run_generated("eboot.bin", read, {});
    require(!eager.executed && !eager.dispatches &&
            eager.reason == "eboot.bin:unresolved_symbol:6:fixture_read",
            "eager import escaped preflight");

    // Retain C's indirect CALL and slot, but describe it as a lazy PLT relocation.
    elf[0x270] = 7;  // R_X86_64_GLOB_DAT -> R_X86_64_JUMP_SLOT
    elf[0x488] = 23; // DT_RELA -> DT_JMPREL
    elf[0x498] = 2;  // DT_RELASZ -> DT_PLTRELSZ
    elf[0x4a8] = 20; // DT_RELAENT -> DT_PLTREL
    elf[0x4b0] = 7;  // DT_RELA
    auto lazy = loader::plan("eboot.bin", read);
    require(lazy.blockers.empty() && lazy.bindings.size() == 1 &&
            lazy.bindings.front().deferred, "expected one deferred call");

    constexpr uint64_t service = 0x70000000, unresolved = 0x71000000;
    loader::LinkOptions options;
    options.providers.push_back({{"one", 0, "v1", loader::SymbolKind::function, "fixture_read"},
                                 loader::ProviderSource::runtime, service});
    auto run = [&](Limits limits = {}) { return run_generated("eboot.bin", read, options, limits); };
    auto mistyped = options;
    mistyped.providers.front().identity.kind = loader::SymbolKind::data;
    auto rejected = run_generated("eboot.bin", read, mistyped);
    require(!rejected.executed && !rejected.dispatches &&
            rejected.reason == "eboot.bin:incompatible_callable:7:fixture_read",
            "invalid provider fell back to a deferred call");

    // Replace the redundant SysV hash tag with DT_INIT. GNU hash remains.
    elf[0x508] = 12;
    auto invalid = run();
    require(!invalid.executed && !invalid.dispatches &&
            invalid.reason == "eboot.bin:invalid_initializer", "hash address accepted as code");
    // DT_INIT reaches the service before control can transfer to entry.
    elf[0x510] = 0x80;
    elf[0x511] = 0x12;
    auto init = run();
    if (init.reason == "unicorn_host_cache_unavailable") return 77;
    require(init.executed && init.in_initializer && init.reason == "service_boundary" &&
            init.exit.trap_pc == service && init.return_pc == 0x8012ac &&
            init.exit.state.rsp == 0x7ffeffc0 - 32, "initializer silently skipped");
    elf[0x508] = 4;
    elf[0x510] = 0x30;
    elf[0x511] = 0x02;

    // The provider overlaps the ELF. A setup error must not mask a stop
    // requested while the synchronous reader still owns control.
    auto conflict = options;
    conflict.providers.front().address = 0x801280;
    std::stop_source during_read;
    auto interrupted = run_generated("eboot.bin", [&](std::string_view name) {
        during_read.request_stop();
        return read(name);
    }, conflict, {.cancel = during_read.get_token()});
    require(!interrupted.executed && !interrupted.dispatches && interrupted.stage == "preflight" &&
            interrupted.reason == "cancelled", "reader cancellation reached backend setup");
    auto timed_out = run_generated("eboot.bin", [&](std::string_view name) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        return read(name);
    }, conflict, {.timeout = std::chrono::milliseconds{1}});
    require(!timed_out.executed && !timed_out.dispatches && timed_out.stage == "preflight" &&
            timed_out.reason == "deadline", "reader timeout reached backend setup");

    auto first = run();
    if (first.reason == "unicorn_host_cache_unavailable") return 77;
    budget_wakeup();
    submission_budget_checks();
    init_env_checks();
    atexit_checks();
    constructor_service_checks();
    {
        auto engine = cpu::unicorn();
        engine->map(0x2000, 4096, 4);
        auto& memory = engine->memory();
        services::UserService user, independent;
        auto reject = [&](uint64_t address, std::string_view reason) {
            try {
                user.initialize(memory, address);
            } catch (const std::runtime_error& error) {
                if (reason == error.what()) return;
                throw;
            }
            throw std::runtime_error("unexpected user service initialization");
        };
        reject(0, "user_service_unreadable");
        reject(0x2ffd, "user_service_unreadable");
        reject(0x2ffc, "unsupported_user_service_priority");
        require(!user.priority(), "failed user initialization changed state");
        // End exactly at a read-only page boundary. Only four bytes are required.
        engine->write(0x2ffc, std::array<uint8_t, 4>{0xbc, 2, 0, 0});
        require(!user.initialize(memory, 0x2ffc) && user.priority() == 700 && !independent.priority(),
                "wrong user service state");
        reject(0x2ffc, "user_service_already_initialized");
        require(!independent.initialize(memory, 0x2ffc) && independent.priority() == 700 &&
                user.priority() == 700, "user service session leak");
    }
    {
        services::VideoOut output, other;
        auto reject = [&](uint64_t user, uint64_t bus, uint64_t index, uint64_t param,
                          std::string_view reason = "unsupported_video_out_configuration") {
            try {
                output.open(user, bus, index, param);
            } catch (const std::runtime_error& error) {
                if (reason == error.what()) return;
                throw;
            }
            throw std::runtime_error("accepted unsupported video output");
        };
        reject(0, 0, 0, 0);
        reject(255, 1, 0, 0);
        reject(255, 0, 1, 0);
        reject(255, 0, 0, 0x100000000ull);
        require(!output.lookup(1), "invalid open allocated a port");
        const auto handle = output.open(255, 0, 0, 0);
        const auto* port = output.lookup(handle);
        require(handle == 1 && port && port->user == 255 && !port->bus && !port->index &&
                !output.lookup(0) && !output.lookup(2) && !other.lookup(handle), "invalid port ownership");
        reject(255, 0, 0, 0, "video_out_already_open");
        require(output.lookup(handle) == port && other.open(255, 0, 0, 0) == 1 &&
                other.lookup(handle) != port, "shared or overwritten port");
    }
    {
        auto intent_cpu = cpu::unicorn();
        intent_cpu->map(0x2000, 4096, 6);
        auto& memory = intent_cpu->memory();
        services::GameIntent intent;
        auto reject = [&](uint64_t address, std::string_view reason) {
            try {
                intent.initialize(memory, address);
            } catch (const std::runtime_error& error) {
                if (reason == error.what()) return;
                throw;
            }
            throw std::runtime_error("unexpected game-intent success");
        };
        reject(0x3000 - 39, "game_intent_unreadable");
        reject(0x2000, "unsupported_game_intent_parameters");
        std::array<uint8_t, 40> record{}, after{};
        record[0] = 40;
        intent_cpu->write(0x2000, record);
        if (intent.initialize(memory, 0) != 0x80553804u || intent.initialize(memory, 0x2000) ||
            memory.read(0x2000, after) != cpu::CopyResult::ok || after != record)
            throw std::runtime_error("game-intent state or parameter mutation");
        reject(0x2000, "game_intent_already_initialized");
        if (services::GameIntent{}.initialize(memory, 0x2000))
            throw std::runtime_error("game-intent state leaked between sessions");
    }
    boundary(first, service, "service_boundary", "one");
    auto other = options;
    other.providers.front().identity.module = "two";
    boundary(run_generated("eboot.bin", read, other), service, "service_boundary", "two");
    loader::LinkOptions missing;
    missing.imports[{"eboot.bin", 1}] = {"required", 0, "v1", loader::SymbolKind::function, "fixture_read"};
    boundary(run_generated("eboot.bin", read, missing), unresolved, "unresolved_call", "required");

    std::stop_source stop;
    stop.request_stop();
    auto cancelled = run({.cancel = stop.get_token()});
    require(!cancelled.executed && !cancelled.dispatches && cancelled.reason == "cancelled",
            "pre-cancelled session ran");
    auto expired = run({.timeout = std::chrono::milliseconds{0}});
    require(!expired.executed && !expired.dispatches && expired.reason == "deadline",
            "expired session ran");
    auto exhausted = run({.max_dispatches = 1});
    require(exhausted.executed && exhausted.dispatches == 1 && exhausted.reason == "dispatch_limit",
            "dispatch budget not enforced");

    elf[0x280] = 0xcc; // Unregistered INT3 at entry.
    auto fault = run();
    require(fault.executed && fault.reason == "unknown_service" && fault.target.empty() &&
            fault.exit.trap_pc == 0x801280, "unexpected trap accepted");
    elf[0x280] = 0x49;
    boundary(run(), service, "service_boundary", "one");
}
