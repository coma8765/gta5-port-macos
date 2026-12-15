#pragma once
#include "gpu/shader/interpolation.hpp"

namespace ps5::gpu {
inline constexpr std::size_t modulation_words = 40;

// S_BUFFER_LOAD descriptors occupy four SGPRs. Offsets are in bytes,
// independent of the load width in dwords.
struct ModulationLoad {
    Word resource_sgpr, byte_offset, words;
    std::size_t offset;
};

// GFX1010 wave64. The first load supplies amplitude and angular frequency.
// The second supplies phase. The validated expression modulates U only and
// exports the sampled RGBA channels in order via two RTZ packs.
class ModulationProgram {
    Word resource{}, sampler{}, parameter{}, count{};
    ModulationLoad pair{}, angle{};
    std::array<InterpolationInput, 2> coordinates{};
    ModulationProgram() = default;
    friend ModulationProgram decode_modulation(std::span<const Word>);
public:
    Word resource_sgpr() const { return resource; }
    Word sampler_sgpr() const { return sampler; }
    Word m0_sgpr() const { return parameter; }
    Word vgpr_count() const { return count; }
    ModulationLoad parameters() const { return pair; }
    ModulationLoad phase() const { return angle; }
    auto uv() const { return coordinates; }
    static constexpr Word turns_bits() { return 0x3e22f983; } // 1/(2*pi)
    static constexpr std::size_t sample_offset() { return 30; }
};

inline ModulationProgram decode_modulation(std::span<const Word> code) try {
    if (code.size() < modulation_words) throw Error{"truncated_shader", code.size()};
    if (code.size() > modulation_words) throw Error{"modulation_trailing_code", modulation_words};
    auto expect = [&](unsigned pc, Word word, const char* reason) {
        if (code[pc] != word) throw Error{reason, pc};
    };
    ModulationProgram p;
    expect(0, 0xbfa00002, "unsupported_prefetch");
    p.parameter = code[1] & 255;
    if ((code[1] >> 8) != 0xbefc03 || p.parameter > 105)
        throw Error{"invalid_modulation_m0", 1};

    // Decode SMEM including SBASE (pairs), SDEST and the immediate with
    // null SOFFSET. The single phase load targets VCC_LO, used as data.
    auto load = [&](unsigned pc, Word width, Word offset) {
        const auto inst = code[pc];
        const auto base = (inst & 63) * 2;
        const auto opcode = width == 2 ? 0xf4240000 : 0xf4200000;
        if ((inst & 0xffffe000) != opcode || code[pc+1] != (0xfa000000 | offset) ||
            base % 4 || base + 4 > 106)
            throw Error{"invalid_modulation_load", pc};
        return ModulationLoad{base, offset, width, pc};
    };
    p.pair = load(2, 2, 0);
    p.angle = load(4, 1, 0x570);
    const Word amplitude = (code[2] >> 6) & 127;
    if (amplitude > 104 || amplitude % 2) throw Error{"invalid_modulation_pair", 2};
    constexpr Word phase = 106;
    if (((code[4] >> 6) & 127) != phase) throw Error{"invalid_modulation_phase", 4};
    const Word saved = (code[6] >> 16) & 127;
    if (saved > 104 || saved % 2 || code[6] != (0xbe80047e | (saved << 16)))
        throw Error{"invalid_modulation_exec", 6};
    expect(7, 0xbefe0a7e, "missing_wqm");

    // The MIMG instruction uses one NSA extension word for the second
    // coordinate. Its image and sampler descriptors are live from entry.
    expect(30, 0xf0800f0a, "invalid_modulation_sample");
    const Word sample = code[31], first = (sample >> 8) & 255;
    p.resource = ((sample >> 16) & 31) * 4;
    p.sampler = ((sample >> 21) & 31) * 4;
    if (sample >> 26 || first > 252 || code[32] > 255)
        throw Error{"invalid_modulation_sample", 30};
    // Distinct descriptor and parameter inputs. After each SGPR read its
    // slots can be reused, but the pending load results and saved EXEC
    // must survive until the arithmetic and final export respectively.
    struct Range {
        Word start, size;
        bool overlaps(Range other) const {
            return start < other.start + other.size && other.start < start + size;
        }
    };
    const Range params{p.pair.resource_sgpr, 4}, angle{p.angle.resource_sgpr, 4};
    const Range image{p.resource, 8}, sampler{p.sampler, 4}, m0{p.parameter, 1};
    const Range loaded{amplitude, 2}, exec{saved, 2};
    auto image_live = [&](Range r) { return image.overlaps(r) || sampler.overlaps(r); };
    if (image.start + 8 > 106 || sampler.start + 4 > 106 ||
        image.overlaps(sampler) || image_live(params) || image_live(angle))
        throw Error{"invalid_modulation_descriptors", 30};
    if (params.overlaps(angle)) throw Error{"invalid_modulation_descriptors", 4};
    if (image_live(m0) || params.overlaps(m0) || angle.overlaps(m0))
        throw Error{"invalid_modulation_m0", 1};
    if (image_live(loaded) || angle.overlaps(loaded))
        throw Error{"invalid_modulation_pair", 2};
    if (image_live(exec) || loaded.overlaps(exec))
        throw Error{"invalid_modulation_exec", 6};

    // Track values, not physical VGPR numbers. Every instruction consumes
    // all sources (including the implicit MAC accumulator) before writing.
    enum class Value {
        none, i, j, partial_u, partial_v, u, v, twice, reciprocal, bias,
        wave_angle, ratio, shifted, turns, lower, upper, sine, envelope, wave,
        modulated, red, green, blue, alpha, rg, ba
    };
    using enum Value;
    std::array<Value, 256> regs{};
    regs[0] = i;
    regs[1] = j;
    auto use = [&](unsigned pc, Word id, Value value) {
        if (id >= regs.size() || regs[id] != value) throw Error{"invalid_modulation_source", pc};
    };
    auto write = [&](Word id, Value value) {
        regs[id] = value;
        p.count = std::max(p.count, id+1);
    };
    auto interp = [&](unsigned pc, Word channel, bool finish) {
        const auto inst = code[pc];
        if ((inst & 0xfc03ff00) != (0xc8000000 | (Word(finish) << 16) | (channel << 8)))
            throw Error{"invalid_modulation_interpolation", pc};
        use(pc, inst & 255, finish ? j : i);
        const auto dst = (inst >> 18) & 255;
        const auto partial = channel ? partial_v : partial_u;
        if (finish) {
            use(pc, dst, partial);
            p.coordinates[channel] = {0, channel, pc};
        }
        write(dst, finish ? (channel ? v : u) : partial);
    };
    auto dst = [&](unsigned pc) { return (code[pc] >> 17) & 255; };
    auto unary = [&](unsigned pc, Word opcode, Value src, Value result) {
        if ((code[pc] & 0xfe01ff00) != opcode) throw Error{"invalid_modulation_unary", pc};
        use(pc, code[pc] & 255, src);
        write(dst(pc), result);
    };
    // With a VGPR source the low nine bits encode 256 + VGPR index.
    // Otherwise check the scalar register or inline constant exactly.
    auto binary = [&](unsigned pc, Word opcode, Value a, Value b, Value result, Word scalar = 0) {
        const auto inst = code[pc];
        if (inst >> 25 != opcode || (a == none && (inst & 511) != scalar))
            throw Error{"invalid_modulation_binary", pc};
        if (a != none) use(pc, (inst & 511) - 256, a);
        use(pc, (inst >> 9) & 255, b);
        if (result == modulated) use(pc, dst(pc), u);
        write(dst(pc), result);
    };
    // VOP3 MAD only. Check modifiers and the exact inline constants rather
    // than assuming FMA or folding the reciprocal into a division.
    auto mad = [&](unsigned pc, Word modifiers, Word operands, Value result) {
        if ((code[pc] & ~255u) != (0xd5410000 | modifiers) || code[pc+1] != operands)
            throw Error{"invalid_modulation_mad", pc};
        write(code[pc] & 255, result);
    };
    interp(8, 1, false);
    expect(9, 0xbf8cc07f, "missing_modulation_scalar_wait");
    // V_MUL_F32_SDWA, DWORD source and destination, UNUSED_PAD.
    if ((code[10] & 0xfe01ffff) != (0x100000f9 | (amplitude << 9)) || code[11] != 0x868606f4)
        throw Error{"invalid_modulation_sdwa", 10};
    write(dst(10), twice);
    interp(12, 0, false);
    mad(13, 0, 0xf4 | (amplitude << 9) | (0xf3 << 18), bias); // 2*A - 1
    interp(15, 1, true);
    unary(16, 0x7e005500, twice, reciprocal);
    interp(17, 0, true);
    const Word y = (code[19] >> 9) & 255;
    use(18, y, v);
    mad(18, 0, (amplitude + 1) | ((256+y) << 9) | (phase << 18), wave_angle);
    binary(20, 0x08, u, reciprocal, ratio);
    binary(21, 0x03, u, bias, shifted);
    binary(22, 0x08, none, wave_angle, turns, 0xf8); // radians to turns
    binary(23, 0x10, none, ratio, lower, 0x80); // max(0, ratio)
    const Word rcp = code[25] & 255, x = (code[25] >> 9) & 255;
    use(24, rcp, reciprocal);
    use(24, x, shifted);
    mad(24, 0x8000, (1u << 29) | (256+rcp) | ((256+x) << 9) | (0xf2 << 18), upper);
    unary(26, 0x7e006b00, turns, sine);
    binary(27, 0x0f, upper, lower, envelope);
    binary(28, 0x08, none, sine, wave, amplitude);
    binary(29, 0x1f, envelope, wave, modulated);
    use(30, sample & 255, modulated);
    use(30, code[32], v);
    write(first, red);
    write(first+1, green);
    write(first+2, blue);
    write(first+3, alpha);
    expect(33, 0xbf8c3f70, "missing_modulation_sample_wait");
    binary(34, 0x2f, red, green, rg);
    binary(35, 0x2f, blue, alpha, ba);
    expect(36, 0xbefe0400 | saved, "missing_exec_restore");
    expect(37, 0xf8001c0f, "invalid_modulation_export");
    if (code[38] >> 16) throw Error{"invalid_modulation_export", 37};
    use(37, code[38] & 255, rg);
    use(37, code[38] >> 8, ba);
    expect(39, 0xbf810000, "missing_modulation_end");
    return p;
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}
}
