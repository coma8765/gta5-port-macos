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

inline Form extra_vex_family(unsigned map, unsigned op, unsigned control, unsigned modrm, auto vex) {
    // Additional normalized families taken from the checked vector
    // engine. Classify only the reached operand, independently of
    // execution admission. ModRM and immediate bytes must be complete.
    const unsigned width=control&4?256:128, pp=control&3;
    const bool wide=width==256, w=control&128;
    const bool direct=modrm>=0xc0, reserved=(control&0x78)==0x78;
    if (map==1) {
        if (pp<=1) {
            if (op==0x14) return vex(pp?"vunpcklpd":"vunpcklps",width);
            if (op==0x15) return vex(pp?"vunpckhpd":"vunpckhps",width);
            if (op==0x50 && direct && reserved) return vex(pp?"vmovmskpd":"vmovmskps",width);
            if (op==0x2b && !direct && reserved) return vex(pp?"vmovntpd":"vmovntps",width);
            if ((op==0x12 || op==0x16) && !wide) {
                if (!direct) return vex(op==0x12?(pp?"vmovlpd_load":"vmovlps_load"):
                                                   (pp?"vmovhpd_load":"vmovhps_load"),64);
                if (!pp) return vex(op==0x12?"vmovhlps":"vmovlhps",128);
            }
            if ((op==0x13 || op==0x17) && !wide && !direct && reserved)
                return vex(op==0x13?(pp?"vmovlpd_store":"vmovlps_store"):
                                     (pp?"vmovhpd_store":"vmovhps_store"),64);
        }
        if (pp==2 && reserved && (op==0x12 || op==0x16))
            return vex(op==0x12?"vmovsldup":"vmovshdup",width);
        if (pp==3 && reserved && op==0x12) return vex("vmovddup",width);
        if (pp==2 && reserved && !wide && op==0x7e) return vex("vmovq_load",64);
        if ((pp==1 || pp==3) && (op==0x7c || op==0x7d))
            return vex(op==0x7c?(pp==1?"vhaddpd":"vhaddps"):(pp==1?"vhsubpd":"vhsubps"),width);
        if (pp==1) {
            if (op>=0x60 && op<=0x6d) {
                constexpr std::string_view names[]{
                    "vpunpcklbw","vpunpcklwd","vpunpckldq","vpacksswb","vpcmpgtb","vpcmpgtw","vpcmpgtd",
                    "vpackuswb","vpunpckhbw","vpunpckhwd","vpunpckhdq","vpackssdw","vpunpcklqdq","vpunpckhqdq"};
                return vex(names[op-0x60],width);
            }
            if (op>=0xf8 && op<=0xfe) {
                constexpr std::string_view names[]{"vpsubb","vpsubw","vpsubd","vpsubq","vpaddb","vpaddw","vpaddd"};
                return vex(names[op-0xf8],width);
            }
            switch (op) {
            case 0x74: return vex("vpcmpeqb",width);
            case 0x75: return vex("vpcmpeqw",width);
            case 0x76: return vex("vpcmpeqd",width);
            case 0xd4: return vex("vpaddq",width);
            case 0xd6: if (!wide && reserved) return vex("vmovq_store",64); break;
            case 0xd7: if (direct && reserved) return vex("vpmovmskb",width); break;
            case 0xdb: return vex("vpand",width);
            case 0xdf: return vex("vpandn",width);
            case 0xe7: if (!direct && reserved) return vex("vmovntdq",width); break;
            case 0xeb: return vex("vpor",width);
            case 0xf6: return vex("vpsadbw",width);
            }
        }
    }
    if (map==2 && pp==1) {
        if (op==0x00) return vex("vpshufb",width);
        if (op==0x02) return vex("vphaddd",width);
        if (op==0x17 && reserved) return vex("vptest",width);
        if ((op==0x16 || op==0x36) && wide && !w) return vex(op==0x16?"vpermps":"vpermd",256);
        if ((op==0x0c || op==0x0d) && !w) return vex(op==0x0c?"vpermilps":"vpermilpd",width);
        if ((op==0x0e || op==0x0f) && !w && reserved) return vex(op==0x0e?"vtestps":"vtestpd",width);
        if (reserved && !w) {
            switch (op) {
            case 0x18: return vex("vbroadcastss",width);
            case 0x19: if (wide) return vex("vbroadcastsd",width); break;
            case 0x1a: case 0x5a:
                if (wide && !direct) return vex(op==0x1a?"vbroadcastf128":"vbroadcasti128",width);
                break;
            case 0x58: return vex("vpbroadcastd",width);
            case 0x59: return vex("vpbroadcastq",width);
            case 0x78: return vex("vpbroadcastb",width);
            case 0x79: return vex("vpbroadcastw",width);
            }
        }
        if (reserved && (op&0xe0)==0x20 && (op&15)<=5) {
            constexpr std::string_view names[][6]{
                {"vpmovsxbw","vpmovsxbd","vpmovsxbq","vpmovsxwd","vpmovsxwq","vpmovsxdq"},
                {"vpmovzxbw","vpmovzxbd","vpmovzxbq","vpmovzxwd","vpmovzxwq","vpmovzxdq"}};
            return vex(names[(op>>4)&1][op&15],width);
        }
        if (op==0x29 || op==0x37) return vex(op==0x29?"vpcmpeqq":"vpcmpgtq",width);
        if (op>=0x38 && op<=0x3f) {
            constexpr std::string_view names[]{"vpminsb","vpminsd","vpminuw","vpminud",
                                               "vpmaxsb","vpmaxsd","vpmaxuw","vpmaxud"};
            return vex(names[op-0x38],width);
        }
        if (op==0x40) return vex("vpmulld",width);
    }
    if (map==3 && pp==1) {
        if (op<=1 && w && wide && reserved) return vex(op?"vpermpd":"vpermq",256,1);
        if ((op==0x04 || op==0x05) && !w && reserved)
            return vex(op==0x04?"vpermilps":"vpermilpd",width,1);
        if ((op==0x06 || op==0x46) && wide && !w) return vex(op==0x06?"vperm2f128":"vperm2i128",256,1);
        if (op>=0x08 && op<=0x0b && (op<0x0a?reserved:!wide)) {
            constexpr std::string_view names[]{"vroundps","vroundpd","vroundss","vroundsd"};
            return vex(names[op-8],op<0x0a?width:op==0x0a?32:64,1);
        }
        if ((op==0x18 || op==0x38) && wide && !w) return vex(op==0x18?"vinsertf128":"vinserti128",256,1);
        if ((op==0x19 || op==0x39) && wide && !w && reserved)
            return vex(op==0x19?"vextractf128":"vextracti128",256,1);
        if (!wide && !w && op==0x21) return vex("vinsertps",32,1);
        if (!wide && !w && op==0x17 && reserved) return vex("vextractps",32,1);
        if (!wide && op==0x22) return vex(w?"vpinsrq":"vpinsrd",w?64:32,1);
        if (!wide && op==0x16 && reserved) return vex(w?"vpextrq":"vpextrd",w?64:32,1);
    }
    // A VEX prefix does not imply a vector operation.
    if (!wide && map==2) {
        if (pp==0 && op==0xf2) return vex("andn",w?64:32);
        if (op==0xf5 && pp!=1) return vex(pp==0?"bzhi":pp==2?"pext":"pdep",w?64:32);
        if (op==0xf6 && pp==3) return vex("mulx",w?64:32);
        if (op==0xf7) {
            constexpr std::string_view names[]{"bextr","shlx","sarx","shrx"};
            return vex(names[pp],w?64:32);
        }
    }
    if (!wide && map==3 && pp==3 && op==0xf0 && reserved) return vex("rorx",w?64:32,1);
    return {"vex_unknown"};
}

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
            const bool reserved=(control&0x78)==0x78;
            if ((op==0x28 || op==0x29 || op==0x6f || op==0x7f) && !reserved)
                return {"vex_unknown"};
            if ((op==0x10 || op==0x11) && ((pp>=2 && width==256) ||
                ((!reserved) && (pp<=1 || at(p+1)<0xc0)))) return {"vex_unknown"};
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
                if (pp<=1) return vex(op==0x28?(pp?"vmovapd_load":"vmovaps_load"):
                                                 (pp?"vmovapd_store":"vmovaps_store"),width);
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
        return extra_vex_family(map,op,p==2?control&0x7f:control,at(p+1),vex);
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
