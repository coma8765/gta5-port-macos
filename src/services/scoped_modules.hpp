#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace ps5::services {
// AnyPS5 7251c7a8 libSceSysmodule/{ModuleTable.hpp,Export.cpp}.
// Session-local reference counts only. Loading does not execute module code
// or grant access to any additional service imports.
class ScopedModules {
    static constexpr std::array<uint64_t, 31> ids{
        0x06, 0x0b, 0x1b, 0x81,   // Fiber, Ngs2, VoiceQos, GameLiveStreaming
        0x88, 0x96, 0xa0, 0xa5,   // Audiodec, ImeDialog, SaveDataDialog, AvPlayer
        0xa8, 0xa9, 0xab, 0xac,   // NpCommerce, Mouse, WebBrowserDialog, ErrorDialog
        0xcf, 0x10b, 0x10d,       // Videodec2, Acm, PlayerInvitationDialog
        0x110, 0x112,             // NpTrophy2, NpSessionSignaling
        // Public IDs with offline bindings in scoped_batches.hpp. Keep
        // dedicated providers (including Share, 0x10f) out of this table.
        0xe4, 0xd3, 0x1a, 0x84,   // SigninDialog, SharePlay, Voice, Font
        0x95, 0xa6, 0xba, 0xc7,   // Ime, ContentExport, Random, ContentSearch
        0xee, 0x113, 0x125, 0x137, // ContentDelete, NpEntitlementAccess, TextToSpeech2, Psml
        0x21, 0x130                // Rudp, VrSetupDialog
    };
    std::array<int32_t, ids.size()> counts{};

    static constexpr std::size_t index(uint64_t id) {
        for (std::size_t i = 0; i < ids.size(); ++i)
            if (id == ids[i]) return i;
        return ids.size();
    }

    static std::size_t checked_index(uint64_t id) {
        const auto i = index(id);
        if (i == ids.size()) throw std::runtime_error("unsupported_sysmodule_id");
        return i;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(counts); }

    static constexpr bool supports(uint64_t id) { return index(id) != ids.size(); }

    uint32_t load(uint64_t id) {
        auto& count = counts[checked_index(id)];
        if (count == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++count;
        return 0;
    }

    uint32_t unload(uint64_t id) {
        auto& count = counts[checked_index(id)];
        if (!count) return 0x805a1001u;
        --count;
        return 0;
    }

    bool loaded(uint64_t id) const { return counts[checked_index(id)] != 0; }
};
} // namespace ps5::services
