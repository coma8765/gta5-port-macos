#include "runtime/bounded.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"

#include <array>
#include <bit>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t first = 0x70000000, callbacks = first + 4096, lazy = 0x71000000;

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void check(const std::vector<uint8_t>& bytes, bool provide, Limits limits = {}, bool resume = false) {
    loader::NativeDependency libc{"libc.prx", "libc", "libc", 0x101, 1, 0x209,
                                  loader::NativeStartup::stateless, {}};
    if (provide) libc.exports.push_back({"bzQExy189ZI", loader::SymbolKind::function, first});
    auto read = [&](std::string_view name) -> std::optional<std::vector<uint8_t>> {
        if (name == "eboot.bin") return bytes;
        return {};
    };
    auto plan = loader::plan_typed("eboot.bin", read, {.native_dependencies = {libc}});
    auto prefix = verify_native_prefix(plan, bytes);
    // Independent LLD map and disassembly of the --libc variant in native.py.
    require(prefix.slot == 0x8062d0 && prefix.resume_pc == 0x802019 &&
            plan.bindings.size() == 2 && plan.bindings[0].target == prefix.slot &&
            plan.bindings[0].deferred == !provide && plan.bindings[1].deferred &&
            plan.bindings[1].target == 0x8062d8 && plan.bindings[1].symbol == "8G2LB+A3rzg#D#E",
            "unexpected native imports");

    auto engine = cpu::unicorn();
    const auto& main = plan.modules.front();
    for (const auto& s : main.module.segments) {
        auto address = main.bias + s.vaddr;
        engine->map(address & ~4095ull, 4096, s.flags);
        engine->write(address, std::span(bytes).subspan(s.offset, s.filesz));
    }
    PreparedStartup startup;
    relocate(*engine, plan, startup);
    engine->map(callbacks, 4096, 5);
    engine->write(callbacks, std::array<uint8_t, 2>{0xcc, 0xcc});
    engine->map(0x7ffee000, 8192, 6);
    auto fs = native_tls(*engine, plan, 0x60000000);
    startup.entry = native_entry(*engine, plan, bytes, std::array{main.name},
                                 0x7fff0000, fs, callbacks, callbacks + 1);
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> data;
        require(engine->memory().read(address, data) == cpu::CopyResult::ok, "unreadable word");
        return std::bit_cast<uint64_t>(data);
    };
    if (resume) {
        startup.entry.rax = 0x5678;
        startup.init_env = InitEnv{first, prefix.resume_pc};
        engine->write(first + 1, std::array<uint8_t, 1>{0xc3});
    }
    Result result;
    run_prepared(*engine, startup, result, limits,
                 std::chrono::steady_clock::now() + std::chrono::seconds(1));
    require(!word(0x8062b0), "early constructor");
    require(word(prefix.slot) == (provide ? first : lazy) &&
            word(0x8062d8) == (provide ? lazy : lazy + 1), "wrong PLT slots");
    if (!limits.max_dispatches || limits.cancel.stop_requested()) {
        require(!result.executed && !result.dispatches && !result.target_identity &&
                result.reason == (limits.cancel.stop_requested() ? "cancelled" : "dispatch_limit"),
                "interrupted startup ran");
        return;
    }

    const auto& regs = result.exit.state;
    require(result.init_env_returned == resume, "unexpected init_env return state");
    if (resume) {
        libc.exports.push_back({"8G2LB+A3rzg", loader::SymbolKind::function, first + 2});
        const auto eager = loader::plan_typed("eboot.bin", read, {.native_dependencies = {libc}});
        require(eager.blockers.empty() && eager.bindings.size() == 2 &&
                eager.bindings[1].decision == loader::BindingDecision::bound,
                "expected a bound callback import");
        try {
            verify_callback_prefix(eager, bytes);
            throw std::runtime_error("accepted bound callback import");
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) != "native_callback_not_deferred") throw;
        }
        const auto next = verify_callback_prefix(plan, bytes);
        require(next.slot == 0x8062d8 && next.resume_pc == 0x802021 &&
                result.reason == "unresolved_call" && result.target == "8G2LB+A3rzg#D#E" &&
                result.exit.trap_pc == lazy && regs.rip == lazy + 1 &&
                result.return_pc == next.resume_pc && result.caller_word == 0x5678 &&
                regs.rsp == 0x7ffeff98 && regs.rdi == callbacks + 1 && regs.rax == 0x5678,
                "wrong callback boundary");
        return;
    }
    auto pc = provide ? first : lazy;
    require(result.executed && result.stage == "boundary" && result.module == main.name &&
            result.reason == (provide ? "service_boundary" : "unresolved_call") &&
            result.exit.reason == cpu::Reason::service && result.exit.trap_pc == pc &&
            regs.rip == pc + 1 && result.return_pc == prefix.resume_pc && result.caller_word == 0,
            "wrong call boundary");
    require(result.target == "bzQExy189ZI#D#E" && result.target_identity &&
            result.target_identity->identifier == result.target &&
            result.target_identity->module == "libc.prx" && result.target_identity->abi == 0x209 &&
            result.target_identity->version == "257/1" &&
            result.target_identity->kind == loader::SymbolKind::function, "wrong typed identity");
    require(regs.rsp == 0x7ffeff98 && regs.rsi == callbacks + 1 && regs.fs == 0x60000000 &&
            regs.rdi == 0x7ffeffd0 && word(regs.rdi) == 1 && word(regs.rdi + 8) == 0x7ffefff6 &&
            !word(regs.rdi + 16) && word(regs.rdi - 8) == callbacks, "wrong call frame");
}
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    check(bytes, true, {.max_dispatches = 0});
    check(bytes, true);
    check(bytes, true, {}, true);
    check(bytes, false);
    std::stop_source stop;
    stop.request_stop();
    check(bytes, true, {.cancel = stop.get_token()});
    check(bytes, true, {}, true);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
