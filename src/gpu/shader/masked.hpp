#pragma once
#include "gpu/shader/interpolation.hpp"

namespace ps5::gpu {
inline constexpr std::size_t masked_words = 43;

class MaskedProgram {
    InterpolationProgram color;
    std::array<Word, 3> rgb;
    MaskedProgram(InterpolationProgram products, std::array<Word, 3> key)
        : color(products), rgb(key) {}
    friend MaskedProgram decode_masked(std::span<const Word>);
public:
    const InterpolationProgram& products() const { return color; }
    std::array<Word, 3> key() const { return rgb; }
};

inline MaskedProgram decode_masked(std::span<const Word> code) try {
    if (code.size() < masked_words) throw Error{"truncated_shader", code.size()};
    if (code.size() > masked_words) throw Error{"masked_trailing_code", masked_words};
    auto expect = [&](std::size_t pc, Word instruction, const char* reason) {
        if (code[pc] != instruction) throw Error{reason, pc};
    };
    auto pair = [](Word id, std::size_t pc) {
        if (id > 104 || id % 2) throw Error{"invalid_mask_sgpr", pc};
        return id;
    };
    const Word saved = pair((code[2] >> 16) & 127, 2);
    constexpr std::size_t empty = 39;
    const auto products = InterpolationProgram::decode_color(code.first(empty), saved);

    // All compares are after VM_CNT reaches zero and before color P1. The
    // SDWA destinations may reuse dead descriptor registers, but both masks
    // must survive until combined with the third comparison in VCC.
    const auto texel = (code[9] >> 8) & 255;
    auto constant = [](Word operand, std::size_t pc) -> Word {
        if (operand == 0x80) return 0;
        if (operand == 0xf2) return 1;
        throw Error{"invalid_mask_constant", pc};
    };
    std::array<Word, 3> key{};
    auto compare = [&](std::size_t pc, Word channel) {
        expect(pc, 0x7c0400f9 | ((texel + channel) << 9), "invalid_mask_compare");
        const Word extra = code[pc + 1];
        // SDWA compare to scalar inline constant, DWORD/DWORD, no modifiers.
        if ((extra & 0xffff8000) != 0x06868000)
            throw Error{"invalid_mask_sdwa", pc + 1};
        key[channel] = constant(extra & 255, pc + 1);
        const Word dest = pair((extra >> 8) & 127, pc + 1);
        if (dest == saved) throw Error{"invalid_mask_sgpr", pc + 1};
        return dest;
    };
    const auto red = compare(11, 0);
    if ((code[13] & ~511u) != (0x7c040000 | ((texel + 2) << 9)))
        throw Error{"invalid_mask_compare", 13};
    key[2] = constant(code[13] & 511, 13);
    const auto green = compare(14, 1);
    if (green == red) throw Error{"invalid_mask_sgpr", 15};

    // VCC = (B == key.b) & (R == key.r) & (G == key.g). ANDN2 removes
    // matching lanes from the original EXEC, setting SCC if any remain.
    expect(16, 0x87ea006a | (red << 8), "invalid_mask_and");
    expect(17, 0x87ea6a00 | green, "invalid_mask_and");
    expect(18, 0x8a806a00 | (saved << 16) | saved, "invalid_mask_andn2");
    constexpr Word branch = 19;
    expect(branch, 0xbf840000 | (empty - branch - 1), "invalid_mask_branch");
    expect(20, 0xbefe0a00 | saved, "invalid_mask_wqm");

    // SCC0 jumps over the normal compressed export and its END. This path
    // clears EXEC and performs a DONE/VM export with every channel disabled.
    expect(empty, 0xbefe0480, "invalid_empty_exec");
    expect(empty + 1, 0xf8001c00, "invalid_empty_export");
    expect(empty + 2, 0, "invalid_empty_export");
    expect(empty + 3, 0xbf810000, "missing_mask_end");
    return {products, key};
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}
}
