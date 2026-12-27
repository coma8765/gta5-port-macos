#pragma once

#include "runtime/generated_startup.hpp"
#include <stdexcept>

namespace ps5::runtime::live_profile {
struct RelocationCounts {
    unsigned relative{}, eager{}, lazy{}, deferred{};
};

// startup_blockers has already matched each binding to its source relocation.
// Check the installed slots independently of the number of services offered.
inline RelocationCounts verify_relocated_slots(const loader::Plan& plan, const PreparedStartup& startup,
                                              auto read_slot) {
    using namespace loader;
    const auto& image = plan.modules.at(0);
    RelocationCounts counts;
    const auto& m = image.module;
    if (m.relocations.size() != plan.bindings.size()) throw std::runtime_error("incomplete_bindings");
    for (size_t i = 0; i < plan.bindings.size(); ++i) {
        const auto& b = plan.bindings[i];
        const auto& r = m.relocations[i];
        if (b.module != image.name || b.type != r.type || b.offset != r.vaddr ||
            r.vaddr > UINT64_MAX - image.bias || b.target != image.bias + r.vaddr ||
            b.addend != r.addend || b.symbol_index != r.symbol || r.plt != (b.type == 7) ||
            (b.type != 8 && (!r.symbol || r.symbol >= m.symbols.size() || b.symbol != m.symbols[r.symbol].name)))
            throw std::runtime_error("invalid_relocation_source");
        const auto value = read_slot(b.target);
        if (!b.deferred && value != b.value) throw std::runtime_error("incorrect_relocation");
        if (b.type == 7) {
            const auto trap = startup.targets.find(value);
            if (trap == startup.targets.end() || trap->second != &b)
                throw std::runtime_error("invalid_plt_trap");
            if (b.deferred) {
                if (b.decision != BindingDecision::deferred || b.selected)
                    throw std::runtime_error("invalid_deferred_call");
                ++counts.deferred;
            } else if (b.decision != BindingDecision::bound || !b.selected ||
                       b.selected->source != ProviderSource::runtime ||
                       b.selected->identity.kind != SymbolKind::function || b.selected->address != value) {
                throw std::runtime_error("invalid_plt_binding");
            }
            ++counts.lazy;
        } else if (b.type == 8) {
            if (b.deferred || b.selected || b.decision != BindingDecision::relative ||
                value != Relative{b.offset, b.addend}.value(image.bias))
                throw std::runtime_error("invalid_relative_binding");
            ++counts.relative;
        } else {
            if ((b.type != 1 && b.type != 6) || !b.selected || b.deferred ||
                b.decision != BindingDecision::bound || value != b.selected->address)
                throw std::runtime_error("invalid_eager_binding");
            ++counts.eager;
        }
    }
    const auto& types = image.module.relocation_counts;
    const auto expected = [&](uint32_t type) { return types.contains(type) ? types.at(type) : 0; };
    if (counts.relative != expected(8) || counts.eager != expected(1) + expected(6) ||
        counts.lazy != expected(7) || counts.lazy != startup.targets.size())
        throw std::runtime_error("unexpected_binding_set");
    return counts;
}
}
