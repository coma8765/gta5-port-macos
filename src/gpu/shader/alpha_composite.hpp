#pragma once
#include "gpu/shader/interpolation.hpp"

namespace ps5::gpu {
inline constexpr std::size_t alpha_composite_words = 22;

// Each sample reads only .a. The compressed export consumes two pairs of
// RTZ halves. A missing sample denotes the supported inline constant 1.0.
struct AlphaSample {
    Word resource_sgpr;
    std::size_t offset;
};
struct AlphaChannel {
    std::optional<AlphaSample> sample;
    std::size_t pack_offset;
};

class AlphaCompositeProgram {
    Word count{};
    std::array<InterpolationInput, 2> coordinates{};
    std::array<AlphaSample, 3> reads{};
    std::array<AlphaChannel, 4> output{};
    AlphaCompositeProgram() = default;
    friend AlphaCompositeProgram decode_alpha_composite(std::span<const Word>);
public:
    static constexpr Word sampler_sgpr() { return 24; }
    static constexpr Word m0_sgpr() { return 28; }
    Word vgpr_count() const { return count; }
    auto uv() const { return coordinates; }
    auto samples() const { return reads; } // issue order, not descriptor order
    auto rgba() const { return output; }
};

// GFX1010 wave64, perspective I,J in v0,v1. Decode the fixed instruction
// schedule but track VGPR values independently of the physical allocation.
inline AlphaCompositeProgram decode_alpha_composite(std::span<const Word> code) try {
    if (code.size() < alpha_composite_words) throw Error{"truncated_shader", code.size()};
    if (code.size() > alpha_composite_words) throw Error{"alpha_trailing_code", alpha_composite_words};
    auto expect = [&](std::size_t pc, Word word, const char* reason) {
        if (code[pc] != word) throw Error{reason, pc};
    };
    AlphaCompositeProgram p;
    expect(0, 0xbfa00001, "unsupported_prefetch");
    expect(1, 0xbefc0300 | p.m0_sgpr(), "invalid_alpha_m0");
    expect(2, 0xbeea047e, "missing_exec_save");
    expect(3, 0xbefe0a7e, "missing_wqm");

    enum class Kind { empty, partial, uv, sample, ba, rg };
    struct Value {
        Kind kind{};
        Word index{};
        bool operator==(const Value&) const = default;
    };
    std::array<Value, 256> regs{};
    auto reg = [&](Word id) -> Value& {
        p.count = std::max(p.count, id + 1);
        return regs[id];
    };

    // P1 x,y use I. Both P2s need J and the matching partial in VDST.
    for (Word i = 0; i < 4; ++i) {
        const auto pc = 4 + i;
        const auto inst = code[pc];
        const Word channel = i % 2, phase = i / 2;
        const Word dst = (inst >> 18) & 255;
        if ((inst & ~(255u << 18)) != (0xc8000000 | phase << 16 | channel << 8 | phase))
            throw Error{"invalid_alpha_interp", pc};
        auto& v = reg(dst);
        if (!phase) {
            if ((i == 0 && dst == 0) || dst == 1 || v.kind != Kind::empty)
                throw Error{"invalid_alpha_p1", pc};
            v = {Kind::partial, channel};
        } else {
            if (v != Value{Kind::partial, channel}) throw Error{"invalid_alpha_p2", pc};
            p.coordinates[channel] = {0, channel, pc};
            v = {Kind::uv, channel};
        }
    }

    constexpr Word resources[]{16, 0, 8};
    for (Word i = 0; i < 3; ++i) {
        const auto pc = 8 + i * 2;
        expect(pc, 0xf0800808, "invalid_alpha_sample"); // 2D, dmask=8
        const auto operands = code[pc+1];
        const Word src = operands & 255, dst = (operands >> 8) & 255;
        const Word resource = ((operands >> 16) & 31) * 4;
        const Word sampler = ((operands >> 21) & 31) * 4;
        if (operands >> 26 || resource != resources[i] || sampler != p.sampler_sgpr())
            throw Error{"invalid_alpha_binding", pc+1};
        if (src == 255 || reg(src) != Value{Kind::uv, 0} || reg(src+1) != Value{Kind::uv, 1})
            throw Error{"invalid_alpha_uv", pc+1};
        // Only the last sample may reuse a coordinate. No outstanding
        // return value can be overwritten by another in-flight load.
        auto& result = reg(dst);
        if (result.kind == Kind::sample || (i != 2 && result.kind == Kind::uv))
            throw Error{"invalid_alpha_destination", pc+1};
        p.reads[i] = {resource, pc};
        result = {Kind::sample, i};
    }

    // All three operations are VM reads. After vmcnt(1) the first two
    // are ready, while the third destination is still unavailable.
    expect(14, 0xbf8c3f71, "invalid_alpha_wait");
    const auto ba = code[15];
    const auto blue = reg(ba & 255), alpha = reg((ba >> 9) & 255);
    auto& high = reg((ba >> 17) & 255);
    if ((ba & 0xfe000100) != 0x5e000100 || blue != Value{Kind::sample, 1} ||
        alpha != Value{Kind::sample, 0} || high == Value{Kind::sample, 2})
        throw Error{"invalid_alpha_ba", 15};
    p.output[2] = {p.reads[blue.index], 15};
    p.output[3] = {p.reads[alpha.index], 15};
    high = {Kind::ba};

    expect(16, 0xbf8c3f70, "invalid_alpha_wait");
    const auto rg = code[17];
    const auto green = reg((rg >> 9) & 255);
    auto& low = reg((rg >> 17) & 255);
    if ((rg & 0xfe0001ff) != 0x5e0000f2 || green != Value{Kind::sample, 2} || low.kind == Kind::ba)
        throw Error{"invalid_alpha_rg", 17};
    p.output[0] = {std::nullopt, 17};
    p.output[1] = {p.reads[green.index], 17};
    low = {Kind::rg};

    expect(18, 0xbefe046a, "missing_exec_restore");
    expect(19, 0xf8001c0f, "unsupported_alpha_export");
    if ((code[20] >> 16) || reg(code[20] & 255).kind != Kind::rg ||
        reg((code[20] >> 8) & 255).kind != Kind::ba)
        throw Error{"invalid_alpha_export", 20};
    expect(21, 0xbf810000, "missing_alpha_end");
    return p;
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}
}
