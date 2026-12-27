#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
namespace feedback_vertex_detail {
using W = uint32_t;

class Reader {
    std::span<const uint8_t> bytes;
public:
    explicit Reader(std::span<const uint8_t> code) : bytes(code) {
        static_assert(std::endian::native == std::endian::little);
        require(!(bytes.size() % sizeof(W)));
    }
    static void require(bool ok) {
        if (!ok) throw std::runtime_error("unsupported_feedback_vertex");
    }
    W next() {
        require(bytes.size() >= sizeof(W));
        W word;
        std::memcpy(&word, bytes.data(), sizeof(word));
        bytes = bytes.subspan(sizeof(W));
        return word;
    }
    void expect(W op) { require(next() == op); }

    // GFX10 wave64 primitive allocation. The prefetch hint is optional.
    void allocate() {
        auto first = next();
        if ((first & ~0x3fu) == 0xbfa00000) first = next();
        require(first == (bfe | (hi << 16) | (255 << 8) | 3));
        expect(8 | (8 << 16));
        scalar(shl, lo, hi, zero+12);
        scalar(and32, 0, 3, 255);
        expect(255);
        scalar(or32, 124, 0, lo); // M0 = vertices | primitives << 12
        expect(0xbf900009); // MSG_GS_ALLOC_REQ
        scalar(sub, lo, zero+64, hi);
        scalar(shr64, exec, 193, lo);
        expect(0xf8000941); // EXP PRIM V0 DONE
        expect(0);
        scalar(sub, lo, zero+64, 0);
        expect(0xbf8cff0f); // EXPCNT(0) before reusing V0
        scalar(shr64, exec, 193, lo);
    }

    // The offscreen binder proves the descriptors, selector metadata,
    // vertex stride and three float4 constants at these same SH slots.
    void inputs() {
        mov(6, zero);
        load(0xf4040000, 20, 14); // selector pair
        // Four packed selector groups: X001, XY01, XYZ1, XYZW.
        expect(0xbe8003ff | (14 << 16));
        expect((0x22cu << 16) | 0x204);
        expect(0xbe8003ff | (15 << 16));
        expect((0xfacu << 16) | 0x3ac);
        load(0xf42c0000, 0, 8);
        load(0xf4280000, 16, 8, 125, 32);
        mov(7, 0xf2);
        mov(4, zero);
        expect(0xbf8cc07f); // LGKMCNT(0)

        // Selector bits 0:4 index the V# table, 14:25 supply an offset
        // and bit 26 chooses V5 (vertex) or V8 (instance).
        extract(22, 20, 14, 12);
        extract(lo, 20, 26, 1);
        scalar(and32, hi, 20, zero+31);
        equal(zero, lo);
        scalar(select64, 8, exec, zero);
        scalar(shl, lo, hi, zero+4);
        expect(0xd5010000); // V_CNDMASK V0,V8,V5,S[8:9]
        expect(264 | (261 << 9) | (8 << 18));
        load(0xf4080000, 8, 12, lo);
        format(20, 23, hi, 24);
        scalar(and32, lo, 21, zero+31);
        fetch(2, 22);

        scalar(shl, lo, lo, zero+4);
        extract(26, 21, 14, 12);
        load(0xf4080000, 8, 12, lo);
        extract(lo, 21, 26, 1);
        equal(zero, lo);
        scalar(select64, lo, exec, zero);
        format(21, 25, 13, 13);
        fetch(0, 26);
    }

    // Both axes perform the same affine transform. Permit independent
    // lane scheduling and either order of the MAD multiplicands.
    void outputs() {
        const auto wait = next();
        require(wait == 0xbf8c3f71 || wait == 0xbf8c3f70 || wait == 0xbf8c0000);
        transform(2, 0, 16, true);
        expect(0x7e0002f9 | (3 << 17)); // V_MOV_B32_SDWA -V3, DWORD
        expect(0x00160600 | 3);
        expect(0xf80008cf); // POS0 DONE
        expect(2 | (3 << 8) | (6 << 16) | (7 << 24));
        const auto complete = next();
        require(complete == 0xbf8c3f70 || complete == 0xbf8c0000);
        transform(0, 4, 18, false);
        expect(0xf800020f); // PARAM0
        expect((1 << 8) | (4 << 16) | (4 << 24));
        expect(0xbf810000); // ENDPGM, allocation metadata may follow
    }

private:
    enum Op : W {
        sub = 0x81800000, select = 0x85000000, select64 = 0x85800000,
        and32 = 0x87000000, or32 = 0x88000000, shl = 0x8f000000,
        shr64 = 0x90800000, bfe = 0x93800000, bfe64 = 0x94800000,
        shl4_add = 0x98800000
    };
    static constexpr W lo = 106, hi = 107, exec = 126, zero = 128;
    void scalar(Op op, W dst, W a, W b) { expect(op | (dst << 16) | (b << 8) | a); }
    void equal(W a, W b) { expect(0xbf060000 | (b << 8) | a); }
    void extract(W dst, W src, W bit, W count) {
        scalar(bfe, dst, src, 255);
        expect((count << 16) | bit);
    }
    void mov(W dst, W value) { expect(0x7e000200 | (dst << 17) | value); }
    void load(W op, W dst, W base, W offset = 125, W imm = 0) {
        expect(op | (dst << 6) | (base >> 1));
        expect((offset << 25) | imm);
    }
    void fetch(W dst, W offset) {
        expect(0xe0042000); // BUFFER_LOAD_FORMAT_XY IDXEN
        expect((offset << 24) | (2 << 16) | (dst << 8)); // V0, S[8:11]
    }
    void format(W selector, W fmt, W upper, W combined) {
        expect(0xbf8cc07f);
        scalar(and32, upper, 11, 255);
        expect(0xfff80000);
        extract(fmt, selector, 7, 7);
        if (selector == 21) expect(0x02000000 | (5 << 9) | 264); // V_CNDMASK via VCC
        scalar(shl, lo, fmt, zero+12);
        scalar(or32, combined, upper, lo);
        extract(lo, selector, 5, 2);
        scalar(shl4_add, lo, lo, 255);
        expect(12 << 16);
        scalar(bfe64, lo, 14, lo);
        scalar(or32, lo, combined, lo);
        equal(fmt, zero);
        scalar(select, 11, 11, lo);
    }
    void transform(W base, W scale, W norm, bool clip) {
        auto pair = [&](W dest_shift, auto check) {
            W seen = 0;
            for (unsigned i = 0; i < 2; ++i) {
                const auto op = next();
                const W dst = (op >> dest_shift) & 255;
                const W axis = dst - base;
                require(axis < 2);
                seen |= 1u << axis;
                check(op, dst, axis);
            }
            require(seen == 3);
        };
        auto mad = [&](W op, W dst, W a, W b, W c) {
            require(op == (0xd5410000 | dst));
            const auto operands = next();
            require(operands == (a | (b << 9) | (c << 18)) ||
                    operands == (b | (a << 9) | (c << 18)));
        };
        pair(0, [&](W op, W dst, W axis) {
            mad(op, dst, 256 + dst, scale + axis, scale + axis + 2);
        });
        pair(17, [&](W op, W dst, W axis) {
            require(op == (0x10000000 | (dst << 17) | (dst << 9) | (norm + axis)));
        });
        if (clip) pair(0, [&](W op, W dst, W) { mad(op, dst, 256 + dst, 0xf4, 0xf3); });
    }
};
}

inline void validate_feedback_vertex(std::span<const uint8_t> bytes) {
    feedback_vertex_detail::Reader shader(bytes);
    shader.allocate();
    shader.inputs();
    shader.outputs();
}
}
