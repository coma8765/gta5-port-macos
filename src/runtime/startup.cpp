#include "runtime/startup.hpp"

#include <algorithm>

namespace ps5::runtime {
std::vector<std::string> startup_blockers(const loader::Plan& plan) {
    auto blockers = plan.blockers;
    if (plan.modules.empty()) {
        if (blockers.empty()) blockers.emplace_back("missing_entry");
        return blockers;
    }
    const auto& main = plan.modules.front().module;
    if (std::ranges::none_of(main.segments, [&](const auto& s) {
            return (s.flags & 1) && main.entry >= s.vaddr && main.entry - s.vaddr < s.filesz;
        }))
        blockers.emplace_back("invalid_entry");

    // Linker bindings follow module and relocation order. Check completeness
    // before using that correspondence to distinguish PLT calls from eager writes.
    size_t index = 0;
    for (const auto& image : plan.modules) {
        const auto& module = image.module;
        if (std::ranges::any_of(module.segments, [](auto& s) { return (s.flags & 3) == 3; }))
            blockers.push_back(image.name + ":writable_executable");
        for (const auto& r : module.relocations) {
            if (index == plan.bindings.size()) {
                blockers.emplace_back("incomplete_bindings");
                return blockers;
            }
            const auto& b = plan.bindings[index++];
            if (b.module != image.name || b.offset != r.vaddr || b.type != r.type) {
                blockers.emplace_back("binding_mismatch");
                return blockers;
            }
            if (b.deferred) {
                if (!r.plt || r.type != 7 || module.bind_now ||
                    b.decision != loader::BindingDecision::deferred || b.symbol.empty())
                    blockers.emplace_back("invalid_deferred_call");
            } else if (plan.blockers.empty() &&
                       (!b.reason.empty() || b.decision == loader::BindingDecision::rejected ||
                        b.decision == loader::BindingDecision::deferred)) {
                blockers.emplace_back("unresolved_startup_write");
            }
        }
    }
    if (index != plan.bindings.size()) blockers.emplace_back("binding_mismatch");
    return blockers;
}

std::vector<std::string> private_blockers(const loader::Plan& plan) {
    auto blockers = startup_blockers(plan);
    // Neither an empty dependency list nor a synthetic ABI test qualifies a
    // private entry. These require independent evidence from 5A and 5B.
    if (std::ranges::any_of(plan.bindings, [](auto& b) { return b.deferred; }))
        blockers.emplace_back("deferred_traps_unverified");
    blockers.emplace_back("startup_abi_unverified");
    blockers.emplace_back("tls_unverified");
    blockers.emplace_back("initializers_unverified");
    blockers.emplace_back("backend_unqualified");
    return blockers;
}
}
