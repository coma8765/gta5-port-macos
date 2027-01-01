#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto raise_exception_nid = "il03nluKfMk";
inline constexpr auto install_exception_nid = "WkwEd3N7w0Y";

// AnyPS5 7251c7a8 libkernel/System/src/Exception.cpp:65,1531-1539.
// Registration is per guest process. No host signal handler is installed.
class ScopedExceptions {
    static constexpr std::array<uint32_t, 6> signals{1, 4, 8, 10, 11, 30};
    std::array<uint64_t, signals.size()> handlers{};

public:
    uint32_t install(uint32_t signal, uint64_t handler, auto&& executable) {
        const auto it = std::ranges::find(signals, signal);
        if (it == signals.end() || !handler || !executable(handler)) return 0x80020016;
        auto& slot = handlers[it - signals.begin()];
        if (slot) return 0x80020023;
        slot = handler;
        return 0;
    }

    // AnyPS5 7251c7a8 Exception.cpp:1557. Only signal 30 is user-raised.
    uint32_t raise(uint32_t signal, bool live, auto&& deliver) const {
        if (signal != 30) return 0x80020016;
        if (!live) return 0x80020003;
        static_assert(signals.back() == 30);
        if (!handlers.back()) throw std::runtime_error("missing_guest_signal_handler");
        deliver(handlers.back());
        return 0;
    }

    void checkpoint(auto& ar, auto&& executable) {
        auto saved = handlers;
        ar(saved);
        for (const auto handler : saved)
            if (handler && !executable(handler)) throw std::runtime_error("checkpoint_exception_handler");
        handlers = saved;
    }
};
}
