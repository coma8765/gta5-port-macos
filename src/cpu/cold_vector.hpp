#pragma once

#include "fex_operand.hpp"

namespace ps5::cpu::cold {

// Borrow split 16x128-bit banks for one call. No guest address or vector
// data is embedded in a generated instruction.
struct VectorLeaf {
    uint16_t reads{}, writes{};
    bool memory{};
    explicit operator bool() const { return reads || writes; }

    // The first operand retains its original length for RIP addressing
    // and excludes vector blocks from integer loop promotion. A suffix
    // may only access the already borrowed register banks.
    unsigned build(std::span<const uint8_t> bytes, FexOperand& operand, auto word,
                   bool registers_only=false) {
        if (bytes.empty() || (bytes[0]!=0xc4 && bytes[0]!=0xc5)) return 0;
        const bool three=bytes[0]==0xc4;
        const unsigned prefix=three?3:2;
        if (bytes.size()<prefix+2) return 0;
        const auto control=bytes[prefix-1], opcode=bytes[prefix], modrm=bytes[prefix+1];
        const unsigned reg=((modrm>>3)&7) | ((~bytes[1]&128)>>4);
        const unsigned rm=(modrm&7) | (three?(~bytes[1]&32)>>2:0);
        const unsigned lhs=(~control&120)>>3, pp=control&3;
        const bool direct=modrm>=0xc0;
        if (registers_only && !direct) return 0;
        // X5 and X6 point at the low and high halves. STP XZR,XZR takes
        // an immediate in units of eight bytes. Q offsets use 16.
        auto zero=[&](unsigned bank, unsigned i) {
            word(0xa9007c1fu | (i<<16) | (bank<<5));
        };
        auto lane=[&](bool store, unsigned q, unsigned bank, unsigned i) {
            word((store?0x3d800000u:0x3dc00000u) | (i<<10) | (bank<<5) | q);
        };
        if (three && (bytes[1]&31)!=1) {
            // VINSERTPS xmm,xmm,xmm/m32,imm8. Match the checked map,
            // W=0, L=0 and 66 prefix, and require unused X on registers.
            if ((bytes[1]&31)!=3 || opcode!=0x21 || (control&0x87)!=1 ||
                (direct && !(bytes[1]&0x40))) return 0;
            FexOperand m;
            if (direct) m.length=prefix+2;
            else m=decode_address(bytes,prefix+1,(~unsigned(bytes[1])>>5)&7,{});
            if (!m.length || m.length>=bytes.size()) return 0;
            const unsigned imm=bytes[m.length++]; // Include imm8 in the RIP base.
            const unsigned mask=imm&15, dst=(imm>>4)&3;
            const bool insert=!(mask&(1u<<dst)), merge=(mask|(1u<<dst))!=15;
            m.opcode=opcode;
            m.vex=control;
            m.width=4;
            m.unaligned=true;
            operand=m;
            memory=!direct;
            writes=1u<<reg;
            // Both inputs precede any write, even when all three alias.
            // A masked-out memory lane must still perform the proved read.
            if (memory) {
                word(0xb9400028); // LDR W8,[X1]
                word(0xd50339bf); // DMB ISHLD
            } else if (insert) {
                reads=1u<<rm;
                word(0xb94000a8 | (rm<<12) | ((imm>>6)<<10)); // LDR W8,[X5,#lane]
            }
            if (merge) {
                reads|=1u<<lhs;
                lane(false,0,5,lhs);
                for (unsigned i=0;i<4;++i)
                    if (mask&(1u<<i)) word(0x4e041fe0 | (i<<19)); // INS V0.S[i],WZR
            } else if (insert) word(0x4f000400); // MOVI V0.4S,#0
            if (insert) word(0x4e041d00 | (dst<<19)); // INS V0.S[dst],W8
            if (merge || insert) lane(true,0,5,reg);
            else zero(5,reg);
            zero(6,reg);
            return m.length;
        }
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
        } else if ((pp<=1 && (opcode==0x28 || opcode==0x29)) ||
                   (pp==1 && (opcode==0x6f || opcode==0x7f))) {
            // Match the vector reference's VMOVAPS, VMOVAPD and VMOVDQA
            // memory cases. Its full YMM support is broader than the
            // compatibility subset used to rewrite legacy FEX fragments.
            if (lhs) return 0;
            FexOperand m;
            m.opcode=opcode;
            m.vex=control&(three?0xff:0x7f);
            m.width=control&4?32:16;
            m.store=opcode==0x29 || opcode==0x7f;
            const unsigned rex=((~unsigned(bytes[1]))>>5)&(three?7:4);
            operand=decode_address(bytes,prefix+1,rex,m);
            if (!operand.length) return 0;
            memory=true;
        } else {
            auto m=decode_operand(bytes);
            // vex_move checks L=0 and reserved vvvv for short transfers.
            // VMOVLPS/LPD use the same D0 store as VMOVSD. The 0x12
            // merge loads and unrelated short moves stay checked.
            const bool scalar=(opcode==0x10 || opcode==0x11) && (m.width==4 || m.width==8);
            const bool low_store=opcode==0x13 && m.store && m.width==8;
            if (!m.length || !m.unaligned || (!scalar && !low_store && m.width!=16 && m.width!=32)) return 0;
            operand=m;
            memory=true;
        }
        const bool wide=operand.width==32;
        const unsigned src=operand.store?reg:rm, dst=operand.store?rm:reg;
        if (memory && !operand.store) {
            // Loading S0 or D0 zeros the rest of Q0. Write the complete
            // low half below, then explicitly clear the high YMM half.
            if (operand.width==4) word(0xbd400020); // LDR S0,[X1]
            else if (operand.width==8) word(0xfd400020); // LDR D0,[X1]
            else lane(false,0,1,0);
            if (wide) lane(false,1,1,1);
            word(0xd50339bf); // DMB ISHLD after the full guest load.
        } else {
            reads=1u<<src;
            lane(false,0,5,src);
            if (wide) lane(false,1,6,src);
        }
        if (memory && operand.store) {
            word(0xd5033bbf); // DMB ISH before the first guest store.
            if (operand.width==4) word(0xbd000020); // STR S0,[X1]
            else if (operand.width==8) word(0xfd000020); // STR D0,[X1]
            else lane(true,0,1,0);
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
