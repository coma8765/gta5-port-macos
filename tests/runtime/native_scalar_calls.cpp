#include "runtime/native_scalar_calls.hpp"
#include "cpu/native_session.hpp"
#include "runtime/session.hpp"
#include "runtime/service_index.hpp"

#include <array>
#include <bit>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;
namespace {
#include "service_fixture.inc"

constexpr uint64_t code = 0x1800000, ret = code + 5, plt = code + 0x80;
constexpr uint64_t done = code + 0x100, stub = code + 8192;
constexpr uint64_t data = code + 16384, slot = data + 4096, sp = data + 8192, fs = data + 2048;
constexpr std::array traps{Trap{stub, stub + 1}, Trap{done, done + 1}};

void check(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}

loader::Binding binding(uint64_t pc, uint64_t slot, std::string nid) {
    loader::Binding b;
    b.symbol = nid + "#B#Z";
    b.type = 7;
    b.target = slot;
    b.value = pc;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, pc};
    b.decision = loader::BindingDecision::bound;
    return b;
}

enum class Case { ready, sine, disjoint, repeat, last_tick, short_budget, traced, competing, stale,
                  tight, poll, interrupted, parked, expired };

void exercise(Case scenario, bool scoped = false) {
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    const bool execute_only = scenario == Case::disjoint;
    engine->map(code - 4096, 3 * 4096, execute_only ? 1 : 5);
    engine->map(stub, 4096, 5);
    engine->map(data, 16384, 6);
    engine->protect_data(data, 16384, 6);
    engine->write(code, service_image);
    engine->write(done, std::array<uint8_t, 1>{0xcc});
    engine->write(stub, std::array<uint8_t, 2>{0xcc, 0xc3});
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(stub));
    const bool loop = scenario == Case::repeat || scenario == Case::last_tick;
    const cpu::Registers initial{.rip = loop ? code + 0x60 : code, .rsp = sp, .fs = fs,
                                 .rax = 31, .rsi = data + 1024, .rcx = 2};
    const auto thread = engine->create(initial);
    engine->set_scalar_result(thread, -0.0f);
    check(cpu::prepare_arm_session(*engine, std::chrono::steady_clock::now() + std::chrono::seconds(5)),
          "runtime scalar admission");
    auto* native = cpu::native_service_text(*engine);
    check(native, "missing native owner");
    DirectServiceCalls direct(*engine, code, code + 8192);
    LibcContinuation range{code, code + 8192, data, data + 16384, 0};
    const auto symbol = binding(stub, slot, scenario == Case::sine ? services::sinf_nid : services::cosf_nid);
    auto imported = dynamic_import(symbol, stub);
    imported.ordinary = true;
    std::unordered_map<uint64_t, DynamicImport> imports{{stub, imported}};
    NativeScalarCalls calls(*native, direct, range, initial, {}, traps, imports);
    check(!calls.empty(), "missing verified scalar");
    if (scenario == Case::stale) engine->write(ret, std::array<uint8_t, 3>{0x90, 0x90, 0x90});
    unsigned joined{};
    if (scenario == Case::disjoint) {
        const cpu::GpuWriteRange fence{data + 3 * 4096, 8};
        check(engine->defer_gpu_writes({&fence, 1}, [&] { ++joined; }), "disjoint fence");
        std::array<uint8_t, 5> bytes;
        check(engine->memory().read(code, bytes) == cpu::CopyResult::protected_access &&
              direct.compiled(ret, slot, plt) &&
              engine->memory().read(code, bytes) == cpu::CopyResult::protected_access,
              "instruction proof granted guest data access");
    }
    if (scenario == Case::ready) {
        const auto& request = calls.request;
        auto admit = [&](uint64_t rsp, uint64_t tls, uint64_t target, uint64_t jump) {
            return request.admit(request.context, stub, rsp, tls, ret, target, jump);
        };
        check(admit(sp - 8, fs, slot, plt) && !admit(sp, fs, slot, plt) &&
              !admit(sp + 8, fs, slot, plt) && !admit(sp - 8, fs + 1, slot, plt) &&
              !admit(sp - 8, fs, slot + 8, plt) && !admit(sp - 8, fs, slot, plt + 1),
              "frame or exact PLT");
        range.allocator = PlatformCall{.return_pc = ret};
        check(!admit(sp - 8, fs, slot, plt), "reserved callback caller");
        range.allocator.reset();
        const std::array duplicate{Trap{stub, stub + 2}, traps[0]};
        check(NativeScalarCalls(*native, direct, range, initial, {}, duplicate, imports).empty(),
              "bypassed first allowlist entry");
        imports.at(stub).ordinary = false;
        check(NativeScalarCalls(*native, direct, range, initial, {}, traps, imports).empty(),
              "nonordinary binding");
    }
    using Clock = std::chrono::steady_clock;
    const auto cost = scoped ? 1u : 2u;
    const auto limit = scenario == Case::short_budget ? cost : scenario == Case::repeat ? 1 + 2*cost : 1 + cost;
    // CALL, JMP, INT3. At three charges the trap belongs to the adapter's
    // last poll. At four, the following C3, MOV, JMP, INT3 exactly fit.
    const unsigned quantum = scenario == Case::tight ? 4 : scenario == Case::poll ? 3 : 64;
    const auto deadline = scenario == Case::expired ? Clock::time_point{} : scoped ? Clock::now() + std::chrono::seconds(5) : Clock::time_point::max();
    Session session(*engine, std::array{thread}, quantum, limit, deadline, false, true);
    Clock::duration measured{};
    session.measure_engine_time(measured);
    if (!scoped) session.enable_fast_service_ret();
    if (scenario == Case::traced) session.trace_counts[stub] = 0;
    if (scenario == Case::competing) session.enqueue(engine->create(initial));
    if (scenario == Case::parked) {
        const auto other = engine->create(initial);
        session.enqueue(other);
        session.waits.park({other, {cpu::Reason::service, initial, "int3", stub}}, ret);
    }
    std::atomic_bool interrupted{scenario == Case::interrupted};
    cpu::NativeScalarService::Scoped owner{interrupted};
    ServiceIndex index;
    for (auto trap : traps) index.insert(trap);
    if (scoped) {
        calls.request.max_calls = 8;
        calls.request.scoped = &owner;
    }
    const auto event = scoped ? session.waits.next(index, &calls.request)
                              : session.dispatch(traps, 0, nullptr, nullptr, &calls);
    if (scenario == Case::expired) {
        check(event.exit.reason == cpu::Reason::cancelled && event.exit.detail == "deadline" &&
              !session.ticks() && !calls.request.completed, "expired scoped owner");
        return;
    }
    const auto hits = scenario == Case::repeat ? 2u : unsigned(scenario == Case::ready ||
        scenario == Case::sine || scenario == Case::disjoint || scenario == Case::last_tick ||
        scenario == Case::tight);
    // The second trap still executes at the dispatch limit. Its helper must
    // remain uncalled when there is no room to return and continue again.
    const bool finished = hits && scenario != Case::last_tick;
    check(event.thread == thread && event.exit.reason == cpu::Reason::service &&
          event.exit.trap_pc == (finished ? done : stub) && event.exit.state.rsp == (finished ? sp : sp - 8),
          "incorrect stop");
    float expected = -0.0f;
    for (unsigned i = 0; i < hits; ++i)
        expected = scenario == Case::sine ? services::guest_sinf(expected) : services::guest_cosf(expected);
    check(event.exit.state.rax == 31 && std::bit_cast<uint32_t>(engine->scalar_args(thread)[0]) ==
          std::bit_cast<uint32_t>(expected), "incorrect scalar result");
    const auto dynamic = scoped ? 0u : hits;
    check(session.ticks() == 1 + cost * hits && !session.switches() && session.main_returns() == dynamic &&
          session.continued_libc_calls() == dynamic && session.fast_service_ret_count() == dynamic &&
          calls.completed == dynamic && calls.request.completed == hits && !calls.pending,
          "logical dispatch or service count");
    if (scenario == Case::traced) check(session.trace_counts.at(stub) == 1, "lost trace");
    check(!joined && !direct.known(ret, slot), "published GPU work or warmed paused cache");
    engine->finish_gpu_writes();
    check(joined == unsigned(scenario == Case::disjoint), "lost or duplicate GPU publication");
    if (hits) {
        const auto exhausted = session.dispatch(traps);
        check(exhausted.exit.reason == cpu::Reason::cancelled && exhausted.exit.detail == "dispatch_limit" &&
              exhausted.exit.state.rip == event.exit.state.rip &&
              exhausted.exit.state.rsp == event.exit.state.rsp, "stale last state");
    }
}
}

int main() {
    for (const auto scenario : {Case::ready, Case::sine, Case::disjoint, Case::repeat, Case::last_tick,
                                Case::short_budget, Case::traced, Case::competing, Case::stale})
        exercise(scenario);
    for (const auto scenario : {Case::ready, Case::sine, Case::repeat, Case::last_tick,
                                Case::short_budget, Case::traced, Case::competing, Case::stale,
                                Case::tight, Case::poll, Case::interrupted, Case::parked, Case::expired})
        exercise(scenario, true);
}
