#pragma once
#include "gpu/commands.hpp"
#include "indexed_variant.hpp"
#include <map>

namespace ps5::gpu::indexed_fragment {
// Intern expressions for structural comparison independent of VGPR
// allocation and scheduling. Zero denotes an unavailable register.
class Decoder {
    using Id = Word;
    enum Op : Word {
        literal, control, mask, input, partial, sample, add, sub, mul, maximum,
        mad, fused, median, saturate, reciprocal, sine, root, log_abs, exponent,
        ne, ge, gt, select, pack
    };
    std::map<std::array<Word,4>, Id> nodes;
    Id expr(Op op, Id a, Id b = 0, Id c = 0) {
        // Only multiplication may exchange operands in the supported schedules.
        if (op == mul && a > b) std::swap(a,b);
        return nodes.try_emplace(std::array<Word,4>{op,a,b,c}, Id(nodes.size()+1)).first->second;
    }
    Id constant(Word bits) { return expr(literal,bits); }
    std::span<const Word> code;
    size_t pc{}, start{};
    std::array<Id,16> v{};
    std::array<Id,108> s{};
    static constexpr Word vcc = 106;
    bool scalar_ready{}, sampled{}, texture_ready{};
    Word interpolated{}, started{}, sample_dst{}, sample_width{};
    IndexedVariant variant{};
    bool masked() const { return variant != IndexedVariant::modulation; }
    void require(bool ok) const {
        if (!ok) throw Error{"unsupported_indexed_fragment", start};
    }
    Word next() {
        if (pc == code.size()) throw Error{"truncated_indexed_fragment",pc};
        return code[pc++];
    }
    void expect(Word op) {
        start = pc;
        require(next() == op);
    }
    Id read(Word src) {
        if (src == 255) return constant(next());
        if (src == 128) return constant(0);
        if (src == 240) return constant(0x3f000000);
        if (src == 242) return constant(0x3f800000);
        if (src == 245) return constant(0xc0000000);
        if (src < s.size()) {
            require(scalar_ready && s[src]);
            return s[src];
        }
        require(src >= 256 && src-256 < v.size() && v[src-256]);
        return v[src-256];
    }

    // S_BUFFER_LOAD uses a byte offset into the controls (s12) or
    // additional mask parameters (s16). Track individual consumed lanes.
    void load(Word dst, Word base, Word offset, Word count) {
        const Word width = count == 8 ? 3 : count == 4 ? 2 : 0;
        expect(0xf4200000 | (width<<18) | (dst<<6) | (base>>1));
        expect(0xfa000000 | offset);
        for (Word i = 0; i < count; ++i)
            s[dst+i] = expr(base == 12 ? control : mask, offset/4+i);
        scalar_ready = false;
    }
    void bindings() {
        expect(0xbfa00003);
        start = pc;
        const Word m0 = next();
        if (m0 == 0xbefc0310) {
            variant = IndexedVariant::modulation;
            load(16,12,0,4);
        } else {
            require(m0 == 0xbefc0314 && code.size()-pc >= 2);
            // The load schedule selects a candidate. Its entire dataflow
            // must agree with the corresponding output equations below.
            switch (code[pc+1]) {
            case 0xfa000008:
                variant = IndexedVariant::coverage;
                load(20,16,8,4);
                break;
            case 0xfa000010:
                variant = IndexedVariant::tint;
                load(20,16,16,8);
                load(vcc,16,48,1);
                break;
            case 0xfa000020:
                variant = IndexedVariant::gradient;
                load(20,16,32,8);
                load(28,16,80,8);
                break;
            default: throw Error{"unsupported_indexed_mask_load",pc+1};
            }
            load(variant == IndexedVariant::tint ? vcc+1 : vcc,12,16,1);
        }
        expect(masked() ? 0xbe90047e : 0xbe8c047e);
        expect(0xbefe0a7e);
    }

    void destination(Word dst) const {
        require(dst < v.size());
        if (sampled && !texture_ready) require(dst < sample_dst || dst >= sample_dst+sample_width);
    }
    void interpolate(Word op) {
        const Word dst = (op>>18)&255, lane = (op>>8)&255, phase = (op>>16)&3;
        destination(dst);
        require(lane < 8 && phase <= 1 && (op&255) == phase);
        const Word bit = 1u<<lane;
        if (!phase) {
            require(!(started&bit) && !v[0]);
            started |= bit;
            v[dst] = expr(partial,lane);
        } else {
            require(!(interpolated&bit) && !v[1] && v[dst] == expr(partial,lane));
            interpolated |= bit;
            v[dst] = expr(input,lane);
        }
    }
    Id uv(Word lane) { return expr(mul,expr(input,4+lane),expr(input,6+lane)); }
    void image(Word op) {
        const Word n = !masked() ? 4 : variant == IndexedVariant::gradient ? 3 : 1;
        require(!sampled && op == (0xf0800008 | (((1u<<n)-1)<<8)));
        const Word fields = next(), coord = fields&255, dst = (fields>>8)&255;
        require((fields>>16) == 0x40 && coord+1 < v.size() && dst+n <= v.size());
        require(v[coord] == uv(0) && v[coord+1] == uv(1));
        for (Word i = 0; i < n; ++i) v[dst+i] = 0;
        sampled = true;
        sample_dst = dst;
        sample_width = n;
    }
    void compare(Word op) {
        const Word kind = (op>>17)&255, rhs = (op>>9)&255;
        if ((op&511) == 255) {
            require(kind == 4);
            s[vcc] = expr(gt,constant(next()),read(256+rhs));
            return;
        }
        require((op&511) == 249);
        const Word ext = next(), lhs = ext&255;
        if (kind == 13) {
            require((ext>>8) == 0x868600);
            s[vcc] = expr(ne,read(lhs),read(rhs));
        } else {
            require((kind == 4 || kind == 6) && (ext&0xffff8000) == 0x06868000);
            const Word dst = (ext>>8)&127;
            require(dst == 0 || dst == 2);
            s[dst] = expr(kind == 4 ? gt : ge,read(lhs),read(256+rhs));
        }
    }

    void alu(Word op) {
        if ((op>>24) == 0xd5) {
            const Word dst = op&255, fields = next();
            destination(dst);
            require(!(fields>>27) && !(op&0x7f00));
            const Id a = read(fields&511), b = read((fields>>9)&511), c = read(fields>>18);
            Id result;
            switch (op>>16) {
            case 0xd501: result = expr(select,c,b,a); break;
            case 0xd541: result = expr(mad,a,b,c); break;
            case 0xd54b: result = expr(fused,a,b,c); break;
            case 0xd557: result = expr(median,a,b,c); break;
            default: throw Error{"unsupported_indexed_vop3",start};
            }
            v[dst] = op&0x8000 ? expr(saturate,result) : result;
            return;
        }
        const Word dst = (op>>17)&255, src = op&511, rhs = (op>>9)&255;
        destination(dst);
        if (op>>25 == 63) {
            if (rhs == 39 && src == 249) {
                const Word ext = next();
                require(ext>>8 == 0x002606);
                v[dst] = expr(log_abs,read(256+(ext&255)));
                return;
            }
            const Id a = read(src);
            switch (rhs) {
            case 1: v[dst] = a; break;
            case 37: v[dst] = expr(exponent,a); break;
            case 42: v[dst] = expr(reciprocal,a); break;
            case 51: v[dst] = expr(root,a); break;
            case 53: v[dst] = expr(sine,a); break;
            default: throw Error{"unsupported_indexed_vop1",start};
            }
            return;
        }
        const Word ext = src == 249 ? next() : 0;
        if (src == 249) require((ext&0x7f7fdf00) == 0x06060600);
        const Id a = read(src == 249 ? (ext&255) + (ext&0x800000 ? 0 : 256) : src);
        const Id b = read(rhs + (ext&0x80000000 ? 0 : 256));
        Id result;
        switch (op>>25) {
        case 1: result = expr(select,read(vcc),b,a); break;
        case 3: result = expr(add,a,b); break;
        case 4: result = expr(sub,a,b); break;
        case 8: result = expr(mul,a,b); break;
        case 16: result = expr(maximum,a,b); break;
        case 31: result = expr(mad,a,b,read(256+dst)); break;
        case 32: result = expr(mad,a,constant(next()),b); break;
        case 33: result = expr(mad,a,b,constant(next())); break;
        case 47: result = expr(pack,a,b); break;
        default: throw Error{"unsupported_indexed_vop2",start};
        }
        v[dst] = ext&0x2000 ? expr(saturate,result) : result;
    }

    void instruction(bool body) {
        start = pc;
        const Word op = next();
        if (op == 0xbeea03ff) s[vcc] = constant(next());
        else if (op>>25 == 62) compare(op);
        else if (!body && op == 0xbf8cc07f) {
            require(!scalar_ready);
            scalar_ready = true;
        } else if (!body && op == 0xbf8c3f70) {
            require(sampled && !texture_ready);
            for (Word i = 0; i < sample_width; ++i) {
                require(!v[sample_dst+i]);
                v[sample_dst+i] = expr(sample,i);
            }
            texture_ready = true;
        } else if (!body && op>>26 == 0x32) interpolate(op);
        else if (!body && op>>24 == 0xf0) image(op);
        else alu(op);
    }

    // Forward VCCZ blocks only. Merge both paths at the exact target,
    // including clobbered temporaries. No path may read an undefined value.
    void branch(Word length, Id condition) {
        expect(0xbf860000 | length);
        require(read(vcc) == condition);
        const auto saved = v;
        const auto scalars = s;
        const size_t end = pc+length;
        while (pc < end) instruction(true);
        require(pc == end);
        for (size_t i = 0; i < v.size(); ++i)
            if (v[i] != saved[i])
                v[i] = saved[i] && v[i] ? expr(select,condition,v[i],saved[i]) : 0;
        for (size_t i = 0; i < s.size(); ++i)
            if (s[i] != scalars[i]) s[i] = 0;
    }

    using Color = std::array<Id,4>;
    Color base_color() {
        Color color{};
        const Id zero = constant(0), one = constant(0x3f800000), half = constant(0x3f000000);
        auto param = [&](Word lane) { return expr(mask,lane); };
        const Id red = expr(sample,0);
        if (!masked()) {
            for (Word i = 0; i < 4; ++i)
                color[i] = expr(mul,expr(sample,i),expr(input,i));
            color[3] = expr(mad,expr(control,2),expr(mad,constant(0xc0000000),color[3],one),color[3]);
        } else if (variant == IndexedVariant::gradient) {
            const Id phase = expr(mad,constant(0x40c90fdb),uv(0),constant(0x4096cbe4));
            const Id turns = expr(mul,constant(0x3e22f983),phase);
            const Id wave = expr(fused,expr(sine,turns),half,half);
            const Id floor = expr(maximum,constant(0x358637bd),wave);
            const Id power = expr(exponent,expr(mul,param(24),expr(log_abs,floor)));
            const Id weight = expr(mad,expr(sub,one,param(25)),power,param(25));
            const Id alpha = expr(mul,expr(maximum,red,expr(sample,1)),weight);
            color[3] = expr(mul,expr(input,3),expr(saturate,alpha));
            for (Word i = 0; i < 3; ++i) {
                const Id base = param(12+i);
                const Id first = expr(mad,expr(sample,2),expr(sub,param(8+i),base),base);
                const Id tint = expr(mad,expr(sub,param(20+i),first),red,first);
                color[i] = expr(mul,expr(input,i),expr(maximum,zero,tint));
            }
        } else {
            const bool tinted = variant == IndexedVariant::tint;
            const Word p = tinted ? 10 : 2;
            const Id mid = expr(mad,half,expr(sub,param(p+1),param(p+2)),param(p+2));
            const Id lo = expr(sub,param(p),mid);
            const Id denom = expr(add,expr(add,param(p),mid),lo);
            Id alpha = expr(mul,expr(reciprocal,denom),expr(add,red,lo));
            if (tinted) alpha = expr(median,one,alpha,zero);
            else {
                alpha = expr(select,expr(ge,param(p+3),uv(1)),red,expr(saturate,alpha));
                alpha = expr(maximum,zero,alpha);
            }
            color[3] = expr(mul,expr(input,3),expr(saturate,alpha));
            for (Word i = 0; i < 3; ++i) {
                color[i] = expr(input,i);
                if (tinted) color[i] = expr(mul,color[i],expr(maximum,zero,param(4+i)));
            }
        }
        return color;
    }

    // The renderer requires control[4] == 0. Also verify the alternative
    // desaturation path so a changed branch cannot silently pass validation.
    void effect(Color& color, Id enabled) {
        const Id strength = constant(0x3f4ccccd);
        Id luma = expr(mul,constant(0x3e99999a),color[0]);
        luma = expr(mad,color[1],constant(0x3f170a3d),luma);
        luma = expr(mad,color[2],constant(0x3de147ae),luma);
        Id distance = 0;
        Color mixed{}, delta{};
        for (Word i = 0; i < 3; ++i) {
            mixed[i] = expr(mad,expr(sub,luma,color[i]),strength,color[i]);
            delta[i] = expr(sub,constant(0x3dcccccd),mixed[i]);
            distance = i ? expr(mad,delta[i],delta[i],distance) : expr(mul,delta[i],delta[i]);
        }
        const Id weight = expr(median,strength,expr(root,distance),constant(0));
        for (Word i = 0; i < 3; ++i)
            color[i] = expr(select,enabled,expr(mad,weight,delta[i],mixed[i]),color[i]);
    }
    Id encode(Id channel, Id contrast, Id transfer) {
        const Id centered = expr(add,constant(0xbe800000),channel);
        const Id adjusted = expr(mad,expr(control,3),centered,constant(0x3e800000));
        channel = expr(select,contrast,expr(saturate,adjusted),channel);
        const Id power = expr(mul,expr(control,0),expr(log_abs,channel));
        const Id low = expr(mul,constant(0x414eb852),expr(exponent,power));
        const Id high = expr(exponent,expr(mul,constant(0x3ed55555),power));
        const Id encoded = expr(mad,constant(0x3f870a3d),high,constant(0xbd6147ae));
        const Id use_low = expr(gt,constant(0xc1051be8),power);
        return expr(select,transfer,expr(select,use_low,low,encoded),channel);
    }

public:
    explicit Decoder(std::span<const Word> words) : code(words) {}
    IndexedVariant decode() {
        bindings();
        while (pc < code.size() && code[pc]>>16 != 0xbf86) instruction(false);
        require(interpolated == 255 && texture_ready && scalar_ready);
        auto color = base_color();
        if (masked()) {
            const Id enabled = expr(ne,constant(0),expr(control,4));
            branch(31,enabled);
            effect(color,enabled);
            load(0,12,0,4);
            expect(0xbf8cc07f);
            scalar_ready = true;
            instruction(true);
        }
        const Id one = constant(0x3f800000);
        const Id contrast = expr(ne,one,expr(control,3));
        const Id transfer = expr(ne,one,expr(control,1));
        branch(14,contrast);
        instruction(true);
        branch(48,transfer);
        for (Word i = 0; i < 3; ++i) color[i] = encode(color[i],contrast,transfer);
        for (unsigned i = 0; i < (masked() ? 2u : 4u); ++i) instruction(true);
        expect(masked() ? 0xbefe0410 : 0xbefe040c);
        expect(0xf8001c0f);
        const Word out = next();
        require(out>>16 == 0 && read(256+(out&255)) == expr(pack,color[0],color[1]) &&
                read(256+(out>>8)) == expr(pack,color[2],color[3]));
        expect(0xbf810000);
        return variant;
    }
};
}
