#include "runtime/native_startup.hpp"

#include <bit>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

static void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template <typename F>
static void rejects(std::string_view expected, F operation) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        if (error.what() == expected) return;
        throw;
    }
    throw std::runtime_error("unexpected native startup acceptance");
}

int main(int argc, char** argv) try {
    require(argc == 2, "expected native fixture");
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    auto plan = loader::plan("eboot.bin", [&](auto) { return bytes; });
    auto prefix = verify_native_prefix(plan, bytes);
    // Pinned LLD link map and independent disassembly of native.py.
    require(prefix.slot == 0x806220 && prefix.resume_pc == 0x802019 &&
            plan.bindings.size() == 1 && plan.bindings.front().deferred &&
            plan.bindings.front().symbol == "probe", "wrong native import");
    auto& main = plan.modules.front().module;
    auto bad = bytes;
    bad[0x100a] = 0xcc;
    rejects("native_entry_unverified", [&] { verify_native_prefix(plan, bad); });
    bad = bytes;
    bad[0x102e] ^= 1;
    rejects("native_init_owner_unverified", [&] { verify_native_prefix(plan, bad); });
    bad = bytes;
    bad[0x1112] ^= 1;
    rejects("native_slot_unverified", [&] { verify_native_prefix(plan, bad); });
    rejects("native_text_truncated", [&] { verify_native_prefix(plan, std::span(bytes).first(4096)); });
    main.init_array_size = 8;
    rejects("native_initializers_unverified", [&] { verify_native_prefix(plan, bytes); });
    main.init_array_size = 0;

    auto engine = cpu::unicorn();
    main.tls = loader::Segment{};
    rejects("native_tls_template_unverified", [&] { native_tls(*engine, plan, 0x60000000); });
    main.tls.reset();
    const auto fs = native_tls(*engine, plan, 0x60000000);
    for (const auto& s : main.segments) {
        auto address = 0x800000 + s.vaddr;
        engine->map(address & ~4095ull, 4096, s.flags);
        engine->write(address, std::span(bytes).subspan(s.offset, s.filesz));
    }
    engine->map(0x70000000, 4096, 5);
    // Generated probe is a real guest function with an INT3 followed by RET.
    engine->write(0x70000000, std::array<uint8_t, 4>{0xcc, 0xcc, 0xcc, 0xc3});
    using Word = std::array<uint8_t, 8>;
    engine->map(0x7ffee000, 8192, 6);
    const std::array<std::string, 2> args{"alpha", "beta"};
    auto prepare = [&](auto argv, uint64_t tcb = 0x60000000) {
        return native_entry(*engine, plan, bytes, argv, 0x7fff0000, tcb, 0x70000000, 0x70000001);
    };
    engine->write(prefix.slot, std::bit_cast<Word>(uint64_t{0x70000003}));
    rejects("native_target_invalid", [&] { prepare(args); });
    engine->write(prefix.slot, std::bit_cast<Word>(uint64_t{0x70000002}));
    rejects("native_argument_invalid", [&] { prepare(std::array{std::string(4096, 'x')}); });
    rejects("native_tls_uninitialized", [&] { prepare(args, fs + 4096); });
    auto regs = prepare(args);
    auto read = [&](uint64_t address) {
        Word word{};
        engine->read(address, word);
        return std::bit_cast<uint64_t>(word);
    };
    require(!engine->began_execution() && regs.rip == 0x802000 && regs.rdi == 0x7ffeffd0 &&
            regs.rsp == 0x7ffeffc8 && regs.rsi == 0x70000001 && regs.fs == 0x60000000 &&
            read(regs.rsp) == 0x70000000 && read(regs.rdi) == 2 &&
            read(regs.rdi + 8) == 0x7ffefffa && read(regs.rdi + 16) == 0x7ffefff5 &&
            !read(regs.rdi + 24) && !read(0x806200), "wrong native initial state");
    auto thread = engine->create(regs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto first = engine->run(thread, 100, deadline);
    require(first.reason == cpu::Reason::service && first.trap_pc == 0x70000002 &&
            first.state.rip == 0x70000003 && first.state.rsi == 0x70000001 &&
            first.state.rsp == regs.rsp - 48 && read(first.state.rsp) == prefix.resume_pc &&
            !read(0x806200), "wrong first transfer or early constructor");
    // Only this generated probe resumes. Its own code checks argv, callback,
    // TLS self pointer and the constructor's initial state.
    auto after = engine->run(thread, 100, deadline);
    require(after.reason == cpu::Reason::service && after.trap_pc == 0x802038 &&
            after.state.rax == 1 && read(0x806200) == 1, "initializer did not run exactly once");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
