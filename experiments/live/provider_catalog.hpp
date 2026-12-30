#pragma once
#include "scoped_layout.hpp"

namespace ps5::runtime::live_profile {
// Describe the backing the caller can actually install. Neither the title
// nor a snapshot of its imports participates in provider selection.
struct ProviderCapabilities {
    Through through{Through::first_call};
    bool dynamic_agc{}, progression{}, headless_audio{};
    bool session_services{};
    const services::NativeObjects* objects{};
};

inline constexpr ProviderCapabilities realtime_providers{
    .through = Through::launch, .dynamic_agc = true, .progression = true, .headless_audio = true};

inline ProviderCapabilities session_providers(const services::NativeObjects* objects) {
    auto capabilities = realtime_providers;
    capabilities.session_services = true;
    capabilities.objects = objects;
    return capabilities;
}

// Primary traps are shared. Session-owned state and callback storage take
// precedence over progression adapters. Install fallbacks only in vacant slots.
inline loader::LinkOptions provider_catalog(ProviderCapabilities caps = {}) {
    loader::LinkOptions options;
    options.scoped_native = caps.session_services;
    offer_primary(options, caps.through, caps.dynamic_agc, caps.progression, caps.headless_audio);
    if (caps.session_services) {
        options.native_reservations = native_reservations();
        options.selected_reservations = scoped_detail::selected_reservations;
        offer_session_services(options, caps.objects);
    }
    if (caps.progression && caps.dynamic_agc && caps.through == Through::launch)
        offer_progression(options, caps.session_services);
    if (caps.session_services) offer_extensions(options);
    return options;
}

inline loader::LinkOptions session_catalog(const services::NativeObjects* objects) {
    return provider_catalog(session_providers(objects));
}
}
