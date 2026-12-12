#include "runtime/session.hpp"
#include "runtime/generated_startup.hpp"

#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;
using Clock = std::chrono::steady_clock;

static void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

static std::vector<uint8_t> load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "missing generated module");
    return {std::istreambuf_iterator<char>(file), {}};
}

int main(int argc, char** argv) try {
    require(argc == 2, "expected fixture directory");
    const std::filesystem::path root(argv[1]);
    const std::array<std::string, 2> args{"main", "probe"};
    GeneratedImages files{{"main", load(root / "main")}, {"first.so", load(root / "first.so")}};
    auto engine = cpu::unicorn();
    const auto deadline = Clock::now() + std::chrono::seconds(1);
    auto thread = start_generated(*engine, files, args, deadline);
    Session session(*engine, std::array{thread}, 2, 32, deadline);

    // Fixed by the assembly, -Ttext and the synthetic ABI. Do not derive
    // expectations from loader or runtime output.
    constexpr uint64_t entry = 0x802000, sp = 0x7ffeffb0;
    constexpr Trap traps[] = {{entry, entry + 1}, {entry + 7, entry + 8}};
    auto first = session.dispatch(traps).exit;
    const auto& r = first.state;
    require(first.reason == cpu::Reason::service && first.trap_pc == entry && r.rip == entry + 1 &&
            r.rsp == sp && r.rdi == sp && r.fs == 0x60000000 && !r.rax && !r.r11,
            "wrong first transfer or initial registers");

    std::array<uint8_t, 56> stack{};
    engine->read(sp, stack);
    constexpr std::array<uint64_t, 7> expected{2, 0x7ffefffb, 0x7ffefff5, 0, 0, 0, 0};
    require(std::bit_cast<decltype(expected)>(stack) == expected, "wrong argument vector");
    std::array<uint8_t, 11> strings{};
    engine->read(0x7ffefff5, strings);
    require(strings == std::array<uint8_t, 11>{'p','r','o','b','e',0,'m','a','i','n',0},
            "wrong argument strings");
    std::array<uint8_t, 8> block{};
    engine->read(r.fs, block);
    require(block == std::array<uint8_t, 8>{3,0,0,0,42,0,0,0}, "wrong initializer effects");
    // Relocation locations from llvm-readelf -r and targets from llvm-objdump
    // on the pinned fixtures, independently of the planner.
    auto pointer = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        engine->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    require(pointer(0x804118) == 0x80200a && pointer(0x804120) == 0x80201f &&
            pointer(0x804228) == 0x5000128f, "wrong startup relocation bytes");
    require(engine->memory().write(entry, block) == cpu::CopyResult::protected_access,
            "entry page writable");
    auto result = session.dispatch(traps).exit;
    require(result.reason == cpu::Reason::service && result.trap_pc == entry + 7 &&
            result.state.rax == 42 && result.state.rsp == sp, "relocated call failed");

    auto rejects = [&](std::string_view expected, bool expired = false) {
        auto fresh = cpu::unicorn();
        try {
            start_generated(*fresh, files, args, Clock::now() + std::chrono::seconds(expired ? 0 : 1));
        } catch (const std::runtime_error& error) {
            if (error.what() != expected) throw;
            // Unicorn allocates consecutive IDs starting at zero. No earlier
            // initializer may get a context before every slot is validated.
            if (expected == "invalid_initializer")
                require(!fresh->began_execution() && fresh->create({}) == 0,
                        "initializer context created before validation");
            return;
        }
        throw std::runtime_error("invalid initializer reached entry");
    };
    files["first.so"] = load(root / "trap.so");
    rejects("initializer_failed:unknown_service");
    files["main"] = load(root / "invalid");
    rejects("invalid_initializer");
    for (auto name : {"object", "interior", "direct-object", "relative-object"}) {
        files["main"] = load(root / name);
        rejects("invalid_initializer");
    }
    files["main"] = load(root / "spin");
    rejects("initializer_failed:dispatch_limit");
    rejects("initializer_failed:deadline", true);

    for (auto name : {"a.so", "b.so", "c.so"}) files[name] = load(root / name);
    auto launch = [&](const char* name, uint64_t trap) {
        files["main"] = load(root / name);
        engine = cpu::unicorn();
        auto limit = Clock::now() + std::chrono::seconds(1);
        auto id = start_generated(*engine, files, args, limit);
        Session run(*engine, std::array{id}, 16, 8, limit);
        auto exit = run.dispatch(std::array{Trap{trap, trap + 1}}).exit;
        require(exit.reason == cpu::Reason::service && exit.trap_pc == trap, "wrong entry trap");
        return exit.state;
    };
    for (auto name : {"relative-function", "direct-function", "direct-alias"})
        require(launch(name, 0x802006).rax == 42, "local initializer did not run exactly once");
    auto two = launch("two", 0x802006);
    require(two.rax == 42 && two.fs == 0x60003000 && pointer(two.fs) == 0x8051f0,
            "wrong TLS placement, relocation or initializer order");
    auto three = launch("three", 0x7ffef000);
    require(!three.fs && three.rsp == 0x7fff3fb0 && pointer(three.rsp) == 2,
            "stack collided with the main image");
    require(engine->memory().read(0x70003000, block) == cpu::CopyResult::unmapped,
            "unexpected return page without initializers");
    rejects("startup_deadline", true);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
