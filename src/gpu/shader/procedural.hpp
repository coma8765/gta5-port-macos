#pragma once
#include "gpu/shader/modulation.hpp"

#include <bit>
#include <cmath>
#include <utility>

namespace ps5::gpu {
inline constexpr std::size_t procedural_words = 402;
inline constexpr std::size_t max_procedural_words = 512;

// GFX1010 wave64 straight-line UV arithmetic. References are one-based,
// zero denotes an absent argument. Only greater produces a predicate, and
// only select may consume one. Each definition keeps its guest word offset.
enum class ProceduralOp {
    u, v, width, height, phase, constant, reciprocal, negative, absolute,
    add, subtract, multiply, maximum, mad, ceil, floor, fraction, greater, select
};

struct ProceduralNode {
    ProceduralOp op;
    Word a, b, c, bits;
    std::size_t offset;
};

class ProceduralProgram;
namespace procedural_detail {
inline ProceduralProgram decode(std::span<const Word>, std::size_t* consumed);
}

class ProceduralProgram {
    std::vector<ProceduralNode> graph;
    std::array<Word,2> coordinate{};
    std::size_t sample{};
    Word count{};
    ProceduralProgram() = default;
    friend ProceduralProgram procedural_detail::decode(std::span<const Word>, std::size_t*);

public:
    std::span<const ProceduralNode> nodes() const { return graph; }
    auto uv() const { return coordinate; }
    std::size_t sample_offset() const { return sample; }
    Word vgpr_count() const { return count; }
    static constexpr Word resource_sgpr() { return 0; }
    static constexpr Word sampler_sgpr() { return 8; }
    static constexpr Word m0_sgpr() { return 20; }
    static constexpr ModulationLoad parameters() { return {16,0,2,2}; }
    static constexpr ModulationLoad phase() { return {12,0x570,1,4}; }

    static void validate_divisor(float value) {
        if (!std::isnormal(value) || value <= 0 || !std::isnormal(1.0f / value))
            throw Error{"invalid_procedural_divisor", parameters().offset, 0, 0, "fragment"};
    }

    static void validate_phase(float value) {
        if (!std::isfinite(value))
            throw Error{"invalid_procedural_phase", phase().offset, 0, 0, "fragment"};
    }

    // Preflight the actual constants and per-axis absolute varying bounds.
    // Reciprocal operands are restricted to the loaded divisors. Propagate
    // magnitude bounds through the graph, including both conditional paths,
    // leaving exponent headroom for binary32 rounding and intermediate MUL.
    void validate_inputs(std::array<float,3> parameters, std::array<float,2> max_abs_uv) const {
        using enum ProceduralOp;
        for (unsigned i = 0; i < 2; ++i) {
            validate_divisor(parameters[i]);
            if (!(max_abs_uv[i] >= 0 && max_abs_uv[i] <= 16))
                throw Error{"invalid_procedural_uv", sample, 0, 0, "fragment"};
        }
        validate_phase(parameters[2]);
        struct Range { double lo, hi; };
        auto exact = [](double x) { return Range{x,x}; };
        auto negate = [](Range x) { return Range{-x.hi,-x.lo}; };
        auto product = [](Range x, Range y, bool square) {
            auto ends = std::minmax({x.lo*y.lo,x.lo*y.hi,x.hi*y.lo,x.hi*y.hi});
            if (square && x.lo <= 0 && x.hi >= 0) ends.first = 0;
            return Range{ends.first, ends.second};
        };
        // Rounding a finite binary32 operation is monotonic in its exact
        // result. Include zero when a subnormal could be flushed.
        auto rounded = [](Range x, std::size_t offset) {
            if (!(x.lo >= -0x1p120 && x.hi <= 0x1p120))
                throw Error{"procedural_range", offset, 0, 0, "fragment"};
            const float lo = float(x.lo), hi = float(x.hi);
            return Range{lo > 0 && !std::isnormal(lo) ? 0 : lo,
                         hi < 0 && !std::isnormal(hi) ? 0 : hi};
        };
        std::vector<Range> bounds{{0,0}};
        for (const auto& n : graph) {
            const auto x = bounds[n.a], y = bounds[n.b], z = bounds[n.c];
            Range r{};
            switch (n.op) {
            case u: case v: {
                const double limit = max_abs_uv[n.op == v];
                r = {-limit, limit};
                break;
            }
            case width: case height: r = exact(parameters[n.op == height]); break;
            case phase: r = exact(parameters[2]); break;
            case constant: r = exact(std::bit_cast<float>(n.bits)); break;
            case reciprocal: {
                const float inv = 1.0f / float(x.lo);
                r = {std::nextafter(inv,0.0f), std::nextafter(inv,INFINITY)};
                break;
            }
            case negative: r = negate(x); break;
            case absolute:
                r = x.lo >= 0 ? x : x.hi <= 0 ? negate(x) : Range{0,std::max(-x.lo,x.hi)};
                break;
            case add: r = {x.lo+y.lo, x.hi+y.hi}; break;
            case subtract: r = {x.lo-y.hi, x.hi-y.lo}; break;
            case multiply: r = product(x,y,n.a==n.b); break;
            case mad: {
                auto m = rounded(product(x,y,n.a==n.b), n.offset);
                r = {m.lo+z.lo, m.hi+z.hi};
                break;
            }
            case maximum: r = {std::max(x.lo,y.lo), std::max(x.hi,y.hi)}; break;
            case select: r = {std::min(y.lo,z.lo), std::max(y.hi,z.hi)}; break;
            case ceil: r = {std::ceil(x.lo),std::ceil(x.hi)}; break;
            case floor: r = {std::floor(x.lo),std::floor(x.hi)}; break;
            case fraction: case greater: r = {0,1}; break;
            }
            bounds.push_back(rounded(r, n.offset));
        }
    }
};

inline ProceduralProgram procedural_detail::decode(std::span<const Word> code,
                                                    std::size_t* consumed) try {
    using enum ProceduralOp;
    if (code.size() > max_procedural_words)
        throw Error{"procedural_limit", max_procedural_words};
    std::size_t pc = 0;
    auto take = [&] {
        if (pc >= code.size()) throw Error{"truncated_shader", pc};
        return code[pc++];
    };
    auto expect = [&](Word value, const char* reason) {
        if (take() != value) throw Error{reason, pc-1};
    };

    // Fixed user-data ABI. Read M0 and both descriptors before reusing
    // their SGPRs. Neither pending load nor saved EXEC may be clobbered.
    expect(0xbfa00003, "unsupported_prefetch");
    expect(0xbefc0314, "invalid_procedural_m0");
    const Word load = take(), pair = (load >> 6) & 127;
    if ((load & ~0x1fc0u) != 0xf4240008 || pair < 16 || pair > 104 || pair%2)
        throw Error{"invalid_procedural_pair", 2};
    expect(0xfa000000, "invalid_procedural_pair");
    expect(0xf4201a86, "invalid_procedural_phase");
    expect(0xfa000570, "invalid_procedural_phase");

    std::array<bool,106> occupied{};
    occupied[pair] = occupied[pair+1] = true;
    auto scratch = [&](Word encoding, Word width) {
        const auto inst = take(), reg = (inst >> 16) & 127;
        if ((inst & ~0x007f0000u) != encoding || reg < 12 || reg+width > 106 || reg%width)
            throw Error{"invalid_procedural_sgpr", pc-1};
        for (Word i = reg; i < reg+width; ++i)
            if (std::exchange(occupied[i],true)) throw Error{"procedural_sgpr_alias", pc-1};
        return reg;
    };
    const Word sign = scratch(0xbe800b81, 1); // S_BREV_B32 of 1
    const Word factor = scratch(0xbe8003ff, 1);
    const Word literal = take();
    const Word saved = scratch(0xbe80047e, 2);
    expect(0xbefe0a7e, "missing_wqm");

    ProceduralProgram result;
    std::size_t at = 0;
    auto node = [&](ProceduralOp op, Word a=0, Word b=0, Word c=0, Word bits=0) {
        result.graph.push_back({op,a,b,c,bits,at});
        return Word(result.graph.size());
    };
    auto number = [&](Word bits, std::size_t origin) {
        const auto f = std::bit_cast<float>(bits);
        if (!std::isnormal(f) && (bits & 0x7fffffff))
            throw Error{"invalid_procedural_literal", origin};
        return node(constant,0,0,0,bits);
    };
    std::array<Word,107> scalar{};
    at = 2;
    scalar[pair] = node(width);
    scalar[pair+1] = node(height);
    at = 4;
    scalar[106] = node(phase);
    at = 6;
    scalar[sign] = number(0x80000000, at);
    at = 7;
    scalar[factor] = number(literal, 8);

    std::array<Word,32> regs{};
    std::array<Word,2> partial{};
    constexpr Word pending = UINT32_MAX;
    auto dest = [&](Word id) {
        if (id >= regs.size()) throw Error{"procedural_vgpr_limit", at};
        result.count = std::max(result.count, id+1);
        return id;
    };
    auto read = [&](Word id) {
        if (id >= regs.size() || !regs[id] || regs[id] == pending)
            throw Error{"invalid_procedural_source", at};
        return regs[id];
    };
    auto interp = [&](bool finish) {
        at = pc;
        const Word inst = take(), channel = (inst >> 8) & 1;
        if ((inst & 0xfc03feff) != (finish ? 0xc8010001u : 0xc8000000u))
            throw Error{"invalid_procedural_interpolation", at};
        const Word id = dest((inst >> 18) & 255);
        if (!finish) {
            if (id < 2 || regs[id] || partial[channel])
                throw Error{"invalid_procedural_interpolation", at};
            partial[channel] = id;
            regs[id] = pending;
        } else {
            if (partial[channel] != id || regs[id] != pending || regs[1])
                throw Error{"invalid_procedural_interpolation", at};
            regs[id] = node(channel ? v : u);
            partial[channel] = 0;
        }
    };
    interp(false);
    interp(false);
    expect(0xbf8cc07f, "missing_procedural_load_wait");

    Word predicate{};
    auto source = [&](Word index) -> Word {
        if (index >= 256) return read(index-256);
        if (index < scalar.size() && scalar[index]) return scalar[index];
        switch (index) {
        case 128: return number(0, at);
        case 240: return number(0x3f000000, at);
        case 241: return number(0xbf000000, at);
        case 242: return number(0x3f800000, at);
        case 243: return number(0xbf800000, at);
        case 244: return number(0x40000000, at);
        default: throw Error{"invalid_procedural_operand", at};
        }
    };
    auto immediate = [&] {
        const Word bits = take();
        return number(bits, pc-1);
    };
    while (true) {
        at = pc;
        if (pc < code.size() && (code[pc] >> 26) == 0x32) {
            interp(true);
            continue;
        }
        const auto inst = take();
        if (inst == 0xf0800708) break;
        const Word src = inst & 511, second = (inst >> 9) & 255;
        if ((inst & 0xfffe0000) == 0x7c080000 && src >= 256) {
            // V_CMP_GT_F32 replaces both halves of VCC. A later scalar
            // use of the phase value in VCC_LO would read mask bits.
            predicate = node(greater, read(src-256), read(second));
            scalar[106] = 0;
            continue;
        }

        const bool extended = (inst & 0xffffff00) == 0xd5410000;
        const Word dst = dest(extended ? inst & 255 : (inst >> 17) & 255);
        if (regs[dst] == pending || (dst == 1 && (partial[0] || partial[1])))
            throw Error{"procedural_interpolation_clobber", at};
        Word value;
        if (extended) {
            const Word args = take();
            if (args & 0x78000000) throw Error{"invalid_procedural_modifiers", pc-1};
            const Word a = args & 511, b = (args >> 9) & 511, c = (args >> 18) & 511;
            if (a < 107 && b < 107 && c < 107 && a != b && a != c && b != c)
                throw Error{"procedural_scalar_limit", at};
            const auto x = source(a), y = source(b);
            auto z = source(c);
            if (args >> 31) z = node(negative,z);
            value = node(mad,x,y,z);
        } else if (inst >> 25 == 0x3f) {
            const Word op = (inst >> 9) & 255;
            if (op == 0x2a && (src == pair || src == pair+1))
                value = node(reciprocal,source(src));
            else if (op == 0x22 && src == 249) {
                const Word extension = take();
                if (extension >> 8 != 0x1606) throw Error{"invalid_procedural_sdwa", pc-1};
                value = node(ceil,node(negative,read(extension & 255)));
            } else {
                if (src < 256 || (op != 0x20 && op != 0x22 && op != 0x24))
                    throw Error{"unsupported_procedural_unary", at};
                value = node(op == 0x20 ? fraction : op == 0x22 ? ceil : floor, read(src-256));
            }
        } else if (src == 249) {
            const Word extension = take();
            if (inst >> 25 == 3 && extension == 0x268606f1) {
                value = node(add,source(241),node(absolute,read(second)));
            } else if (inst >> 25 == 1 && extension >> 8 == 0x868606) {
                if (!predicate) throw Error{"missing_procedural_compare", at};
                const Word lo = extension & 255;
                if (!((lo == sign && second == 243) || (lo == 243 && second == sign) ||
                      (lo == 128 && second == 242) || (lo == 242 && second == 128)))
                    throw Error{"invalid_procedural_select", at};
                const Word no = source(lo), yes = source(second);
                value = node(select,predicate,no,yes);
            } else throw Error{"invalid_procedural_sdwa", pc-1};
        } else {
            const Word op = inst >> 25;
            if (src == 255 && op != 3 && op != 8)
                throw Error{"invalid_procedural_literal", at};
            const auto x = src == 255 ? immediate() : source(src);
            const auto y = read(second);
            switch (op) {
            case 3: value = node(add,x,y); break;
            case 4: value = node(subtract,x,y); break;
            case 8: value = node(multiply,x,y); break;
            case 16: value = node(maximum,x,y); break;
            case 31: value = node(mad,x,y,read(dst)); break;
            case 32: value = node(mad,x,immediate(),y); break; // MADMK
            case 33: value = node(mad,x,y,immediate()); break; // MADAK
            default: throw Error{"unsupported_procedural_operation", at};
            }
        }
        regs[dst] = value;
    }

    // Non-NSA IMAGE_SAMPLE, RGB only. Read both UVs before overwriting
    // the destination range. Packing is the sole use of the sample result.
    if (partial[0] || partial[1]) throw Error{"incomplete_procedural_interpolation", at};
    result.sample = at;
    const Word args = take(), first = (args >> 8) & 255, xy = args & 255;
    if (args >> 16 != 0x40) throw Error{"invalid_procedural_image", at};
    result.coordinate = {read(xy),read(xy+1)};
    dest(first+2);
    // Follow only definitions reaching the two actual address operands.
    // An otherwise valid but disconnected input is outside this profile.
    std::vector<bool> live(result.graph.size()+1);
    for (auto id : result.coordinate) live[id] = true;
    for (auto id = result.graph.size(); id; --id) {
        const auto& n = result.graph[id-1];
        if (live[id]) {
            live[n.a] = live[n.b] = live[n.c] = true;
        } else if (n.op == u || n.op == v || n.op == width || n.op == height || n.op == phase) {
            throw Error{"missing_procedural_input", at};
        }
    }
    expect(0xbf8c3f70, "missing_procedural_sample_wait");
    at = pc;
    const Word pack = take(), rg = dest((pack >> 17) & 255);
    if ((pack & 0xfe01ffff) != (0x5e000100 | first | ((first+1) << 9)) || rg == first+2)
        throw Error{"invalid_procedural_pack", at};
    at = pc;
    const Word alpha = take(), ba = dest(alpha & 255);
    if (alpha >> 8 != 0xd52f00 || ba == rg)
        throw Error{"invalid_procedural_pack", at};
    expect(0x1e500 | (first+2), "invalid_procedural_alpha");
    expect(0xbefe0400 | saved, "missing_exec_restore");
    expect(0xf8001c0f, "invalid_procedural_export");
    expect(rg | (ba << 8), "invalid_procedural_export");
    expect(0xbf810000, "missing_procedural_end");
    if (consumed) *consumed = pc;
    else if (pc != code.size()) throw Error{"procedural_trailing_code", pc};
    return result;
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}

inline ProceduralProgram decode_procedural(std::span<const Word> code) {
    return procedural_detail::decode(code, nullptr);
}

// Registered allocations can include padding and other programs. The same
// decoder must reach the packed export and END at instruction boundaries.
// An END bit pattern in an immediate operand cannot terminate this walk.
inline std::size_t procedural_extent(std::span<const Word> entry) {
    std::size_t consumed{};
    procedural_detail::decode(entry, &consumed);
    return consumed;
}
}
