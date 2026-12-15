#pragma once
#include "gpu/shader/float_graph.hpp"
#include "gpu/shader/modulation.hpp"

namespace ps5::gpu {
inline constexpr std::size_t color_words = 254;
inline constexpr std::size_t max_color_words = 512;
class ColorProgram;
namespace color_detail {
inline ColorProgram decode(std::span<const Word>, std::size_t*);
}

// One normalized alpha sample gates a fragment graph. The register file
// at export contains three saturated scalars packed RTZ with opaque alpha.
class ColorProgram {
    std::vector<FloatNode> graph;
    std::array<Word,3> outputs{};
    std::size_t rgba_at{}, phase_at{}, sample{};
    Word count{};
    ColorProgram() = default;
    friend ColorProgram color_detail::decode(std::span<const Word>, std::size_t*);

public:
    std::span<const FloatNode> nodes() const { return graph; }
    auto rgb() const { return outputs; }
    Word vgpr_count() const { return count; }
    std::size_t sample_offset() const { return sample; }
    static constexpr Word resource_sgpr() { return 0; }
    static constexpr Word sampler_sgpr() { return 8; }
    static constexpr Word m0_sgpr() { return 20; }
    static constexpr ModulationLoad parameters() { return {16,0,2,2}; }
    static constexpr Word pair_load = 0xf4241a88;
    static constexpr Word color_offset = 0x4e0;
    ModulationLoad color() const { return {12,color_offset,4,rgba_at}; }
    ModulationLoad phase() const { return {12,0x570,1,phase_at}; }

    // The audit checks each field independently. Full graph validation
    // supplies the instruction offsets from this particular program.
    static void validate_scale(float value) {
        if (!(value > 0 && std::isnormal(value)))
            throw Error{"invalid_color_scale", parameters().offset, 0, 0, "fragment"};
    }
    static void validate_phase(float value, std::size_t offset) {
        if (!std::isfinite(value))
            throw Error{"invalid_color_phase", offset, 0, 0, "fragment"};
    }
    static void validate_color(std::array<float,4> rgba, std::size_t offset) {
        for (float f : rgba)
            if (!std::isfinite(f)) throw Error{"invalid_color_vector", offset, 0, 0, "fragment"};
    }

    void validate_inputs(std::array<float,3> values, std::array<float,4> rgba,
                         std::array<float,2> max_abs_uv) const {
        for (unsigned i = 0; i < 2; ++i) {
            validate_scale(values[i]);
            if (!(max_abs_uv[i] >= 0 && max_abs_uv[i] <= 16))
                throw Error{"invalid_color_uv", sample, 0, 0, "fragment"};
        }
        validate_phase(values[2], phase_at);
        validate_color(rgba, rgba_at);
        graph_detail::validate(graph, values, max_abs_uv, rgba, "color_range");
    }
};

inline ColorProgram color_detail::decode(std::span<const Word> code, std::size_t* consumed) try {
    using enum FloatOp;
    if (code.size() > max_color_words) throw Error{"color_limit", max_color_words};
    std::size_t pc = 0, at = 0;
    auto take = [&] {
        if (pc == code.size()) throw Error{"truncated_shader", pc};
        return code[pc++];
    };
    auto expect = [&](Word value, const char* reason) {
        if (take() != value) throw Error{reason, pc-1};
    };
    ColorProgram result;
    auto node = [&](FloatOp op, Word a=0, Word b=0, Word c=0, Word bits=0) {
        result.graph.push_back({op,a,b,c,bits,at});
        return Word(result.graph.size());
    };
    auto literal = [&] {
        const auto bits = take();
        if (!std::isnormal(std::bit_cast<float>(bits)) && (bits & 0x7fffffff))
            throw Error{"invalid_color_literal", pc-1};
        return node(constant,0,0,0,bits);
    };

    // No ALU use before LGKM completion. Reserve s0:15 through the last
    // descriptor load. The vector replaces the already read pair V#.
    expect(0xbfa00003, "unsupported_prefetch");
    expect(0xbefc0314, "invalid_color_m0");
    at = pc;
    expect(ColorProgram::pair_load, "invalid_color_pair");
    expect(0xfa000000, "invalid_color_pair");
    std::array<Word,108> scalar{};
    scalar[106] = node(width);
    scalar[107] = node(height);
    Word saved{};
    while (!saved) {
        at = pc;
        const Word inst = take();
        if (inst == 0xf4280406 && !result.rgba_at) {
            expect(0xfa000000 | ColorProgram::color_offset, "invalid_color_load");
            result.rgba_at = at;
            for (Word i = 0; i < 4; ++i) scalar[16+i] = node(channel,0,0,0,i);
            continue;
        }
        const Word dst = (inst >> 16) & 127;
        if (dst < 20 || dst >= 106 || scalar[dst]) throw Error{"invalid_color_scratch", at};
        switch (inst & ~0x007f0000u) {
        case 0xbe8003ff: scalar[dst] = literal(); break;
        case 0xbe800b81: scalar[dst] = node(constant,0,0,0,0x80000000); break;
        case 0xbe80047e:
            if (!result.rgba_at || dst%2 || scalar[dst+1]) throw Error{"invalid_color_save", at};
            saved = dst;
            break;
        default: throw Error{"invalid_color_setup", at};
        }
    }
    expect(0xbefe0a7e, "missing_wqm");
    std::array<Word,32> regs{};
    constexpr Word pending = UINT32_MAX;
    auto dest = [&](Word reg) {
        if (reg >= regs.size()) throw Error{"color_vgpr_limit", at};
        result.count = std::max(result.count, reg+1);
        return reg;
    };
    auto read = [&](Word reg) {
        if (reg >= regs.size() || !regs[reg] || regs[reg] == pending)
            throw Error{"invalid_color_source", at};
        return regs[reg];
    };
    auto scalar_value = [&](Word id) {
        if (id < scalar.size() && scalar[id]) return scalar[id];
        if (id == 128) return node(constant);
        constexpr Word bits[]{0x3f000000,0xbf000000,0x3f800000,0xbf800000,0x40000000,0xc0000000};
        if (id >= 240 && id <= 245) return node(constant,0,0,0,bits[id-240]);
        throw Error{"invalid_color_operand", at};
    };
    auto source = [&](Word id) {
        if (id == 255) return literal();
        return id >= 256 ? read(id-256) : scalar_value(id);
    };

    at = pc;
    const Word xy = dest((take() >> 18) & 255);
    dest(xy+1);
    if (xy < 2 || code[at] != (0xc8000000 | (xy << 18)))
        throw Error{"invalid_color_interpolation", at};
    expect(0xc8000100 | ((xy+1) << 18), "invalid_color_interpolation");
    regs[xy] = regs[xy+1] = pending;
    expect(0xbf8cc07f, "missing_color_load_wait");
    Word predicate{}, sampled{}, sample_reg{};
    bool interpolated = false;
    while (true) {
        at = pc;
        const Word inst = take();
        if (inst == (0xc8010001 | (xy << 18)) && !interpolated) {
            regs[xy] = node(u);
            at = pc;
            expect(0xc8010101 | ((xy+1) << 18), "invalid_color_interpolation");
            regs[xy+1] = node(v);
            interpolated = true;
            continue;
        }
        if (inst == 0xf0800808 && !result.sample) {
            const Word args = take();
            if ((args & 0xffff00ff) != (0x00400000 | xy) || !interpolated)
                throw Error{"invalid_color_image", at};
            result.sample = at;
            sample_reg = dest((args >> 8) & 255);
            sampled = node(sampled_alpha,read(xy),read(xy+1));
            regs[sample_reg] = pending;
            continue;
        }
        if (inst == 0xbf8c3f70 && sampled) {
            regs[sample_reg] = std::exchange(sampled,0);
            // The compare consumes loaded alpha and replaces both VCC
            // halves. A pending scalar write to VCC_LO invalidates a mask.
            at = pc;
            expect(0x7c0200f0 | (sample_reg << 9), "invalid_color_compare");
            predicate = node(less,scalar_value(240),read(sample_reg));
            scalar[106] = scalar[107] = 0;
            continue;
        }
        if (inst == 0xf4201a86 && !result.phase_at && predicate) {
            expect(0xfa000570, "invalid_color_phase");
            expect(0xbf8cc07f, "missing_color_load_wait");
            result.phase_at = at;
            predicate = 0;
            scalar[106] = node(phase);
            continue;
        }
        const Word src = inst & 511, second = (inst >> 9) & 255;
        if ((inst & 0xfffe0000) == 0x7c080000 && result.phase_at && src >= 256) {
            predicate = node(greater, read(src-256), read(second));
            scalar[106] = 0;
            continue;
        }
        const Word op = inst >> 25;
        if (op == 47) {
            if (!result.phase_at || src < 256) throw Error{"invalid_color_pack", at};
            const Word rg = dest((inst >> 17) & 255);
            result.outputs[0] = read(src-256);
            result.outputs[1] = read(second);
            regs[rg] = 0;
            at = pc;
            const Word pack = take(), ba = dest(pack & 255);
            if ((pack >> 8) != 0xd52f00 || ba == rg) throw Error{"invalid_color_pack", at};
            const Word args = take();
            if ((args & ~255u) != 0x1e500) throw Error{"invalid_color_alpha", pc-1};
            result.outputs[2] = read(args & 255);
            expect(0xbefe0400 | saved, "missing_exec_restore");
            expect(0xf8001c0f, "invalid_color_export");
            expect(rg | (ba << 8), "invalid_color_export");
            expect(0xbf810000, "missing_color_end");
            break;
        }

        const bool extended = (inst >> 16) == 0xd541;
        const Word dst = dest(extended ? inst & 255 : (inst >> 17) & 255);
        if (regs[dst] == pending || (!interpolated && dst == 1) ||
            (!result.sample && (dst == xy || dst == xy+1)))
            throw Error{"color_clobber", at};
        Word value;
        if (extended) {
            const Word args = take();
            const Word a = args & 511, b = (args >> 9) & 511, c = (args >> 18) & 511;
            if ((inst & 0x7d00) || (args & 0x78000000) || b < 256 || c == 255)
                throw Error{"invalid_color_mad", at};
            const auto x = source(a);
            auto y = read(b-256), z = source(c);
            if (inst & 0x200) y = node(absolute,y);
            if (args >> 31) z = node(negative,z);
            value = node(mad,x,y,z);
            if (inst & 0x8000) value = node(saturate,value);
        } else if (op == 63) {
            if (second == 0x22 && src == 249) {
                const auto ext = take();
                if (ext >> 8 != 0x1606) throw Error{"invalid_color_sdwa", pc-1};
                value = node(ceil,node(negative,read(ext & 255)));
            } else {
                if (src < 256 || (second != 0x20 && second != 0x22 && second != 0x24))
                    throw Error{"invalid_color_unary", at};
                value = node(second == 0x20 ? fraction : second == 0x22 ? ceil : floor, read(src-256));
            }
        } else if (src == 249) {
            const Word ext = take(), lo = ext & 255;
            if (op == 15 && ext == 0x868606f0 && second >= 16 && second <= 18) {
                value = node(minimum, scalar_value(240), scalar[second]);
            } else if (op == 1 && ext >> 8 == 0x868606) {
                if (!predicate) throw Error{"missing_color_compare", at};
                // Reading VCC leaves room for only one distinct SGPR.
                if (lo < 108 && second < 108 && lo != second)
                    throw Error{"color_scalar_limit", at};
                const Word no = scalar_value(lo), yes = scalar_value(second);
                value = node(select,predicate,no,yes);
            } else if (op == 3 && ext == 0x268606f1) {
                const Word x = scalar_value(241);
                value = node(add,x,node(absolute,read(second)));
            } else if (op == 8 && ext >> 8 == 0x068626) {
                value = node(saturate,node(multiply,scalar_value(lo),read(second)));
            } else throw Error{"invalid_color_sdwa", pc-1};
        } else {
            if (src == 255 && op != 3 && op != 8) throw Error{"invalid_color_literal", at};
            const Word x = source(src), y = read(second);
            switch (op) {
            case 3: value = node(add,x,y); break;
            case 4: value = node(subtract,x,y); break;
            case 8: value = node(multiply,x,y); break;
            case 16: value = node(maximum,x,y); break;
            case 31: value = node(mad,x,y,read(dst)); break;
            case 32: value = node(mad,x,literal(),y); break;
            case 33: value = node(mad,x,y,literal()); break;
            case 43: value = node(fmac,x,y,read(dst)); break;
            default: throw Error{"unsupported_color_operation", at};
            }
        }
        regs[dst] = value;
    }

    std::vector<bool> live(result.graph.size()+1);
    for (auto id : result.outputs) {
        if (result.graph[id-1].op != saturate) throw Error{"unbounded_color_export", at};
        live[id] = true;
    }
    Word channels = 0;
    for (auto id = result.graph.size(); id; --id) {
        const auto& n = result.graph[id-1];
        if (live[id]) {
            live[n.a] = live[n.b] = live[n.c] = true;
            if (n.op == channel) channels |= 1u << n.bits;
        } else if (n.op == width || n.op == height || n.op == phase || n.op == sampled_alpha)
            throw Error{"missing_color_input", n.offset};
    }
    if ((channels & 7) != 7) throw Error{"missing_color_input", result.rgba_at};
    if (consumed) *consumed = pc;
    else if (pc != code.size()) throw Error{"color_trailing_code", pc};
    return result;
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}

inline ColorProgram decode_color_program(std::span<const Word> code) {
    return color_detail::decode(code,nullptr);
}
inline std::size_t color_extent(std::span<const Word> entry) {
    std::size_t consumed{};
    color_detail::decode(entry,&consumed);
    return consumed;
}
}
