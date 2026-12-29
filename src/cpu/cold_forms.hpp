#pragma once

#include "fex_operand.hpp"
#include <array>
#include <compare>
#include <string_view>

namespace ps5::cpu::cold {

// Diagnostic vocabulary only. Neither this parser nor its result can
// authorize execution, choose a target, or borrow a guest data address.
struct Form {
    std::string_view family{"unknown"};
    unsigned bits{};
    std::string_view address{"unknown"};
    bool prefix{};
    auto operator<=>(const Form&) const = default;
};

inline Form classify(std::span<const uint8_t> bytes) {
    if (bytes.empty() || bytes.size()>15) return {};
    const auto at = [&](unsigned i) -> unsigned { return i < bytes.size() ? bytes[i] : 256; };
    auto operand = [&](unsigned i, std::string_view name, unsigned width, unsigned immediate=0) -> Form {
        if (i>=bytes.size()) return {};
        const unsigned mod=at(i)>>6, rm=at(i)&7;
        if (mod==3) return i+1+immediate<=bytes.size() ? Form{name,width,"reg"} : Form{};
        auto a=decode_address(bytes,i,0,{});
        if (!a.length || a.length+immediate>bytes.size()) return {};
        if (a.relative) return {name,width,"rip"};
        if (rm==4) return {name,width,"sib"};
        return {name,width,"base"};
    };
    auto arithmetic = [](unsigned n, bool immediate=false) {
        constexpr std::string_view names[]{"add","or","adc","sbb","and","sub","xor","cmp"};
        constexpr std::string_view imm[]{"add_imm","or_imm","adc_imm","sbb_imm","and_imm","sub_imm","xor_imm","cmp_imm"};
        return immediate?imm[n&7]:names[n&7];
    };
    const unsigned first=at(0);
    if (first==0xc4 || first==0xc5) {
        const unsigned p=first==0xc4?3:2;
        if (p>=bytes.size()) return {};
        const unsigned map=p==3?at(1)&31:1, control=at(p-1), pp=control&3;
        const unsigned op=at(p), width=control&4?256:128;
        const unsigned fp=pp==2?32:pp==3?64:width;
        auto vex = [&](std::string_view name, unsigned bits, unsigned imm=0) {
            return operand(p+1,name,bits,imm);
        };
        if (map==1) {
            auto fp_op=[&](std::array<std::string_view,4> names) {
                return vex(names[pp],fp);
            };
            switch (op) {
            case 0x77:
                if ((control&0x7b)!=0x78) return {};
                return {width==256?"vzeroall":"vzeroupper",width,"none"};
            case 0x10: return fp_op({"vmovups_load","vmovupd_load","vmovss_load","vmovsd_load"});
            case 0x11: return fp_op({"vmovups_store","vmovupd_store","vmovss_store","vmovsd_store"});
            case 0x28: case 0x29:
                if (pp<=1) return vex(op==0x28?"vmov_aligned_load":"vmov_aligned_store",width);
                break;
            case 0x6f: case 0x7f:
                if (pp==1 || pp==2)
                    return vex(op==0x6f?(pp==1?"vmovdqa_load":"vmovdqu_load"):
                                       (pp==1?"vmovdqa_store":"vmovdqu_store"),width);
                break;
            case 0x6e: case 0x7e:
                if (pp==1) return vex(op==0x6e?"vmov_from_integer":"vmov_to_integer",
                                       p==3 && control&128?64:32);
                break;
            case 0x51: return fp_op({"vsqrtps","vsqrtpd","vsqrtss","vsqrtsd"});
            case 0x58: return fp_op({"vaddps","vaddpd","vaddss","vaddsd"});
            case 0x59: return fp_op({"vmulps","vmulpd","vmulss","vmulsd"});
            case 0x5c: return fp_op({"vsubps","vsubpd","vsubss","vsubsd"});
            case 0x5d: return fp_op({"vminps","vminpd","vminss","vminsd"});
            case 0x5e: return fp_op({"vdivps","vdivpd","vdivss","vdivsd"});
            case 0x5f: return fp_op({"vmaxps","vmaxpd","vmaxss","vmaxsd"});
            case 0x2e: case 0x2f:
                if (pp<=1) return vex(op==0x2e?"vucomi":"vcomi",pp?64:32);
                break;
            case 0x2a:
                if (pp>=2) return vex(pp==2?"vcvtsi2ss":"vcvtsi2sd",p==3 && control&128?64:32);
                break;
            case 0x2c: case 0x2d:
                if (pp>=2) return vex(op==0x2c?(pp==2?"vcvttss2si":"vcvttsd2si"):
                                               (pp==2?"vcvtss2si":"vcvtsd2si"),fp);
                break;
            case 0x5a: return fp_op({"vcvtps2pd","vcvtpd2ps","vcvtss2sd","vcvtsd2ss"});
            case 0x5b:
                if (pp!=3) return vex(pp==0?"vcvtdq2ps":pp==1?"vcvtps2dq":"vcvttps2dq",width);
                break;
            case 0x54: case 0x55: case 0x56: case 0x57:
                if (pp<=1) {
                    constexpr std::string_view names[][2]{{"vandps","vandpd"},{"vandnps","vandnpd"},
                                                         {"vorps","vorpd"},{"vxorps","vxorpd"}};
                    return vex(names[op-0x54][pp],width);
                }
                break;
            case 0xef: if (pp==1) return vex("vpxor",width); break;
            case 0xc2: return vex("vcmp",fp,1);
            case 0x70: case 0xc6: return vex("vshuffle",width,1);
            }
        }
        if (map==2 && pp==1 && op>=0x98 && op<=0xbf && (op&15)>=8) {
            constexpr std::string_view family[]{"vfma132","vfma213","vfma231"};
            return vex(family[(op>>4)-9],op&1?(control&128?64:32):width);
        }
        return {"vex_unknown"};
    }

    unsigned i=0;
    const bool small=first==0x66;
    if (small) ++i;
    unsigned rex=0;
    if ((at(i)&0xf0)==0x40) rex=at(i++);
    const unsigned w=rex&8?64:small?16:32;
    const unsigned op=at(i++), ext=(at(i)>>3)&7;
    auto reg_imm = [&](std::string_view family, unsigned bits, unsigned n) {
        return i+n<=bytes.size() ? Form{family,bits,"reg"} : Form{};
    };
    const unsigned imm=w==16?2:4;
    if (op==0x0f) {
        const auto second=at(i++);
        if (second>=0x40 && second<0x50) return operand(i,"cmovcc",w);
        if (second>=0x90 && second<0xa0) return operand(i,"setcc",8);
        if (second==0xaf) return operand(i,"imul",w);
        if (second==0xb6 || second==0xb7) return operand(i,"movzx",second&1?16:8);
        if (second==0xbe || second==0xbf) return operand(i,"movsx",second&1?16:8);
        if (second==0x1f) return operand(i,"nop",w);
        if (second==0x0b) return {"ud2",0,"none"};
        return {"extended_unknown"};
    }
    if (op>=0xb0 && op<0xc0)
        return op<0xb8?reg_imm("mov_imm",8,1):reg_imm("mov_imm",w,w/8);
    if ((op==0xc6 || op==0xc7) && !ext)
        return operand(i,"mov_imm",op&1?w:8,op&1?imm:1);
    if (op==0xa8 || op==0xa9)
        return reg_imm("test_imm",op&1?w:8,op&1?imm:1);
    if (op==0xf6 || op==0xf7) {
        constexpr std::string_view names[]{"test_imm","unknown","not","neg","mul","imul","div","idiv"};
        if (ext==1) return {};
        return operand(i,names[ext],op&1?w:8,ext?0:op&1?imm:1);
    }
    if (op>=0x88 && op<=0x8b) return operand(i,op&2?"mov_load":"mov_store",op&1?w:8);
    if (op==0x84 || op==0x85) return operand(i,"test",op&1?w:8);
    if (op==0x80 || op==0x81 || op==0x83) return operand(i,arithmetic(ext,true),op==0x80?8:w,op==0x81?imm:1);
    if (op<0x40 && (op&7)<=3) return operand(i,arithmetic(op>>3),op&1?w:8);
    if (op<0x40 && (op&7)<=5) return reg_imm(arithmetic(op>>3,true),op&1?w:8,op&1?imm:1);
    if (op>=0x50 && op<=0x5f) return {op<0x58?"push":"pop",small?16u:64u,"reg"};
    if (op==0x63 && w==64) return operand(i,"movsxd",32);
    if (op==0x69 || op==0x6b) return operand(i,"imul",w,op==0x6b?1:imm);
    if (op==0xc0 || op==0xc1 || (op>=0xd0 && op<=0xd3)) {
        constexpr std::string_view names[]{"rol","ror","rcl","rcr","shl","shr","shl","sar"};
        return operand(i,names[ext],op&1?w:8,op<=0xc1);
    }
    if (op==0xff && (ext==2 || ext==4 || ext==6))
        return operand(i,ext==2?"call":ext==4?"jmp":"push",64);
    if ((op==0xfe || op==0xff) && ext<=1) return operand(i,ext?"dec":"inc",op&1?w:8);
    if (op==0xe8 && i+4<=bytes.size()) return {"call",64,"relative"};
    if (op==0xc3) return {"ret",64,"stack"};
    if (op==0xf0 || op==0xf2 || op==0xf3 || op==0x64 || op==0x65 || op==0x67) {
        if (i>=bytes.size()) return {};
        if (op==0x64 || op==0x65 || op==0xf0) {
            auto inner=classify(bytes.subspan(i));
            if (!inner.prefix && inner.bits) {
                inner.prefix=true;
                if (op!=0xf0) inner.address="segment";
                return inner;
            }
        }
        return {op==0xf0?"lock":op==0xf2 || op==0xf3?"legacy_prefix":op==0x67?"address_size":"segment",
                0,"unknown",true};
    }
    return {};
}
}
