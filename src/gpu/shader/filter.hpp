#pragma once
#include "gpu/shader/modulation.hpp"

#include <bit>
#include <cmath>

namespace ps5::gpu {
inline constexpr std::size_t horizontal_filter_words = 110;
inline constexpr std::size_t vertical_filter_words = 109;
enum class FilterAxis { horizontal, vertical };

// Supported host input domain for RGBA8 images up to 16384 texels per
// axis and finite normalized UVs in [-16,16]. Zero collapses all taps.
// Otherwise spacing / extent remains normal (>= 2^-110), and adding
// the largest three-step offset cannot overflow single precision.
inline void validate_filter_spacing(float spacing, std::size_t offset = 0) {
    // Inspect the payload so flush-to-zero cannot hide a subnormal.
    const Word magnitude = std::bit_cast<Word>(spacing) & 0x7fffffffu;
    if (magnitude && (magnitude < std::bit_cast<Word>(0x1p-96f) ||
                      magnitude > std::bit_cast<Word>(0x1p96f)))
        throw Error{"invalid_filter_spacing", offset};
}

struct FilterSample {
    int tap; // -3 through +3, in units of the scalar step
    std::size_t offset;
};

// A separable, symmetric RGBA FIR. Each lane accumulates taps -2 through
// +2 in order, then adds the weighted sum of the two outer samples.
class FilterProgram {
    FilterAxis direction{};
    Word count{2};
    std::array<Word, 4> coefficients{};
    std::array<FilterSample, 7> reads{};
    std::array<InterpolationInput, 2> coordinates{};
    FilterProgram() = default;
    friend FilterProgram decode_filter(std::span<const Word>);
public:
    FilterAxis axis() const { return direction; }
    Word vgpr_count() const { return count; }
    auto weights() const { return coefficients; } // FP32 bits, center outward
    auto samples() const { return reads; }       // issue order
    auto uv() const { return coordinates; }
    static constexpr Word resource_sgpr() { return 0; }
    static constexpr Word sampler_sgpr() { return 8; }
    static constexpr Word m0_sgpr() { return 16; }
    static constexpr ModulationLoad step() { return {12, 0x584, 1, 2}; }
};

inline FilterProgram decode_filter(std::span<const Word> code) try {
    // Vertical issues GET_RESINFO between P1 and P2. Horizontal waits
    // until both are complete. Check the complete opcode at its own PC.
    if (code.size() < vertical_filter_words) throw Error{"truncated_shader", code.size()};
    const bool vertical = (code[9] >> 26) == 0x3c;
    const auto size = vertical ? vertical_filter_words : horizontal_filter_words;
    if (code.size() < size) throw Error{"truncated_shader", code.size()};
    if (code.size() > size) throw Error{"filter_trailing_code", size};
    FilterProgram p;
    p.direction = vertical ? FilterAxis::vertical : FilterAxis::horizontal;
    auto expect = [&](size_t pc, Word word, const char* reason) {
        if (code[pc] != word) throw Error{reason, pc};
    };
    expect(0, 0xbfa00003, "unsupported_prefetch");
    // M0 consumes s16 before the scalar load reuses it as the step.
    expect(1, 0xbefc0300 | p.m0_sgpr(), "invalid_filter_m0");
    expect(2, 0xf4200406, "invalid_filter_load");
    expect(3, 0xfa000000 | p.step().byte_offset, "invalid_filter_load");
    expect(4, 0xbeea047e, "missing_exec_save");
    expect(5, 0xbefe0a7e, "missing_wqm");

    enum class Kind { empty, i, j, zero, partial, u, v, resolution, dimension,
                      reciprocal, delta, texel, outer, sum, packed };
    struct Value {
        Kind kind{};
        int tap{};
        Word lane{};
        bool operator==(const Value&) const = default;
    };
    using enum Kind;
    std::array<Value, 256> regs{};
    regs[0] = {i};
    regs[1] = {j};
    auto use = [&](size_t pc, Word id, Value required) {
        if (id >= regs.size() || regs[id] != required) throw Error{"invalid_filter_source", pc};
    };
    auto write = [&](size_t pc, Word id, Value value) {
        if (id >= regs.size()) throw Error{"invalid_filter_destination", pc};
        regs[id] = value;
        p.count = std::max(p.count, id + 1);
    };
    auto dst = [&](size_t pc) { return (code[pc] >> 17) & 255; };
    if ((code[6] & 0xfe01ffff) != 0x7e000280) throw Error{"invalid_filter_mip", 6};
    write(6, dst(6), {zero});
    auto interpolate = [&](size_t pc, bool finish) {
        for (Word n = 0; n < 2; ++n, ++pc) {
            const auto op = code[pc];
            const auto channel = (op >> 8) & 1;
            const auto target = (op >> 18) & 255;
            if ((op & 0xfc03fe00) != (0xc8000000 | (Word(finish) << 16)))
                throw Error{"invalid_filter_interpolation", pc};
            use(pc, op & 255, {finish ? j : i});
            if (finish) {
                use(pc, target, {partial, 0, channel});
                p.coordinates[channel] = {0, channel, pc};
                write(pc, target, {channel ? v : u});
            } else {
                if (regs[target].kind == partial) throw Error{"invalid_filter_partial", pc};
                write(pc, target, {partial, 0, channel});
            }
        }
    };
    interpolate(7, false);
    if (!vertical) interpolate(9, true);
    const size_t info = vertical ? 9 : 11;
    expect(info, vertical ? 0xf0380208 : 0xf0380108, "invalid_filter_dimension");
    const auto query = code[info+1];
    if (query >> 16) throw Error{"invalid_filter_image", info+1};
    use(info+1, query & 255, {zero});
    write(info+1, (query >> 8) & 255, {resolution});
    if (vertical) interpolate(11, true);
    expect(13, 0xbf8c3f70, "missing_filter_wait");
    auto unary = [&](size_t pc, Word opcode, Kind input, Kind output) {
        if ((code[pc] & 0xfe01ff00) != opcode) throw Error{"invalid_filter_unary", pc};
        use(pc, code[pc] & 255, {input});
        write(pc, dst(pc), {output});
    };
    unary(14, 0x7e000d00, resolution, dimension);
    unary(15, 0x7e005500, dimension, reciprocal);
    expect(16, 0xbf8cc07f, "missing_filter_scalar_wait");
    if ((code[17] & 0xfe0001ff) != 0x10000010) throw Error{"invalid_filter_step", 17};
    use(17, (code[17] >> 9) & 255, {reciprocal});
    write(17, dst(17), {delta});

    const Kind axis = vertical ? v : u;
    // VOP3 MAD. The first two offsets use +/-s16 * reciprocal directly.
    // Later taps consume the precomputed product in a VGPR.
    auto mad = [&](size_t pc, int tap, Word scalar, Kind factor, Word modifiers = 0) {
        if ((code[pc] & ~255u) != 0xd5410000) throw Error{"invalid_filter_mad", pc};
        const auto operands = code[pc+1];
        if ((operands & 0xf80001ff) != (modifiers | scalar))
            throw Error{"invalid_filter_modifier", pc+1};
        use(pc+1, ((operands >> 9) & 511) - 256, {factor});
        use(pc+1, ((operands >> 18) & 511) - 256, {axis});
        write(pc, code[pc] & 255, {axis, tap});
    };
    auto outer_uv = [&](size_t pc, int tap) {
        if ((code[pc] & 0xfe000100) != 0x40000100) throw Error{"invalid_filter_outer", pc};
        expect(pc+1, tap < 0 ? 0xc0400000 : 0x40400000, "invalid_filter_distance");
        use(pc, code[pc] & 255, {delta});
        use(pc, (code[pc] >> 9) & 255, {axis});
        if (regs[dst(pc)].kind == texel) throw Error{"pending_filter_write", pc};
        write(pc, dst(pc), {axis, tap});
    };
    mad(18, -1, 16, reciprocal, 1u << 29);
    mad(20, 1, 16, reciprocal);
    mad(22, -2, 0xf5, delta);
    outer_uv(24, 3);
    mad(26, 2, 0xf4, delta);

    // MIMG: the adjacent form takes U and U+1, NSA supplies V separately.
    // Capture both sources before assigning the four return registers.
    auto sample = [&](size_t pc, unsigned index, int tap, bool nsa) {
        expect(pc, nsa ? 0xf0800f0a : 0xf0800f08, "invalid_filter_sample");
        const auto operands = code[pc+1];
        const Word x = operands & 255, y = nsa ? code[pc+2] : x+1;
        const Word base = (operands >> 8) & 255;
        if (operands >> 16 != 0x40 || base > 252) throw Error{"invalid_filter_binding", pc+1};
        use(pc+1, x, {u, vertical ? 0 : tap});
        use(pc+1+nsa, y, {v, vertical ? tap : 0});
        p.reads[index] = {tap, pc};
        for (Word lane = 0; lane < 4; ++lane) {
            if (regs[base+lane].kind == texel) throw Error{"pending_filter_write", pc+1};
            write(pc+1, base+lane, {texel, tap, lane});
        }
    };
    if (vertical) {
        sample(28, 0, -1, true);
        sample(31, 1, -2, true);
        sample(34, 2, 0, false);
    } else {
        sample(28, 0, -2, false);
        sample(30, 1, -1, true);
        sample(33, 2, 0, true);
    }
    sample(36, 3, 1, true);
    outer_uv(39, -3);
    sample(41, 4, 2, true);
    sample(44, 5, 3, true);
    sample(47, 6, -3, false);

    // Memory returns retire in issue order within this class. A pending
    // destination may not be reused even when neither source reads it.
    size_t ready = 0;
    auto wait = [&](size_t pc, unsigned outstanding) {
        expect(pc, 0xbf8c3f70 | outstanding, "missing_filter_wait");
        ready = p.reads.size() - outstanding;
    };
    auto accumulate = [&](size_t pc, Value value) {
        const auto prior = regs[dst(pc)];
        if (prior.kind == texel)
            for (size_t n = ready; n < p.reads.size(); ++n)
                if (prior.tap == p.reads[n].tap) throw Error{"pending_filter_write", pc};
        write(pc, dst(pc), value);
    };
    auto weight = [&](size_t pc, int tap) {
        auto& bits = p.coefficients[std::abs(tap)];
        const auto coefficient = std::bit_cast<float>(code[pc]);
        // Positive, normal, and enough exponent room for UNORM8 products.
        if (!(coefficient >= 0x1p-96f && coefficient <= 1) || (bits && bits != code[pc]))
            throw Error{"invalid_filter_weight", pc};
        bits = code[pc];
    };
    wait(49, vertical ? 5 : 6);
    for (size_t pc = 50; pc < 58; pc += 2) {
        const auto op = code[pc];
        const auto src = regs[(op >> 9) & 255];
        if ((op & 0xfe0001ff) != 0x100000ff || src.kind != texel || src.tap != -2)
            throw Error{"invalid_filter_product", pc};
        weight(pc+1, -2);
        accumulate(pc, {sum, -2, src.lane});
    }

    // MADMK multiplies a sampled channel by the literal, then adds the
    // matching previous sum. Resolve independent channel scheduling and
    // in-place renaming. Only the final stage consumes the +/-3 pair.
    auto add_tap = [&](size_t pc, bool second) {
        const auto op = code[pc];
        const auto a = regs[op & 255], b = regs[(op >> 9) & 255];
        const auto tap = b.tap + 1;
        if ((op & 0xfe000100) != 0x40000100 || b.kind != sum || tap > 3 ||
            (tap == -1) != second || a != Value{tap == 3 ? outer : texel, tap, b.lane})
            throw Error{"invalid_filter_sum", pc};
        weight(pc+1, tap);
        accumulate(pc, {sum, tap, b.lane});
    };
    size_t cursor = 58;
    if (!vertical) wait(cursor++, 5);
    for (unsigned n = 0; n < 4; ++n, cursor += 2) add_tap(cursor, true);
    wait(cursor++, 0);
    const auto pack = size - 6;
    while (cursor < pack) {
        const auto op = code[cursor];
        if ((op & 0xfe000100) == 0x06000100) {
            const auto a = regs[op & 255];
            if (a.kind != texel || a.tap != -3) throw Error{"invalid_filter_pair", cursor};
            use(cursor, (op >> 9) & 255, {texel, 3, a.lane});
            accumulate(cursor, {outer, 3, a.lane});
            ++cursor;
        } else {
            if (cursor+1 >= pack) throw Error{"invalid_filter_sum", cursor};
            add_tap(cursor, false);
            cursor += 2;
        }
    }
    // Near-unit decimal kernels can slightly exceed one. Even including
    // FP32 rounding this stays below the next binary16 value, 1 + 2^-10.
    double bound = 0;
    for (unsigned n = 0; n < 4; ++n)
        bound += (n ? 2.0 : 1.0) * std::bit_cast<float>(p.coefficients[n]);
    if (bound > 1 + 0x1p-12) throw Error{"filter_gain_limit", pack};
    for (Word n = 0; n < 2; ++n) {
        const auto pc = pack+n;
        if ((code[pc] & 0xfe000100) != 0x5e000100) throw Error{"invalid_filter_pack", pc};
        use(pc, code[pc] & 255, {sum, 3, 2*n});
        use(pc, (code[pc] >> 9) & 255, {sum, 3, 2*n+1});
        write(pc, dst(pc), {packed, 0, n});
    }
    expect(pack+2, 0xbefe046a, "missing_exec_restore");
    expect(pack+3, 0xf8001c0f, "unsupported_filter_export");
    const auto operands = code[pack+4];
    if (operands >> 16) throw Error{"invalid_filter_export", pack+4};
    use(pack+4, operands & 255, {packed, 0, 0});
    use(pack+4, operands >> 8, {packed, 0, 1});
    expect(pack+5, 0xbf810000, "missing_filter_end");
    return p;
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}
}
