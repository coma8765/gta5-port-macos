#pragma once

#include "gpu/commands.hpp"

namespace ps5::gpu {
// Wave64 GS allocation, primitive export and switch to the vertex EXEC mask.
inline constexpr Word indexed_vertex_allocation[]{
    0x93ebff03, 0x00080008, 0x8f6a8c6b, 0x8700ff03, 0xff, 0x887c6a00,
    0xbf900009, 0x81ea6bc0, 0x90fe6ac1, 0xf8000941, 0, 0x81ea00c0, 0xbf8cff0f, 0x90fe6ac1};

namespace indexed_affine {
struct Decoder {
    std::span<const Word> words;
    std::size_t pc{};
    const char* reason = "invalid_indexed_vertex_allocation";

    Word next() {
        if (pc == words.size()) throw Error{"truncated_indexed_vertex", pc};
        return words[pc++];
    }
    void expect(Word value) {
        if (next() != value) throw Error{reason, pc-1};
    }
    void wait(Word counters) {
        const auto op = next();
        if (op != (0xbf8c0000 | counters) && op != 0xbf8c0000)
            throw Error{"missing_indexed_vertex_wait", pc-1};
    }
    void scalar(Word op, Word dst, Word a, Word b) {
        expect(op | (dst << 16) | (b << 8) | a);
    }
    void extract(Word dst, Word metadata, Word start, Word bits) {
        scalar(0x93800000, dst, metadata, 255); // S_BFE_U32
        expect((bits << 16) | start);
    }
    void vector(Word op, Word dst, Word a, Word b) {
        expect(op | (dst << 17) | (b << 9) | a);
    }
    void fetch(Word components, Word dst, Word index, Word descriptor, Word offset) {
        expect(0xe0002000 | ((components-1) << 18)); // BUFFER_LOAD_FORMAT, IDXEN
        expect((offset << 24) | ((descriptor/4) << 16) | (dst << 8) | index);
    }
    void output(Word target, Word x, Word y, Word z, Word w) {
        expect(0xf800000f | (target << 4));
        expect(x | (y << 8) | (z << 16) | (w << 24));
    }

    // Form the low 19 bits of V#.word3 from FORMAT and DST_SEL. A zero
    // format would retain the original descriptor. The draw validator
    // requires a nonzero format and per-vertex indexing on all four inputs.
    static constexpr Word lo = 106, hi = 107; // VCC
    void format(Word meta, Word desc, Word upper, Word fmt, Word temp) {
        scalar(0x8f000000, lo, fmt, 128+12); // S_LSHL_B32
        scalar(0x88000000, temp, upper, lo); // S_OR_B32
        extract(lo, meta, 5, 2);
        scalar(0x98800000, lo, lo, 255); // S_LSHL4_ADD_U32
        expect(12 << 16);
        scalar(0x94800000, lo, 14, lo); // S_BFE_U64 from the packed selector table
        scalar(0x88000000, lo, temp, lo);
        expect(0xbf068000 | fmt);
        scalar(0x85000000, desc+3, desc+3, lo);
    }
    void preserve_upper(Word dst, Word desc) {
        scalar(0x87000000, dst, desc+3, 255);
        expect(0xfff80000);
    }
    void table_load(Word dst, Word offset) {
        expect(0xf4080006 | (dst << 6)); // S_LOAD_DWORDX4 via S12:13
        expect(offset << 25);
    }
    void attributes() {
        reason = "unsupported_indexed_affine_binding";
        expect(0x7e1e02ff); expect(0x3f72a76f); // linearization scale
        expect(0xf4080407); expect(0xfa000000); // S16:19 <- metadata at S14:15
        expect(0xbe8e03ff); expect(0x022c0204); // packed component selectors
        expect(0xbe8f03ff); expect(0x0fac03ac);
        expect(0xf4280504); expect(0xfa000030); // matrix column 3
        expect(0xf42c0004); expect(0xfa000000); // columns 0 and 1
        expect(0xbea003ff); expect(0x3d25aee6); // sRGB threshold
        expect(0x7e1a0280); expect(0x7e1c02f2); // zero, one
        wait(0xc07f);

        // Position first. Each V# is at (metadata & 31) * 16. Bit 26
        // controls selection between V8 (instance) and V5 (vertex).
        extract(24, 18, 14, 12);
        extract(lo, 18, 26, 1);
        scalar(0x87000000, hi, 18, 128+31);
        expect(0xbf066a80);
        scalar(0x85800000, 8, 126, 128);
        scalar(0x8f000000, lo, hi, 128+4);
        expect(0xd5010000); expect((8 << 18) | (261 << 9) | 264);
        table_load(8, lo);
        wait(0xc07f);
        preserve_upper(hi, 8);
        extract(25, 18, 7, 7);
        format(18, 8, hi, 25, 26);

        // The remaining descriptor reads overlap the first fetch.
        scalar(0x87000000, lo, 19, 128+31);
        fetch(2, 9, 0, 8, 24);
        scalar(0x8f000000, hi, lo, 128+4);
        scalar(0x87000000, lo, 17, 128+31);
        table_load(8, hi);
        scalar(0x8f000000, lo, lo, 128+4);
        scalar(0x87000000, hi, 16, 128+31);
        table_load(24, lo);
        scalar(0x8f000000, lo, hi, 128+4);
        extract(38, 16, 14, 12);
        table_load(28, lo);

        // UV, auxiliary and color. Each iteration issues the previous
        // prepared load before replacing its index register.
        struct Input { Word desc, offset, upper, temp, index, dst, components; };
        constexpr Input inputs[]{{28,38,33,13,0,0,4}, {24,39,13,13,4,11,2}, {8,37,16,16,4,4,4}};
        auto load = [&](Input i) { fetch(i.components, i.dst, i.index, i.desc, i.offset); };
        for (Word i = 0; i < 3; ++i) {
            const auto input = inputs[i];
            const Word meta = i == 2 ? 19 : 16+i;
            if (i) extract(input.offset, meta, 14, 12);
            extract(lo, meta, 26, 1);
            if (i) preserve_upper(input.upper, input.desc);
            expect(0xbf066a80);
            if (i) load(inputs[i-1]);
            scalar(0x85800000, lo, 126, 128);
            if (!i) {
                wait(0xc07f);
                preserve_upper(input.upper, input.desc);
            }
            extract(34+i, meta, 7, 7);
            vector(0x02000000, input.index, 256+8, 5);
            format(meta, input.desc, input.upper, 34+i, input.temp);
        }
        load(inputs[2]);
    }

    void position() {
        reason = "unsupported_indexed_affine_position";
        wait(0x3f73); // oldest load (XY) complete
        // Track four independent MADs and MACs by matrix row. V0:7 and
        // V9:15 are live through this block, leaving V8 and V16:19 free.
        std::array<Word,4> rows{};
        for (unsigned i = 0; i < 4; ++i) {
            const auto mad = next(), dst = mad & 255;
            if ((mad & ~255u) != 0xd5410000 || (dst != 8 && (dst < 16 || dst > 19)))
                throw Error{reason, pc-1};
            for (auto used : rows) if (used == dst) throw Error{reason, pc-1};
            const auto sources = next(), row = sources & 3;
            if (rows[row] || sources != (((20+row) << 18) | ((256+10) << 9) | (4+row)))
                throw Error{reason, pc-1};
            rows[row] = dst;
        }
        Word done = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const auto mac = next(), row = mac & 3;
            if ((done & (1u << row)) || mac != (0x3e000000 | (rows[row] << 17) | (9 << 9) | row))
                throw Error{reason, pc-1};
            done |= 1u << row;
        }
        output(0x8c, rows[0], rows[1], rows[2], rows[3]); // POS0 DONE
        wait(0x3f00);
    }

    void tint() {
        reason = "unsupported_indexed_affine_color";
        // Piecewise sRGB conversion. Track each lane through the floor,
        // linear and power branches, then route BGR and untouched alpha.
        constexpr Word floor[]{18,16,8}, log[]{19,17,15}, power[]{6,19,15};
        for (Word i = 0; i < 3; ++i) {
            vector(0x20000000, floor[i], 255, 4+i);
            expect(0x38800006);
        }
        for (Word i = 0; i < 2; ++i) {
            vector(0x7c020000, 0, 249, 4+i);
            expect(0x06868020 | (i << 9));
        }
        for (Word i = 0; i < 3; ++i) {
            vector(0x42000000, log[i], 256+15, floor[i]);
            expect(0x3d558919);
        }
        auto linear = [&](Word dst, Word src) {
            vector(0x10000000, dst, 255, src);
            expect(0x3d9e8391);
        };
        linear(4, floor[0]);
        linear(5, floor[1]);
        for (Word src : log) {
            expect(0x7e004ef9 | (src << 17));
            expect(0x00260600 | src);
        }
        linear(8, floor[2]);
        expect(0x7c020cff); expect(0x3d25aee6);
        for (Word i = 0; i < 3; ++i) {
            vector(0x10000000, power[i], 255, log[i]);
            expect(0x4019999a);
        }
        for (Word src : power) expect(0x7e004b00 | (src << 17) | src);
        for (Word i = 0; i < 2; ++i) {
            expect(0xd5010000 | (4+i));
            expect((i << 19) | ((256+power[i]) << 9) | (260+i));
        }
        vector(0x02000000, 6, 256+8, power[2]);
        reason = "unsupported_indexed_affine_export";
        output(35, 0,1,2,3);
        output(34, 11,12,13,13);
        output(33, 9,10,13,14);
        output(32, 6,5,4,7);
        expect(0xbf810000);
    }
};
}

inline void validate_indexed_affine(std::span<const Word> words) try {
    indexed_affine::Decoder decoder{words};
    decoder.expect(0xbfa00003);
    for (Word op : indexed_vertex_allocation) decoder.expect(op);
    decoder.attributes();
    decoder.position();
    decoder.tint();
} catch (Error& e) {
    e.at_word("vertex", words);
    throw;
}
}
