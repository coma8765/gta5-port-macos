#pragma once

#include <optional>
#include <utility>
#include "scoped_graphics_sync.hpp"
#include "scoped_indirect.hpp"

namespace ps5::runtime::live_profile {

// Packet boundaries and order only. Never treat these as retired work.
// Child commands remain conditional until execution reaches the predicate.
struct ScopedGraphicsUnit {
    enum Kind { sync, registers, dispatch, conditional, render_wait, flip } kind;
    size_t offset, length;
    std::vector<SyncStep> effects{};
};

inline std::vector<ScopedGraphicsUnit> plan_scoped_graphics(std::span<const uint32_t> words,
                                                           uint64_t base) {
    using Unit = ScopedGraphicsUnit;
    const auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_graphics_stream");
    };
    require(base && base % 4 == 0 && !words.empty() && words.size() <= (UINT64_MAX - base) / 4);
    std::vector<Unit> plan;
    std::optional<std::pair<uint32_t, uint32_t>> waiting;
    for (size_t at = 0; at < words.size();) {
        const auto p = words.subspan(at);
        if (const auto n = scoped_graphics_sync_words(p)) {
            require(n <= p.size());
            auto steps = decode_scoped_graphics_sync(p.first(n), base + at * 4);
            for (auto& step : steps) {
                require(!step.interrupt || n == p.size());
                step.offset += at;
            }
            plan.push_back({Unit::sync, at, n, std::move(steps)});
            at += n;
            continue;
        }
        const size_t n = ((p[0] >> 16) & 0x3fff) + 2;
        require((p[0] >> 30) == 3 && n <= p.size());
        if (p[0] == 0xc0022000) {
            require(p.size() >= 12);
            (void)scoped_predicated_jump(p.first(12));
            plan.push_back({Unit::conditional, at, 12});
            at += 12;
            continue;
        }
        if (p[0] == 0xc0031500) {
            require(p[1] && p[2] && p[3] && p[4] == 0x41);
            plan.push_back({Unit::dispatch, at, n});
        } else if (p[0] == 0xc0021018) {
            require(!waiting && p[1] && !p[3]);
            waiting.emplace(p[1], p[2]);
            plan.push_back({Unit::render_wait, at, n});
        } else if (p[0] == 0xc004105c) {
            require(waiting && waiting->first == p[1] && waiting->second == p[2] && p[3] == 1);
            waiting.reset();
            plan.push_back({Unit::flip, at, n});
        } else {
            require(p[0] == 0xc0036300 || p[0] == 0xc0036400 || p[0] == 0xc0039f00 ||
                    ((p[0] & 0xffff) == 0x7600 && n >= 3));
            plan.push_back({Unit::registers, at, n});
        }
        at += n;
    }
    require(!waiting);
    return plan;
}
}
