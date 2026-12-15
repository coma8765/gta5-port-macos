#pragma once
#include "gpu/commands.hpp"

#include <algorithm>

namespace ps5::gpu {
// GFX10.3 fragment entry contract: perspective I,J in v0,v1, color in
// attr0.xyzw and texture coordinates in attr1.xy. Pipeline validation must
// also check the SGPR bindings, interpolator configuration and MRT format.
inline constexpr std::size_t max_interpolation_words = 256;
struct InterpolationInput {
    Word attribute, channel;
    std::size_t offset; // P2
};
struct InterpolationProduct {
    Word sampled;
    InterpolationInput input;
    std::size_t offset; // MUL
};

class MaskedProgram;

// Each channel represents half_rtz(sample[component] * input). Resolve
// register reuse and the compressed export into final RGBA order.
class InterpolationProgram {
    Word resource{}, sampler{}, parameter{}, count{};
    std::size_t image{};
    std::array<InterpolationInput, 2> coordinates{};
    std::array<InterpolationProduct, 4> output{};
    InterpolationProgram() = default;
    // Masked fragments have a checked branch between the sample and color
    // interpolations. Keep the original word offsets in both schedules.
    static InterpolationProgram decode_color(std::span<const Word>, std::optional<Word> saved);
    friend MaskedProgram decode_masked(std::span<const Word>);
    friend InterpolationProgram decode_interpolation(std::span<const Word>);
public:
    Word resource_sgpr() const { return resource; }
    Word sampler_sgpr() const { return sampler; }
    Word m0_sgpr() const { return parameter; }
    Word vgpr_count() const { return count; }
    std::size_t sample_offset() const { return image; }
    auto uv() const { return coordinates; }
    auto rgba() const { return output; }
};

inline InterpolationProgram InterpolationProgram::decode_color(std::span<const Word> code,
                                                                 std::optional<Word> saved) {
    if (code.size() > max_interpolation_words)
        throw Error{"interpolation_word_limit", max_interpolation_words};

    InterpolationProgram program;
    std::size_t cursor = 0;
    auto next = [&](std::size_t pc) {
        if (cursor == code.size()) throw Error{"truncated_shader", pc};
        return code[cursor++];
    };
    auto expect = [&](Word word, const char* reason) {
        const auto pc = cursor;
        if (next(pc) != word) throw Error{reason, pc};
    };
    auto wait_for_sample = [&] {
        const auto wait = next(cursor);
        if (wait != 0xbf8c3f70 && wait != 0xbf8c0000)
            throw Error{"missing_interpolation_wait", cursor - 1};
    };
    expect(saved ? 0xbfa00002 : 0xbfa00001, "unsupported_prefetch");
    const auto m0 = next(1);
    program.parameter = m0 & 255;
    if ((m0 >> 8) != 0xbefc03 || program.parameter > 105)
        throw Error{"unsupported_interpolation_m0", 1};
    // The straight-line variant can keep EXEC in VCC. A masked fragment
    // needs a separate SGPR pair for EXEC because the compares write VCC.
    const Word exec_save = saved.value_or(106);
    expect(0xbe80047e | (exec_save << 16), "missing_exec_save");
    expect(0xbefe0a7e, "missing_wqm");

    enum class Kind { empty, i, j, partial, input, texel, product, pair };
    struct Value {
        Kind kind{};
        Word index{};
    };
    std::array<Value, 256> regs{};
    regs[0] = {Kind::i};
    regs[1] = {Kind::j};
    auto reg = [&](Word id) -> Value& {
        program.count = std::max(program.count, id + 1);
        return regs[id];
    };
    std::array<InterpolationInput, 6> inputs{};
    Word started = 0, finished = 0;
    // RDNA 2 ISA §10.4.2. P1 writes the partial result that P2 reads
    // implicitly from VDST. Allow the sample anywhere after both UVs.
    for (unsigned n = 0; n < 13; ++n) {
        if (saved && n == 5) {
            wait_for_sample();
            // decode_masked validates the ten scalar/compare words here.
            // They do not change VGPR contents on the nonempty path.
            cursor += 10;
        }
        const auto pc = cursor;
        const Word inst = next(pc);
        if (saved && (n == 4) != (inst == 0xf0800f08))
            throw Error{"invalid_mask_sample", pc};
        if (inst == 0xf0800f08 && !program.image) { // IMAGE_SAMPLE 2D, RGBA
            const Word operands = next(pc);
            const Word src = operands & 255, dst = (operands >> 8) & 255;
            const Word resource = ((operands >> 16) & 31) * 4;
            const Word sampler = ((operands >> 21) & 31) * 4;
            if (operands >> 26 || src > 254 || dst > 252 ||
                resource + 8 > 106 || sampler + 4 > 106 ||
                (sampler < resource + 8 && resource < sampler + 4) ||
                (resource <= program.parameter && program.parameter < resource + 8) ||
                (sampler <= program.parameter && program.parameter < sampler + 4))
                throw Error{"unsupported_interpolation_binding", pc};
            // M0 was loaded before the EXEC save. Both descriptors are
            // still live until the sample and cannot alias the saved pair.
            if (saved && ((*saved < resource + 8 && resource < *saved + 2) ||
                          (*saved < sampler + 4 && sampler < *saved + 2)))
                throw Error{"invalid_mask_sgpr", 2};
            program.resource = resource;
            program.sampler = sampler;
            program.image = pc;
            for (Word i = 0; i < 2; ++i) {
                auto uv = reg(src + i);
                if (uv.kind != Kind::input || inputs[uv.index].attribute != 1)
                    throw Error{"invalid_interpolation_uv", pc};
                program.coordinates[i] = inputs[uv.index];
            }
            for (Word i = 0; i < 4; ++i) {
                if (reg(dst + i).kind == Kind::partial)
                    throw Error{"overwritten_interpolation", pc};
                reg(dst + i) = {Kind::texel, i};
            }
            continue;
        }
        if ((inst & 0xfc020000) != 0xc8000000)
            throw Error{"unsupported_interpolation_opcode", pc};
        const Word attribute = (inst >> 10) & 63, channel = (inst >> 8) & 3;
        const Word id = attribute * 4 + channel;
        if (id >= inputs.size()) throw Error{"unsupported_interpolation_attribute", pc};
        const auto source = reg(inst & 255);
        auto& dest = reg((inst >> 18) & 255);
        if (dest.kind == Kind::texel) throw Error{"pending_interpolation_write", pc};
        if ((inst & 0x10000) == 0) {
            if (source.kind != Kind::i || dest.kind == Kind::partial || (started & (1u << id)))
                throw Error{"invalid_interpolation_p1", pc};
            started |= 1u << id;
            dest = {Kind::partial, id};
        } else {
            if (source.kind != Kind::j || dest.kind != Kind::partial || dest.index != id)
                throw Error{"invalid_interpolation_p2", pc};
            finished |= 1u << id;
            inputs[id] = {attribute, channel, pc};
            dest = {Kind::input, id};
        }
    }
    if (!program.image || finished != 0x3f) throw Error{"incomplete_interpolation", cursor};
    if (!saved) wait_for_sample();

    std::array<InterpolationProduct, 4> products{};
    std::array<std::array<Word, 2>, 2> packs{};
    // VOP2 src0 must be a VGPR (bit 8 set). Read both sources before
    // replacing the destination so in-place multiplies and packs work.
    for (Word i = 0; i < 6; ++i) {
        const auto pc = cursor;
        const auto inst = next(pc);
        const bool mul = i < 4;
        if ((inst & 0xfe000100) != (mul ? 0x10000100 : 0x5e000100))
            throw Error{"unsupported_interpolation_math", pc};
        auto a = reg(inst & 255), b = reg((inst >> 9) & 255);
        auto& dest = reg((inst >> 17) & 255);
        if (mul) {
            if (b.kind == Kind::texel) std::swap(a, b);
            if (a.kind != Kind::texel || b.kind != Kind::input || inputs[b.index].attribute != 0)
                throw Error{"invalid_interpolation_product", pc};
            products[i] = {a.index, inputs[b.index], pc};
            dest = {Kind::product, i};
        } else {
            if (a.kind != Kind::product || b.kind != Kind::product)
                throw Error{"invalid_interpolation_pack", pc};
            packs[i - 4] = {a.index, b.index};
            dest = {Kind::pair, i - 4};
        }
    }
    expect(0xbefe0400 | exec_save, "missing_exec_restore");
    const auto pc = cursor;
    expect(0xf8001c0f, "unsupported_interpolation_export"); // MRT0 DONE COMPR VM
    const Word channels = next(pc);
    if (channels >> 16) throw Error{"unsupported_interpolation_export", pc};
    for (Word i = 0; i < 2; ++i) {
        const auto pair = reg((channels >> (8 * i)) & 255);
        if (pair.kind != Kind::pair) throw Error{"invalid_interpolation_export", pc};
        for (Word j = 0; j < 2; ++j)
            program.output[2 * i + j] = products[packs[pair.index][j]];
    }
    expect(0xbf810000, "missing_interpolation_end");
    if (cursor != code.size()) throw Error{"interpolation_trailing_code", cursor};
    return program;
}

inline InterpolationProgram decode_interpolation(std::span<const Word> code) try {
    return InterpolationProgram::decode_color(code, std::nullopt);
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}
}
