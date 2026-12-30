#pragma once

#include "scoped_graphics_user.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace ps5::runtime::live_profile::scoped_detail {
inline bool empty_sh_restore(std::span<const uint32_t> p) {
    return p.size() >= 5 && p[0] == 0xc0036300 && !p[1] && !p[2] &&
           p[3] == 0x80000000 && !p[4];
}

inline size_t indexed_compute_bank(std::span<const uint32_t> p) {
    if (p.size() < 2 || (p[0] != 0xc00e7600 && p[0] != 0xc0107600) || p[1] != 0x240)
        return 0;
    const size_t n = 2 + ((p[0] >> 16) & 0x3fff);
    return n <= p.size() ? n : 0;
}

struct IndexedBarrier {
    // Word offsets from the first event. A valid barrier need not launch work.
    size_t restore{}, scratch{}, end{}, grid{};
    bool matches(size_t bank_words) const {
        return grid && (grid == end || grid - end == bank_words);
    }
};

// Structural recognition only. The sync decoder still validates every field
// against the physical scratch owner. Never search register data for opcodes.
inline IndexedBarrier indexed_barrier(std::span<const uint32_t> words, size_t* fault = nullptr) {
    size_t at = 0;
    auto fail = [&] {
        if (fault) *fault = at;
        return IndexedBarrier{};
    };
    for (auto event : {0x407u, 0x410u, 0x2eu, 0x2cu}) {
        if (words.size() - at < 2 || words[at] != 0xc0004600 || words[at+1] != event)
            return fail();
        at += 2;
    }
    IndexedBarrier b{at};
    // One null SH list may lead the restore. It contributes no register
    // state. All subsequent writes must fit within a single user bank.
    if (empty_sh_restore(words.subspan(at))) at += 5;
    while (at < words.size() && words[at] != 0xc0081000) {
        const size_t n = 2 + ((words[at] >> 16) & 0x3fff);
        if (n > words.size() - at || !scoped_queue_user_write(words.subspan(at,n))) return fail();
        at += n;
    }
    b.scratch = at;
    for (auto header : {0xc0081000u, 0xc0055000u, 0xc0064900u, 0xc0027904u,
                        0xc0053c00u, 0xc0017904u, 0xc0065800u}) {
        const size_t n = 2 + ((header >> 16) & 0x3fff);
        if (n > words.size() - at || words[at] != header) return fail();
        at += n;
    }
    b.end = at;
    at += indexed_compute_bank(words.subspan(at));
    if (words.size() - at >= 5 && words[at] == 0xc0031500) b.grid = at;
    return b;
}

// Visit packet boundaries in issue order. An apparent event sequence inside
// a register payload must never establish permission for an empty table.
class IndexedRestores {
    size_t first{}, last{};
public:
    bool contains(size_t at, std::span<const uint32_t> tail) {
        if (tail.size() >= 2 && tail[0] == 0xc0004600 && tail[1] == 0x407) {
            const auto b = indexed_barrier(tail);
            first = at + b.restore;
            last = at + b.scratch;
        }
        return first <= at && at < last;
    }
};

// Only a real SH list followed by a complete direct compute bank may bind a
// delayed launch. A post-acquire replacement must have that same width.
inline size_t bound_compute_bank(std::span<const uint32_t> words) {
    if (words.size() < 5 || words[0] != 0xc0036300 || !(words[1] || words[2]) ||
        words[3] != 0x80000000 || !words[4]) return 0;
    return indexed_compute_bank(words.subspan(5));
}

inline size_t delayed_grid(std::span<const uint32_t> words) {
    const auto bank = bound_compute_bank(words);
    if (!bank) return 0;
    const auto b = indexed_barrier(words.subspan(5 + bank));
    return b.matches(bank) ? 5 + bank + b.grid : 0;
}

// A direct launch may precede the next program's independent binding
// and full barrier. Both launches still require fresh register evidence.
inline size_t leading_grid(std::span<const uint32_t> words) {
    const auto bank = bound_compute_bank(words);
    if (!bank || words[5] != 0xc0107600) return 0;
    const size_t launch = 5 + bank;
    if (words.size() < launch + 5 || words[launch] != 0xc0031500) return 0;
    return delayed_grid(words.subspan(launch + 5)) ? launch : 0;
}
}
