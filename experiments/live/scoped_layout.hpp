#pragma once

#include "scoped_providers.hpp"
#include "runtime/scoped_reservations.hpp"
#include "services/scoped_agc.hpp"

#include <algorithm>
#include <array>

namespace ps5::runtime::live_profile {
namespace scoped_detail {
inline bool needs_locale(const loader::Plan& plan) {
    return std::ranges::any_of(plan.bindings, [](const auto& binding) {
        // Optional Web API fields can return the NUL byte of the immutable guest locale.
        if (binding.value >= web_model_first && binding.value < web_model_end &&
            std::ranges::count(services::web_query_nids, std::string_view(binding.symbol).substr(0, 11)))
            return true;
        return binding.value >= locale_first_trap && binding.value < locale_first_trap + 2 * locale_nids.size();
    });
}

inline constexpr std::array defaults_traps{user_trap + 68, user_trap + 70};

inline bool needs_defaults(const loader::Plan& plan) {
    return std::ranges::any_of(plan.bindings, [](const auto& b) {
        return b.decision == loader::BindingDecision::bound && !b.deferred &&
               b.selected && b.selected->identity.kind == loader::SymbolKind::function &&
               scoped_value(b, nullptr) && std::ranges::count(defaults_traps, b.value);
    });
}

inline void reserve_defaults(auto reserve) {
    // Defaults::map uses a descriptor, gap and five data/guard pairs.
    constexpr uint64_t extent = 12 * 0x4000;
    auto add = [&](uint64_t base, const char* name) { reserve(base, base + extent, name); };
    add(services::Defaults::public_base, "defaults_public");
    add(services::Defaults::internal_base, "defaults_internal");
    add(services::ScopedAgc::public_base, "agc_public");
    add(services::ScopedAgc::internal_base, "agc_internal");
}

inline std::vector<loader::AddressRange> selected_reservations(const loader::Plan& plan) {
    std::vector<loader::AddressRange> ranges;
    // Discovery already protects the control page at FS. A later dependency
    // can grow the aligned templates below FS into an earlier PRX.
    const auto tls = loader::native_tls_layout(plan.modules, scoped_fs);
    if (tls.pages) ranges.push_back(main_tls_templates(tls.pages));
    if (needs_locale(plan)) ranges.push_back(locale_page);
    if (needs_defaults(plan))
        reserve_defaults([&](uint64_t start, uint64_t end, const char*) { ranges.push_back({start, end}); });
    return ranges;
}
}
}
