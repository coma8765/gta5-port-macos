#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Capture inputs before the destination is invalidated, including in-place
// shifts and adds. Unsupported or lane-dependent definitions stay unknown.
inline ScalarOffset scalar_result(const ScalarMemory& sm, const ShaderRecompiler::RdnaInstruction& i,
                                  const ScalarOffset& condition = {}) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using enum RdnaOpcode;
    using E = ScalarOffset;
    auto operand = [&](const RdnaOperand& a) -> E {
        switch (a.kind) {
        case K::IntegerInlineConstant: case K::LiteralConstant: case K::FloatInlineConstant:
            return {{{E::literal,a.value}}};
        case K::VccLo: return sm.value(106);
        case K::VccHi: return sm.value(107);
        case K::ScalarRegister: return sm.value(a.reg);
        default: return {};
        }
    };
    auto binary = [&](E::Op op) {
        return E::combine(op,operand(i.source0),operand(i.source1));
    };
    switch (i.op) {
    case SMovB32: case SMovkI32: return operand(i.source0);
    case SCmpEqU32: return binary(E::equal);
    case SCmpLgU32: return binary(E::unequal);
    case SCselectB32: return E::three(E::select,condition,operand(i.source0),operand(i.source1));
    case SBfmB32:
        if (i.source0.kind == K::IntegerInlineConstant && i.source1.kind == K::IntegerInlineConstant)
            return {{{E::literal,((1u << (i.source0.value & 31u))-1u) << (i.source1.value & 31u)}}};
        return {};
    case SBfeU32: {
        const auto field = i.source1.value;
        const auto start = field & 31u, width = (field >> 16) & 127u;
        if (i.source1.kind != K::LiteralConstant || !width || width > 32-start) return {};
        return E::combine(E::bit_and,E::combine(E::shr,operand(i.source0),{{{E::literal,start}}}),
                          {{{E::literal,~0u >> (32-width)}}});
    }
    case SLshl1AddU32: case SLshl2AddU32: case SLshl3AddU32: case SLshl4AddU32: {
        const unsigned shift = i.op == SLshl1AddU32 ? 1 : i.op == SLshl2AddU32 ? 2 :
                               i.op == SLshl3AddU32 ? 3 : 4;
        return E::combine(E::add,E::combine(E::shl,operand(i.source0),{{{E::literal,shift}}}),operand(i.source1));
    }
    case SAndB32: return binary(E::bit_and);
    case SOrB32: return binary(E::bit_or);
    case SLshlB32: return binary(E::shl);
    case SLshrB32: return binary(E::shr);
    case SAddI32: return binary(E::add);
    case SSubI32: return binary(E::sub);
    case SMulI32: return binary(E::mul);
    default: return {};
    }
}

inline void scalar_load(ScalarMemory& sm, std::vector<Read>& reads, std::string& args,
                        const ShaderRecompiler::RdnaInstruction& i, unsigned dst, bool pair_tables = false) {
    using K = ShaderRecompiler::RdnaOperandKind;
    const unsigned offset = i.rawWords[1] >> 25;
    // The decoder permits VCC as a raw address pair, never a four-word V#.
    const bool buffer = i.opcodeId >= 8;
    const bool vcc = !buffer && i.source0.kind == K::VccLo;
    if ((!vcc && i.source0.kind != K::ScalarRegister) || (i.rawWords[0] & 0x3e000u) ||
        (i.rawWords[1] & 0x1e00003u) || (offset == 125 && int32_t(i.memoryOffset) < 0))
        throw ScalarMemory::DataflowError();
    sm.load(reads,args,buffer,vcc ? 106 : i.source0.reg,dst,i.dataDwordCount,i.memoryOffset,offset,pair_tables);
}
}
