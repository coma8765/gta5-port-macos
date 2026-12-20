#include "runtime/bounded.hpp"
#include "runtime/session.hpp"
#include "runtime/generated_startup.hpp"

#include <algorithm>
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

static uint64_t read_word(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, 8> bytes;
    engine.read(address, bytes);
    return std::bit_cast<uint64_t>(bytes);
}

static void compact_writes() {
    constexpr uint64_t bias = 0x800000, data = 0x4000, first = bias + data;
    loader::Plan plan;
    auto& image = plan.modules.emplace_back();
    image.name = "compact";
    image.bias = bias;
    auto& m = image.module;
    m.entry = 0x1000;
    m.segments = {{0, 0x1000, 1, 4096, 5}, {0, data, 0, 0x4000, 6}};
    m.compact_relative = true;
    for (int i = 0; i < 1024; ++i) m.relative.push_back({data + i * 8, i - 1});
    m.relative.push_back({data + 0x3ff8, 0x1234});
    m.relocation_counts[8] = m.relative.size();
    m.relocations.push_back({data + 0x2000, 0, 6, 1, false});
    auto& b = plan.bindings.emplace_back();
    b.module = image.name;
    b.type = 6;
    b.offset = data + 0x2000;
    b.target = bias + b.offset;
    b.decision = loader::BindingDecision::bound;
    b.value = 0x70000000;
    b.selected = loader::Provider{{{}, 0, {}, loader::SymbolKind::function, "probe"},
                                  loader::ProviderSource::runtime, b.value};

    auto apply = [&](const loader::Plan& candidate, std::string_view failure, bool protect = false) {
        auto engine = cpu::unicorn();
        engine->map(first, 0x3000, 6);
        engine->map(first + 0x3000, 4096, protect ? 4 : 6);
        std::array<uint8_t, 0x4000> original, actual;
        original.fill(0xa5);
        engine->write(first, original);
        PreparedStartup prepared;
        try {
            relocate(*engine, candidate, prepared);
        } catch (const std::runtime_error& e) {
            if (e.what() != failure) throw;
            engine->read(first, actual);
            require(actual == original && prepared.targets.empty() && prepared.function_slots.empty(),
                    "partial relocation survived rejection");
            return;
        }
        require(failure.empty(), "invalid compact plan accepted");
        require(read_word(*engine, first) == bias - 1 &&
                read_word(*engine, first + 0x1ff8) == bias + 1022 &&
                read_word(*engine, first + 0x2000) == b.value &&
                prepared.function_slots.at(b.target) == b.value && prepared.targets.at(b.value) == &b &&
                read_word(*engine, first + 0x2008) == 0xa5a5a5a5a5a5a5a5ull &&
                read_word(*engine, first + 0x3ff8) == bias + 0x1234, "wrong compact writes");
    };
    apply(plan, {});
    apply(plan, "startup_write_denied", true);
    auto reject = [&](std::string_view reason, auto mutate) {
        auto bad = plan;
        mutate(bad.modules.front());
        apply(bad, reason);
    };
    reject("invalid_compact_relative", [](auto& i) { --i.module.relocation_counts[8]; });
    reject("invalid_compact_relative", [](auto& i) { i.module.relocations.push_back({0, 0, 8, 0, true}); });
    reject("address_limit", [](auto& i) { i.bias = UINT64_MAX - 4096; });
    reject("invalid_relocation_target", [](auto& i) { ++i.module.relative.back().vaddr; });
    reject("invalid_relocation_target", [](auto& i) { i.module.relative.front().vaddr = 0x1000; });
    reject("overlapping_relocations", [](auto& i) { std::swap(i.module.relative[1], i.module.relative[2]); });
    reject("overlapping_relocations", [](auto& i) { --i.module.relative[1].vaddr; });
    reject("overlapping_relocations", [](auto& i) { i.module.relative.back().vaddr = 0x6007; });
    reject("invalid_initializer", [](auto& i) {
        i.module.init_array = 0x7ff7;
        i.module.init_array_size = 8;
    });
}

int main(int argc, char** argv) try {
    require(argc == 2, "expected fixture directory");
    const std::filesystem::path root(argv[1]);
    const std::array<std::string, 2> args{"main", "probe"};
    GeneratedImages files{{"main", load(root / "main")}, {"first.so", load(root / "first.so")}};
    const auto plan = loader::plan("main", [&](std::string_view name)
        -> std::optional<std::vector<uint8_t>> {
        if (auto it = files.find(name); it != files.end()) return it->second;
        return std::nullopt;
    });
    require(plan.blockers.empty() && plan.initialization.size() == 2, "missing startup graph");
    compact_writes();
    {
        // Exercise compact DT_INIT_ARRAY slots alongside the normal GOT binding
        // in the same assembled ELF used by the ordinary startup path below.
        auto compact = plan;
        auto& m = compact.modules.front().module;
        m.compact_relative = true;
        std::ranges::sort(m.relative, {}, &loader::Relative::vaddr);
        std::erase_if(m.relocations, [](const auto& r) { return r.type == 8; });
        std::erase_if(compact.bindings, [](const auto& b) { return b.module == "main" && b.type == 8; });
        auto fresh = cpu::unicorn();
        const auto prepared = prepare_generated(*fresh, compact, files, args);
        require(prepared.constructors.size() == 3 && prepared.constructors[1].address == 0x80200a &&
                prepared.constructors[2].address == 0x80201f && read_word(*fresh, 0x804228) == 0x5000128f,
                "compact initializer order or symbol binding");
    }
    auto reject_plan = [&](std::string_view reason, auto mutate) {
        auto invalid = plan;
        mutate(invalid);
        auto fresh = cpu::unicorn();
        try {
            prepare_generated(*fresh, invalid, files, args);
        } catch (const std::runtime_error& error) {
            if (error.what() != reason) throw;
            require(!fresh->began_execution() && fresh->create({}) == 0,
                    "invalid ownership reached execution");
            return;
        }
        throw std::runtime_error("invalid initializer plan accepted");
    };
    reject_plan("duplicate_initializer_module", [](auto& p) {
        p.initialization[1] = p.initialization[0];
    });
    reject_plan("invalid_initialization_order", [](auto& p) {
        std::swap(p.initialization[0], p.initialization[1]);
    });
    reject_plan("ambiguous_initializer_module", [](auto& p) {
        p.modules[1].name = p.modules[0].name;
        for (auto& binding : p.bindings)
            if (binding.module == "first.so") binding.module = "main";
    });
    reject_plan("duplicate_initializer", [](auto& p) {
        // Direct DT_INIT aliases the first relocated array element (second).
        p.modules.front().module.init = 0x200a;
    });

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
    auto bounded = [&](loader::LinkOptions options = {}, Limits limits = {}) {
        std::set<std::string> seen;
        return run_generated("main", [&](std::string_view name)
                             -> std::optional<std::vector<uint8_t>> {
            require(seen.emplace(name).second, "repeated module read");
            if (auto it = files.find(name); it != files.end()) return it->second;
            return std::nullopt;
        }, options, limits);
    };
    files["main"] = load(root / "bounded");
    loader::LinkOptions service;
    service.providers.push_back({{{}, 0, {}, loader::SymbolKind::function, "work"},
                                 loader::ProviderSource::runtime, 0x70000000});
    for (bool resolved : {false, true}) {
        auto stop = resolved ? bounded(service) : bounded();
        const auto pc = resolved ? 0x70000000 : 0x71000000;
        require(stop.executed && stop.stage == "boundary" && !stop.in_initializer &&
                stop.reason == (resolved ? "service_boundary" : "unresolved_call") &&
                stop.module == "main" && stop.target == "work" && stop.exit.trap_pc == pc &&
                stop.exit.state.rip == pc + 1 && stop.return_pc == 0x802105 &&
                stop.caller_word == 123 && stop.exit.state.rax == 42 &&
                stop.exit.state.fs == 0x60000000, "incorrect post-initializer boundary");
        auto exhausted = bounded(resolved ? service : loader::LinkOptions{},
                                 {.max_dispatches = stop.dispatches - 1});
        require(exhausted.executed && exhausted.reason == "dispatch_limit" &&
                exhausted.dispatches + 1 == stop.dispatches, "initializer budget reset");
    }
    // first.so takes six instructions in two dispatches. There must be
    // no transition to the next constructor or entry once that budget ends.
    auto limited = bounded({}, {.max_dispatches = 2});
    require(limited.in_initializer && limited.stage == "initializer" &&
            limited.module == "first.so" && limited.reason == "dispatch_limit" && limited.dispatches == 2 &&
            limited.exit.state.rip == 0x70000000, "lost constructor stop state");
    files["first.so"] = load(root / "early.so");
    auto early = bounded();
    require(early.executed && early.in_initializer && early.reason == "unresolved_call" &&
            early.module == "first.so" && early.target == "early" &&
            early.exit.trap_pc == 0x71000001 && early.exit.state.rip == 0x71000002,
            "lost dependency initializer trap");
    files["main"] = load(root / "main");
    files["first.so"] = load(root / "trap.so");
    auto fault = bounded();
    require(fault.executed && fault.in_initializer && fault.stage == "initializer" &&
            fault.reason == "unknown_service" && fault.module == "first.so" &&
            fault.exit.reason == cpu::Reason::fault && fault.target.empty(),
            "initializer fault attributed to main");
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
    // The last main array slot calls b.so. Its owner must not leak into
    // a subsequent unregistered trap at the main entry.
    files["main"] = load(root / "two");
    auto entry_fault = bounded();
    require(entry_fault.executed && !entry_fault.in_initializer &&
            entry_fault.stage == "execution" && entry_fault.module == "main" &&
            entry_fault.exit.trap_pc == 0x802006 && entry_fault.exit.state.rax == 42 &&
            entry_fault.reason == "unknown_service", "entry attributed to initializer owner");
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
