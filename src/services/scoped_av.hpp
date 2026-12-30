#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceAvPlayer. AnyPS5 7251c7a8 libSceAvPlayer/
// Export.cpp:98-336, include/AvPlayer.hpp and src/Player.cpp (no source).
inline constexpr std::array<std::string_view, 26> scoped_av_nids{
    "aS66RI0gGgo", "o9eWRkSL+M4", "HD1YKVU26-M", "NkJwDzKmIlw",
    "KMcEa+rHsIo", "x8uvuFOPZhU", "wwM99gjFf1Y", "UbQoYawOsfY",
    "Wnp1OVcrZgk", "JdksQu8pNdQ", "d8FcbzfAdQw", "hdTyRzCXQeQ",
    "BOVKAzRmuTQ", "ODJK2sn9w4A", "XC9wM+xULz8", "9y5v+fGN4Wk",
    "w5moABNwnRY", "k-q+xOxdc3E", "OVths0xGfho", "av8Z++94rs0",
    "ET4Gr-Uu07s", "ZC17w3vB5Lo",
    "buMCiJftcfw", "ctTAcF5DiKQ", "N6Oy-EjduiY", "eBTreZ84JFY"
};

// Fixed session budget. Tokens are opaque and never reused, even after
// module unload. No host handles, worker, media, network or guest callbacks.
class ScopedAv {
    struct Player {
        uint64_t token{};
        uint32_t demux_bytes{}, sync{};
        bool loop{};
        template<class A> void checkpoint(A& ar) { ar(token, demux_bytes, sync, loop); }
    };
    std::array<Player, 16> slots{};
    uint64_t next = 0x415600000001ull;
    // Export.cpp:73-88. Registration belongs to the module, not one player.
    // No source is opened here, so no log delivery enters guest code.
    std::array<uint64_t, 2> log_callback{};
    static constexpr uint32_t invalid = 0x806a0001, failed = 0x806a0002, full = 0x806a0003;

    static bool read(cpu::GuestMemory& m, uint64_t p, std::span<uint8_t> bytes) {
        return p && bytes.size() - 1 <= UINT64_MAX - p && m.read(p, bytes) == cpu::CopyResult::ok;
    }
    template<class T> static T get(const auto& data, size_t offset) {
        T result;
        std::memcpy(&result, data.data()+offset, sizeof(T));
        return result;
    }
    static bool string(cpu::GuestMemory& m, uint64_t p, uint32_t limit, bool require_end) {
        for (uint32_t i = 0; i < limit; ++i) {
            std::array<uint8_t, 1> unit{};
            if (p > UINT64_MAX-i || !read(m, p+i, unit)) return false;
            if (!unit[0]) return true;
        }
        return !require_end;
    }
    uint64_t create(cpu::GuestMemory& m, const cpu::Registers& r, bool extended) {
        // SceTypes.hpp:845-879. Extended ABI also accepts the PS5 0x230 layout.
        const uint64_t error = extended ? invalid : 0;
        std::array<uint8_t, 0x230> data{};
        if (!read(m, r.rdi, std::span(data).first(extended ? 176 : 120))) return error;
        if (extended && get<uint64_t>(data, 0) >= data.size() && !read(m, r.rdi, data)) return error;
        const auto language = get<uint64_t>(data, extended ? 104 : 112);
        if (language && !string(m, language, 3, false)) return error;
        if (extended && (!r.rsi || r.rsi > UINT64_MAX - 7)) return invalid;
        auto slot = std::ranges::find(slots, 0, &Player::token);
        if (slot == slots.end() || !next || next == UINT64_MAX) return extended ? full : 0;
        if (extended && m.write(r.rsi, std::bit_cast<std::array<uint8_t,8>>(next)) != cpu::CopyResult::ok)
            return invalid;
        slot->token = next++;
        return extended ? 0 : slot->token;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(slots, next, log_callback); }
    void reset() { slots = {}; log_callback = {}; }
    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [init, init_ex, post, close, add, add_ex, time, active, audio, video, info, count,
                     disable, enable, jump, pause, resume, sync, loop, trick, start, stop,
                     change, info_ex, bandwidth, set_log] = scoped_av_nids;
        if (nid == init || nid == init_ex) return create(m, r, nid == init_ex);
        if (nid == set_log) {
            log_callback = {r.rdi, r.rdi ? r.rsi : 0};
            return 0;
        }
        if (std::ranges::find(scoped_av_nids, nid) == scoped_av_nids.end())
            throw std::runtime_error("unsupported_av_call");
        if (nid == audio || nid == video || nid == active) return 0;
        auto player = std::ranges::find(slots, r.rdi, &Player::token);
        if (!r.rdi || player == slots.end())
            return nid == time ? uint64_t(int64_t(int32_t(invalid))) : invalid;
        if (nid == time) return 0;
        if (nid == close) {
            *player = {};
            return 0;
        }
        if (nid == post) {
            std::array<uint8_t, 132> data{};
            if (!read(m, r.rsi, data)) return invalid;
            player->demux_bytes = get<uint32_t>(data, 0);
            return 0;
        }
        if (nid == loop) {
            player->loop = uint8_t(r.rsi) != 0;
            return 0;
        }
        if (nid == sync) {
            if (uint32_t(r.rsi) > 1) return invalid;
            player->sync = uint32_t(r.rsi);
            return 0;
        }
        // Validate guest request spans before reporting a source-open failure.
        if (nid == add) return string(m, r.rsi, 65537, true) ? failed : invalid;
        if (nid == add_ex) {
            std::array<uint8_t, 128> details{};
            if (uint32_t(r.rsi) || !read(m, r.rdx, details)) return invalid;
            const auto p = get<uint64_t>(details, 0);
            const auto n = get<uint32_t>(details, 8);
            if (!p || n > 65536 || n > UINT64_MAX - p + 1) return invalid;
            std::array<uint8_t, 256> chunk{};
            for (uint32_t i = 0; i < n; i += chunk.size())
                if (!read(m, p+i, std::span(chunk).first(std::min<size_t>(chunk.size(), n-i))))
                    return invalid;
            return failed;
        }
        if (nid == info || nid == info_ex) {
            // Validate the entire input layout before the missing source
            // fails the query. On failure the caller's bytes are untouched.
            std::array<uint8_t, 104> data{};
            return read(m, r.rdx, std::span(data).first(nid == info_ex ? 104 : 32)) ? failed : invalid;
        }
        // Player.cpp:392 accepts this hint only before a source is opened.
        if (nid == bandwidth) return 0;
        if (nid == count || nid == change || nid == disable || nid == enable || nid == jump || nid == pause ||
            nid == resume || nid == trick || nid == start || nid == stop) return failed;
        throw std::runtime_error("unsupported_av_call");
    }
};
}
