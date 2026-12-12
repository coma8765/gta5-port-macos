#include "backing.hpp"

#include <iostream>

using namespace ps5::loader;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

int main() try {
    Module lib;
    lib.abi = 0x209;
    lib.soname = "libc.prx";
    lib.symbols.push_back({"bzQExy189ZI#D#A", 0x1001, 1, 1, 0x12, 3});
    lib.segments.push_back({1, 0x1000, 2, 2, 1});
    const std::array<uint8_t, 3> text{0, 0, 0xc3};
    verify_init_env(lib, text);
    auto invalid = [&](Module candidate, std::span<const uint8_t> bytes) {
        try {
            verify_init_env(candidate, bytes);
        } catch (const std::runtime_error&) {
            return;
        }
        throw std::runtime_error("invalid init_env accepted");
    };
    invalid(lib, std::span(text).first(2));
    invalid(lib, std::array<uint8_t, 3>{0, 0, 0x90});
    auto bad = lib;
    bad.symbols.push_back(lib.symbols.front());
    invalid(bad, text);
    bad = lib;
    bad.symbols.front().size = 2;
    invalid(bad, text);
    bad = lib;
    bad.segments.front().flags = 7;
    invalid(bad, text);
    bad = lib;
    bad.relocations.push_back({0xffa, 0, 8, 0, false});
    invalid(bad, text);

    lib.symbols = {{"8G2LB+A3rzg#D#A", 0x1000, 75, 1, 0x12, 3}};
    lib.segments = {{0, 0x1000, 75, 75, 1}};
    std::array<uint8_t, 75> wrapper{};
    verify_atexit_definition(lib, wrapper);
    lib.relocations.push_back({0x104a, 0, 8, 0, false});
    try {
        verify_atexit_definition(lib, wrapper);
        throw std::logic_error("relocated atexit wrapper accepted");
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "invalid_atexit_definition") throw;
    }

    // No guest or CPU. Model a consistent plan where every relocation value
    // tracks its selected address, including when two providers are swapped.
    Plan plan;
    auto add = [&](uint64_t target, uint32_t type, uint32_t index, std::string name,
                   std::string module, SymbolKind kind, uint64_t address) {
        Binding b;
        b.module = "eboot.bin";
        b.target = target;
        b.type = type;
        b.symbol_index = index;
        b.symbol = name;
        b.decision = BindingDecision::bound;
        b.value = address;
        b.selected = Provider{{module, 0x209, "257/1", kind, name}, ProviderSource::runtime, address};
        plan.bindings.push_back(b);
    };
    add(0x2a18048, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, 0x61000000);
    add(0x2a64018, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, 0x61000000);
    add(0x2a52618, 6, 7, "f7uOxY9mM1U#C#D", "libkernel.prx", SymbolKind::data, 0x61001000);
    add(0x2a52620, 6, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, 0x70000001);
    add(0x2a52628, 6, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, 0x70000002);
    add(0x2a52690, 7, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, 0x70000001);
    add(0x2a52698, 7, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, 0x70000002);
    PreparedStartup startup;
    for (const auto& b : plan.bindings)
        if (b.type == 7) startup.targets.emplace(b.value, &b);
    verify_eager_backing(plan, startup);

    auto rejects = [&](std::string_view expected) {
        try {
            verify_eager_backing(plan, startup);
        } catch (const std::runtime_error& error) {
            if (error.what() == expected) return;
            throw;
        }
        throw std::runtime_error("bad backing accepted");
    };
    auto& b = plan.bindings;
    std::swap(startup.targets.at(0x70000001), startup.targets.at(0x70000002));
    rejects("invalid_eager_trap");
    std::swap(startup.targets.at(0x70000001), startup.targets.at(0x70000002));
    b[1].target = b[0].target;
    rejects("invalid_eager_backing");
    b[1].target = 0x2a64018;
    for (auto& row : b) {
        if (row.selected->identity.kind != SymbolKind::data) continue;
        row.value = row.selected->address = row.type == 1 ? 0x61001000 : 0x61000000;
    }
    rejects("invalid_eager_backing");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
