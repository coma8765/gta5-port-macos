#pragma once

#include "profile.hpp"
#include "runtime/generated_startup.hpp"
#include <algorithm>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Establish the complete behavior of this definition from immutable text.
// No guest library code is mapped or copied into the runtime stub.
inline void verify_init_env(const loader::Module& lib, std::span<const uint8_t> bytes) {
    using namespace loader;
    constexpr auto name = "bzQExy189ZI#D#A";
    auto fn = std::ranges::find(lib.symbols, name, &Symbol::name);
    if (lib.abi != 0x209 || lib.soname != "libc.prx" ||
        std::ranges::count(lib.symbols, name, &Symbol::name) != 1 ||
        !fn->section || fn->section >= 0xff00 || fn->info != 0x12 ||
        fn->visibility != 3 || fn->size != 1)
        throw std::runtime_error("invalid_init_env_definition");
    const auto pc = fn->value;
    auto segment = std::ranges::find_if(lib.segments, [&](const Segment& s) {
        return (s.flags & 3) == 1 && pc >= s.vaddr && pc - s.vaddr < s.filesz;
    });
    if (segment == lib.segments.end() || segment->offset > bytes.size() ||
        segment->filesz > bytes.size() - segment->offset ||
        bytes[segment->offset + (pc - segment->vaddr)] != 0xc3 ||
        std::ranges::any_of(lib.relocations, [&](const Relocation& r) {
            return r.vaddr <= pc && pc - r.vaddr < 8;
        }))
        throw std::runtime_error("invalid_init_env_body");
}

// The enclosing image digest pins both the wrapper and its registration
// helper. Check that the inspected definition still names the traced extent.
inline void verify_atexit_definition(const loader::Module& lib, std::span<const uint8_t> bytes) {
    using namespace loader;
    constexpr auto name = "8G2LB+A3rzg#D#A";
    auto fn = std::ranges::find(lib.symbols, name, &Symbol::name);
    if (lib.abi != 0x209 || lib.soname != "libc.prx" ||
        std::ranges::count(lib.symbols, name, &Symbol::name) != 1 ||
        !fn->section || fn->section >= 0xff00 || fn->info != 0x12 ||
        fn->visibility != 3 || fn->size != 75 ||
        std::ranges::any_of(lib.relocations, [&](const Relocation& r) {
            return r.vaddr < fn->value ? fn->value - r.vaddr < 8 : r.vaddr - fn->value < fn->size;
        }) ||
        !std::ranges::any_of(lib.segments, [&](const Segment& s) {
            return (s.flags & 3) == 1 && s.offset <= bytes.size() &&
                   s.filesz <= bytes.size() - s.offset && s.filesz >= fn->size &&
                   fn->value >= s.vaddr && fn->value - s.vaddr <= s.filesz - fn->size;
        })) throw std::runtime_error("invalid_atexit_definition");
}

// Independent of the offered export list. The pinned main has two references
// to the libc constant, a guard reference and two GOT/PLT pairs.
inline void verify_eager_backing(const loader::Plan& plan, const PreparedStartup& startup,
                                 bool callable_malloc = false, bool callable_free = false) {
    using namespace loader;
    struct Expected {
        uint64_t target;
        uint32_t type, index;
        std::string_view name, module;
        SymbolKind kind;
        uint64_t address;
    };
    const auto free_address = callable_free ? free_trap : traps + 2;
    const auto malloc_address = callable_malloc ? allocation_trap : traps + 1;
    const Expected expected[] = {
        {0x2a18048, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, object},
        {0x2a64018, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, object},
        {0x2a52618, 6, 7, "f7uOxY9mM1U#C#D", "libkernel.prx", SymbolKind::data, guard},
        {0x2a52620, 6, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, malloc_address},
        {0x2a52690, 7, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, malloc_address},
        {0x2a52628, 6, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, free_address},
        {0x2a52698, 7, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, free_address},
    };
    std::set<uint64_t> seen;
    for (const auto& b : plan.bindings) {
        auto e = std::ranges::find(expected, b.target, &Expected::target);
        if (e == std::end(expected)) {
            if (b.type == 1 || b.type == 6) throw std::runtime_error("unexpected_eager_target");
            continue;
        }
        if (!seen.insert(b.target).second || b.module != "eboot.bin" || b.type != e->type ||
            b.symbol_index != e->index || b.symbol != e->name || b.addend || b.deferred ||
            b.decision != BindingDecision::bound || !b.selected || b.value != e->address ||
            b.selected->source != ProviderSource::runtime || b.selected->address != e->address)
            throw std::runtime_error("invalid_eager_backing");
        const auto& id = b.selected->identity;
        if (id.module != e->module || id.identifier != e->name || id.kind != e->kind ||
            id.abi != 0x209 || id.version != "257/1")
            throw std::runtime_error("invalid_eager_provider");
        if (e->type == 7 && (!startup.targets.contains(e->address) ||
                             startup.targets.at(e->address) != &b))
            throw std::runtime_error("invalid_eager_trap");
    }
    if (seen.size() != std::size(expected)) throw std::runtime_error("missing_eager_backing");
}
}
