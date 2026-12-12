#include "runtime/session.hpp"
#include "runtime/generated_startup.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace ps5::runtime {
namespace {
uint64_t stack_word(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, 8> bytes{};
    if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("init_stack_unreadable");
    return std::bit_cast<uint64_t>(bytes);
}

bool valid_arguments(cpu::Engine& engine, const PreparedStartup& startup, const cpu::Registers& regs) {
    const auto& expected = startup.argument_record;
    if (expected.size() < 3 || expected.size() > native_argument_limit + 2 || expected.front() != expected.size() - 2 ||
        expected.back() || regs.rdi != expected.front() || regs.rsi != startup.entry.rdi + 8 ||
        regs.rdx) return false;
    // Bound the read by the prepared record, never by mutable guest argc.
    std::array<uint8_t, (native_argument_limit + 2) * sizeof(uint64_t)> buffer{};
    auto record = std::span(buffer).first(expected.size() * sizeof(uint64_t));
    return engine.memory().read(startup.entry.rdi, record) == cpu::CopyResult::ok &&
           std::ranges::equal(std::as_bytes(record), std::as_bytes(std::span(expected)));
}

// Qualify the direct CALL and RIP-relative PLT jump before dispatching
// a constructor service. Only immutable executable bytes may supply them.
bool service_call(cpu::Engine& engine, const DtInit& init, uint64_t ret, uint64_t slot) {
    if (ret < init.text_begin + 5 || ret >= init.text_end) return false;
    std::array<uint8_t, 5> call{};
    engine.read(ret - 5, call);
    if (call[0] != 0xe8) return false;
    auto displacement = [](auto bytes) {
        return std::bit_cast<int32_t>(std::array<uint8_t, 4>{
            bytes[bytes.size()-4], bytes[bytes.size()-3], bytes[bytes.size()-2], bytes.back()});
    };
    const auto plt = ret + displacement(call);
    if (plt < init.text_begin || plt > init.text_end - 6) return false;
    std::array<uint8_t, 6> jump{};
    engine.read(plt, jump);
    return jump[0] == 0xff && jump[1] == 0x25 && plt + 6 + displacement(jump) == slot;
}
}

Event Session::run_dt_init(Event event, std::span<const Trap> traps,
                           const PreparedStartup& startup, std::stop_token cancel) try {
    const auto& init = *startup.dt_init;
    const auto caller = event.exit.state;
    if (!init.address || init.return_pc != caller.rip + 5 || caller.rsp < 48 ||
        caller.rsp % 16 || !startup.constructors.empty() || !returned)
        throw std::runtime_error("invalid_dt_init_entry");
    auto stopped = [&](uint64_t pc) {
        event = dispatch(traps, pc);
        if (event.exit.reason != cpu::Reason::stopped) return false;
        if (event.exit.state.rip != pc || event.exit.state.fs != caller.fs)
            throw std::runtime_error("invalid_init_checkpoint");
        return true;
    };
    if (!stopped(init.address)) return event;
    if (event.exit.state.rsp != caller.rsp - 8 ||
        stack_word(engine, caller.rsp - 8) != init.return_pc)
        throw std::runtime_error("invalid_init_frame");
    entered_init = true;

    auto serve = [&](uint64_t ceiling) {
        const auto pc = event.exit.trap_pc;
        if (event.exit.reason != cpu::Reason::service ||
            std::ranges::find(init.services, pc) == init.services.end()) return false;
        const auto& binding = *startup.targets.at(pc);
        if (entered_main && !binding.symbol.starts_with("8zTFvBIAIN8#")) return false;
        const auto regs = event.exit.state;
        auto ret = stack_word(engine, regs.rsp);
        if ((regs.rsp & 15) != 8 || regs.rsp >= ceiling ||
            !service_call(engine, init, ret, binding.target) ||
            (binding.symbol.starts_with("tsvEmnenz48#") &&
             (regs.rdi < init.text_begin || regs.rdi >= init.text_end)))
            throw std::runtime_error("invalid_constructor_call");
        if (entered_main) {
            const auto& fill = startup.main_call->zero_fills.at(main_services);
            if (ret != fill.return_pc || regs.rdi != fill.destination || regs.rsi ||
                regs.rdx != fill.length) throw std::runtime_error("unexpected_main_memset");
        }
        if (cancel.stop_requested() || elapsed == max_ticks ||
            std::chrono::steady_clock::now() >= deadline) {
            event = dispatch({}, ret);
            return false;
        }
        constructor_services.invoke(engine, event.thread, binding, regs, pc);
        event = dispatch({}, ret);
        if (event.exit.reason != cpu::Reason::stopped) return false;
        if (event.exit.state.rip != ret || event.exit.state.rsp != regs.rsp + 8 ||
            event.exit.state.fs != caller.fs) throw std::runtime_error("invalid_service_return");
        return true;
    };
    for (auto target : init.targets) {
        if (!stopped(init.indirect_call)) return event;
        const auto sp = event.exit.state.rsp;
        if (event.exit.state.rax != target || sp != caller.rsp - 32)
            throw std::runtime_error("unexpected_constructor");
        if (!stopped(target)) return event;
        const auto resume = init.indirect_call + 2;
        if (event.exit.state.rsp != sp - 8 || stack_word(engine, sp - 8) != resume)
            throw std::runtime_error("invalid_constructor_frame");
        while (!stopped(resume)) {
            if (!serve(sp - 8)) return event;
            ++completed_services;
        }
        if (event.exit.state.rsp != sp) throw std::runtime_error("invalid_constructor_return");
        ++completed_ctors;
    }
    if (!stopped(init.return_pc)) return event;
    if (event.exit.state.rsp != caller.rsp) throw std::runtime_error("invalid_init_return");
    finished_init = true;
    if (!startup.main_call) {
        event.exit.detail = "dt_init_returned";
        return event;
    }

    const auto& main = *startup.main_call;
    if (!stopped(main.address)) return event;
    const auto regs = event.exit.state;
    if (regs.rsp != caller.rsp - 8 || stack_word(engine, regs.rsp) != main.return_pc ||
        !valid_arguments(engine, startup, regs))
        throw std::runtime_error("invalid_main_frame");
    entered_main = true;
    while (!stopped(main.return_pc)) {
        if (main_services == main.zero_fills.size() || !serve(regs.rsp)) return event;
        ++main_services;
    }
    if (event.exit.state.rsp != caller.rsp) throw std::runtime_error("invalid_main_return");
    event.exit.detail = "main_returned";
    return event;
} catch (const std::exception& error) {
    // Preserve the last checkpoint or service trap for fault diagnostics.
    engine.cancel();
    event.exit.reason = cpu::Reason::fault;
    event.exit.detail = error.what();
    return event;
}
}
