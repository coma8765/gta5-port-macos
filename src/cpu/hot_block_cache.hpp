#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace ps5::cpu::native_blocks {

// Engine-local, allocation-free admission for short immutable-text blocks.
// Block owns the key snapshot, visit count and decoded operations. A zero
// count after decode is a cached rejection, including partial decodes.
template<class Block, std::size_t Sets = 128, unsigned Threshold = 8>
class HotBlockCache {
    static_assert(Sets && Threshold);
    struct Set {
        std::array<Block, 2> ways{};
        unsigned victim{};
    };
    std::array<Set, Sets> sets{};

public:
    // The returned pointer is borrowed until the next lookup. Execution
    // guards (budget, checkpoints, register state) never enter the profile.
    const Block* lookup(std::uint64_t pc, std::span<const std::uint8_t> text) {
        auto& set = sets[(pc ^ (pc >> 7)) % Sets];
        if (text.empty() || text.size() > set.ways[0].text.size()) return nullptr;
        unsigned i = set.victim;
        for (unsigned way = 0; way < 2; ++way) {
            if (set.ways[way].visits && set.ways[way].pc == pc) {
                i = way;
                break;
            }
        }
        auto& b = set.ways[i];
        if (b.pc != pc || b.length != text.size() ||
            std::memcmp(b.text.data(), text.data(), text.size())) {
            b = {};
            b.pc = pc;
            b.length = static_cast<unsigned>(text.size());
            std::memcpy(b.text.data(), text.data(), text.size());
        }
        if (b.visits < Threshold && ++b.visits == Threshold && !b.decode())
            b.count = 0;

        // Protect a decoded loop from one-off aliases and rejected blocks.
        // With equal admission status, replace the least recently used.
        set.victim = !b.count && set.ways[i ^ 1].count ? i : i ^ 1;
        return b.count ? &b : nullptr;
    }
};
}
