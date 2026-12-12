#pragma once

#include "profile.hpp"
#include "runtime/generated_startup.hpp"
#include <algorithm>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Independent of the offered export list. The pinned main has two references
// to the libc constant, a guard reference and two GOT/PLT pairs.
inline void verify_eager_backing(const loader::Plan& plan, const PreparedStartup& startup) {
    using namespace loader;
    struct Expected {
        uint64_t target;
        uint32_t type, index;
        std::string_view name, module;
        SymbolKind kind;
        uint64_t address;
    };
    constexpr Expected expected[] = {
        {0x2a18048, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, object},
        {0x2a64018, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, object},
        {0x2a52618, 6, 7, "f7uOxY9mM1U#C#D", "libkernel.prx", SymbolKind::data, guard},
        {0x2a52620, 6, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, first + 1},
        {0x2a52690, 7, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, first + 1},
        {0x2a52628, 6, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, first + 2},
        {0x2a52698, 7, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, first + 2},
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
