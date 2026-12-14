#pragma once
#include "gpu/commands.hpp"

#include <bitset>
#include <string>

namespace ps5::gpu {
// RDNA 2 ISA reference 70648, MIMG, SOPP, VOP2 and EXP. Entry contract:
// perspective-interpolated normalized UV already in v[0:1], full EXEC.
// The caller must validate the descriptor contents, pixel modes and target:
// one mip of RGBA8Unorm, nearest clamp-to-edge sampler and RGBA8Unorm MRT0.
inline constexpr std::size_t max_pixel_words = 256;

struct PixelSample {
    static constexpr Word resource_sgpr = 0, sampler_sgpr = 8;
    static constexpr Word texture_slot = 0, sampler_slot = 0;
    static constexpr std::size_t offset = 0, wait_offset = 2;
};

// Scalar value IDs 0..3 are sampled RGBA. Every arithmetic instruction
// creates a fresh float32 value, even on a read/modify/write of one VGPR.
enum class PixelOp { multiply, add };
struct PixelMath {
    std::size_t offset;
    PixelOp op;
    Word input;
    Word literal_bits;
};
struct PixelExport {
    std::size_t offset;
    std::array<Word, 4> rgba;
};

class PixelProgram {
    std::vector<PixelMath> values;
    PixelExport output{};
    PixelProgram() = default;
    friend PixelProgram decode_pixel(std::span<const Word>);
public:
    static constexpr PixelSample sample{};
    std::span<const PixelMath> math() const { return values; }
    PixelExport mrt0() const { return output; }
};

inline PixelProgram decode_pixel(std::span<const Word> code) try {
    if (code.size() > max_pixel_words) throw Error{"pixel_word_limit", max_pixel_words};
    PixelProgram program;
    std::size_t cursor = 0;
    auto next = [&](std::size_t pc) {
        if (cursor == code.size()) throw Error{"truncated_shader", pc};
        return code[cursor++];
    };

    // IMAGE_SAMPLE, 2D, dmask xyzw, no modifiers. Require exact register
    // layout and a wait before the first possible use of v[2:5].
    if (next(0) != 0xf0800f08) throw Error{"unsupported_pixel_sample", 0};
    if (next(0) != 0x00400200) throw Error{"unsupported_pixel_binding", 0};
    const Word wait = next(2);
    if (wait != 0xbf8c3f70 && wait != 0xbf8c0000) throw Error{"missing_pixel_wait", 2};

    std::array<std::optional<Word>, 256> regs{};
    for (Word i = 0; i < 4; ++i) regs[2 + i] = i;
    for (;;) {
        const auto pc = cursor;
        const Word inst = next(pc);
        auto read = [&](Word reg) {
            if (!regs[reg]) throw Error{"unsupported_pixel_input", pc};
            return *regs[reg];
        };
        if (inst == 0xf800180f) { // EXP mrt0, EN=RGBA, DONE + VM, unpacked
            const Word channels = next(pc);
            program.output.offset = pc;
            for (unsigned i = 0; i < 4; ++i)
                program.output.rgba[i] = read((channels >> (8 * i)) & 255);
            break;
        }

        PixelOp op;
        switch (inst >> 25) {
        case 8: op = PixelOp::multiply; break; // V_MUL_F32_e32
        case 3: op = PixelOp::add; break;      // V_ADD_F32_e32
        default: throw Error{"unsupported_pixel_opcode", pc};
        }
        Word bits;
        switch (inst & 511) {
        case 240: bits = 0x3f000000; break; // inline 0.5
        case 242: bits = 0x3f800000; break; // inline 1.0
        case 255: bits = next(pc); break;
        default: throw Error{"unsupported_pixel_operand", pc};
        }
        // Only positive normal coefficients <= 1 and +0. Limit the
        // numeric domain without relying on host float conversions.
        if (bits > 0x3f800000 || (bits && bits < 0x00800000))
            throw Error{"unsupported_pixel_literal", pc};
        const Word input = read((inst >> 9) & 255);
        const Word dst = (inst >> 17) & 255;
        regs[dst] = Word(program.values.size()) + 4;
        program.values.push_back({pc, op, input, bits});
    }
    const auto end = cursor;
    if (next(end) != 0xbf810000) throw Error{"missing_pixel_end", end};
    for (; cursor < code.size(); ++cursor) {
        const Word w = code[cursor];
        if (w != 0 && w != 0xbf800000 && w != 0xbf9f0000)
            throw Error{"pixel_trailing_code", cursor};
    }
    return program;
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}

inline std::string emit_pixel(const PixelProgram& program) {
    // Only eliminate arithmetic unreachable from the export. Validate every
    // instruction before this pass and preserve the order of live operations.
    const auto math = program.math();
    const auto color = program.mrt0();
    std::bitset<max_pixel_words + 4> live;
    for (auto id : color.rgba) live.set(id);
    for (std::size_t i = math.size(); i-- > 0;)
        if (live.test(i + 4)) live.set(math[i].input);

    std::string source = R"(#include <metal_stdlib>
using namespace metal;
struct PixelInput { float4 position [[position]]; float2 uv [[user(uv0)]]; };
fragment float4 pixel_main(PixelInput in [[stage_in]],
                           texture2d<float> image [[texture(0)]],
                           sampler state [[sampler(0)]]) {
    float4 texel = image.sample(state, in.uv);
)";
    auto value = [](Word id) {
        if (id < 4) return std::string("texel.") + "rgba"[id];
        return "f" + std::to_string(id);
    };
    for (Word i = 0; i < math.size(); ++i) {
        if (!live.test(i + 4)) continue;
        const auto& inst = math[i];
        source += "    float " + value(i + 4) + " = as_type<float>(" +
                  std::to_string(inst.literal_bits) + "u)" +
                  (inst.op == PixelOp::multiply ? " * " : " + ") + value(inst.input) + ";\n";
    }
    const auto& ids = color.rgba;
    return source + "    return float4(" + value(ids[0]) + ", " + value(ids[1]) + ", " +
           value(ids[2]) + ", " + value(ids[3]) + ");\n}\n";
}
}
