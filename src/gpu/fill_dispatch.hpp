#pragma once
#include "gpu/buffer_view.hpp"
#include "gpu/shader/fill.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
// The full overwrite can be staged without a prior destination snapshot.
// Bound its expanded size to the same budget as a PS5S submission.
inline constexpr Word max_fill_threads = max_submission_bytes / 16;

inline constexpr std::size_t max_fill_steps = 64;
enum class FillBudget { snapshot, ordered_frame };

struct FillFootprint {
    Address program{};
    BufferExtent output{};
    std::array<Word, 4> data{};
};

// A full overwrite cannot also be an immutable input in this profile.
// Compare distances so the upper endpoint need never be materialized.
inline bool fill_overlaps(const BufferExtent& dst, Address base, std::size_t bytes) {
    return dst.address <= base ? base - dst.address < dst.size : dst.address - base < bytes;
}

inline void check_fill_input(const BufferExtent& dst, Address base, std::size_t bytes,
                             std::size_t offset) {
    if (bytes && fill_overlaps(dst, base, bytes))
        throw Error{"fill_resource_alias", offset};
}

inline FillFootprint decode_fill_footprint(const CommandEvent& cmd) {
    if (cmd.kind != CommandKind::dispatch || !cmd.thread_dimensions ||
        !cmd.count || cmd.count % fill_group_size)
        throw Error{"invalid_fill_grid", cmd.offset};

        // v0 carries local X. Eight user SGPRs precede the group X ID in s8.
        if (cmd.require(0x2e07) != fill_group_size || cmd.require(0x2e08) != 1 ||
            cmd.require(0x2e09) != 1 || cmd.require(0x2e12) != 0x402c0041 ||
            cmd.require(0x2e13) != 0x90)
            throw Error{"unsupported_compute_layout", cmd.offset};
        for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
            if (cmd.get(reg).value_or(0)) throw Error{"invalid_fill_grid", cmd.offset};
        const Address lo = cmd.require(0x2e0c), hi = cmd.require(0x2e0d);
        if (hi > 0xff || !(lo | hi)) throw Error{"invalid_compute_entry", cmd.offset};
    const Address program = (lo << 8) | (hi << 40);

        // s[0:3] is a linear FORMAT_32_32_32_32_UINT V# with identity
        // selectors. No inactive or partially overwritten records.
        const auto high = cmd.require(0x2e41);
        const Address base = cmd.require(0x2e40) | (Address(high & 0xffff) << 32);
        constexpr Word stride = 16;
        if (!base || base % sizeof(Word) || high >> 16 != stride ||
            cmd.require(0x2e42) != cmd.count || cmd.require(0x2e43) != 0x0004bfac)
            throw Error{"invalid_fill_destination", cmd.offset, base};
        const auto size = std::size_t(cmd.count) * stride;
        check_resource_range(base, size);
        if (base < program + fill_words * sizeof(Word) && program < base + size)
            throw Error{"compute_alias", cmd.offset, base, size};
    FillFootprint result{program, {base, stride, cmd.count, size}, {}};
    for (Word i = 0; i < result.data.size(); ++i) result.data[i] = cmd.require(0x2e44 + i);
    return result;
}

class FillDispatch {
    Address program;
    BufferExtent output;
    std::array<Word, 4> data;
public:
    explicit FillDispatch(const CommandEvent& cmd, FillBudget budget = FillBudget::snapshot) {
        constexpr Word max_frame_threads = (32u * 1024u * 1024u) / 16;
        if (cmd.count > (budget == FillBudget::ordered_frame ? max_frame_threads : max_fill_threads)) throw Error{"invalid_fill_grid", cmd.offset};
        const auto footprint = decode_fill_footprint(cmd);
        program = footprint.program;
        output = footprint.output;
        data = footprint.data;
    }

    Address entry() const { return program; }
    Word threads() const { return output.records; }
    auto payload() const { return data; }
    BufferExtent destination() const { return output; }

    // Use the bound entry even when the snapshot includes other programs.
    // Registration, synchronization and output allocation ownership are
    // checked by the caller at the appropriate submission boundary.
    std::array<Word, fill_words> code(std::span<const Snapshot> resources) const {
        const auto bytes = resource_range(program, fill_words * sizeof(Word), resources);
        std::array<Word, fill_words> words{};
        for (std::size_t i = 0; i < bytes.size(); ++i)
            words[i / 4] |= Word(bytes[i]) << (8 * (i % 4));
        try {
            decode_fill(words);
        } catch (Error& e) {
            e.word_address = program + e.offset * sizeof(Word);
            throw;
        }
        return words;
    }
};
}
