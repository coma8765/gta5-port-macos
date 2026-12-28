#pragma once

#include "fex_operand.hpp"

namespace ps5::cpu::cold {

// Borrow split 16x128-bit banks for one call. No guest address or vector
// data is embedded in a generated instruction.
struct VectorLeaf {
    uint16_t reads{}, writes{};
    bool memory{};
    explicit operator bool() const { return reads || writes; }

    // A vector operation always ends its block. Keeping operand.length
    // nonzero also excludes register copies from integer loop promotion.
    unsigned build(std::span<const uint8_t> bytes, FexOperand& operand, auto word) {
        const bool three=bytes[0]==0xc4;
        const unsigned prefix=three?3:2;
        if (bytes.size()<prefix+2 || (three && (bytes[1]&31)!=1)) return 0;
        const auto control=bytes[prefix-1], opcode=bytes[prefix], modrm=bytes[prefix+1];
        const unsigned reg=((modrm>>3)&7) | ((~bytes[1]&128)>>4);
        const unsigned rm=(modrm&7) | (three?(~bytes[1]&32)>>2:0);
        const unsigned lhs=(~control&120)>>3, pp=control&3;
        const bool direct=modrm>=0xc0;
        // X5 and X6 point at the low and high halves. STP XZR,XZR takes
        // an immediate in units of eight bytes. Q offsets use 16.
        auto zero=[&](unsigned bank, unsigned i) {
            word(0xa9007c1fu | (i<<16) | (bank<<5));
        };
        auto lane=[&](bool store, unsigned q, unsigned bank, unsigned i) {
            word((store?0x3d800000u:0x3dc00000u) | (i<<10) | (bank<<5) | q);
        };
        if (direct && lhs==rm && ((opcode==0x57 && pp<=1) || (opcode==0xef && pp==1))) {
            // VXORPS, VXORPD, VPXOR. Both vector lengths define all bits.
            writes=1u<<reg;
            zero(5,reg);
            zero(6,reg);
            operand.length=prefix+2;
            return operand.length;
        }
        if (direct) {
            const auto move=vex_move(opcode,control,true);
            if (move.width!=16 && move.width!=32) return 0;
            operand.length=prefix+2;
            operand.width=move.width;
            operand.store=move.store;
        } else {
            auto m=decode_operand(bytes);
            // Other forms keep their alignment, exception and lane-merge
            // rules in the existing checked engine.
            if (!m.length || !m.unaligned || (m.width!=16 && m.width!=32)) return 0;
            operand=m;
            memory=true;
        }
        const bool wide=operand.width==32;
        const unsigned src=operand.store?reg:rm, dst=operand.store?rm:reg;
        if (memory && !operand.store) {
            lane(false,0,1,0);
            if (wide) lane(false,1,1,1);
            word(0xd50339bf); // DMB ISHLD after the full guest load.
        } else {
            reads=1u<<src;
            lane(false,0,5,src);
            if (wide) lane(false,1,6,src);
        }
        if (memory && operand.store) {
            word(0xd5033bbf); // DMB ISH before the first guest store.
            lane(true,0,1,0);
            if (wide) lane(true,1,1,1);
        } else {
            writes=1u<<dst;
            lane(true,0,5,dst);
            if (wide) lane(true,1,6,dst);
            else zero(6,dst);
        }
        return operand.length;
    }
};
}
