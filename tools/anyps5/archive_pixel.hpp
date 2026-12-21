#pragma once

#include "archive_pixel_inputs.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <array>
#include <stdexcept>
#include <string>
#include <vector>

namespace archive_graphics {
// Operate on bits until the MRT conversion. In particular a packed half
// pair is not a float, and must survive moves through both register files.
inline MetalStage pixel_msl(const ShaderRecompiler::RdnaProgram& program, unsigned mode) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using O = RdnaOpcode;
    using F = RdnaInstructionFamily;
    MetalStage result;
    PixelInputs inputs;
    ScalarMemory sm(0);
    unsigned saved = 128;
    bool wqm = false;
    std::string args, body;
    bool pending = false, exported = false, ended = false, pack = false;
    unsigned pc = 0;
    unsigned opcode = 0;
    auto physical = [](const RdnaOperand& operand) {
        if (operand.kind == K::VccLo) return 106u;
        if (operand.kind == K::VccHi) return 107u;
        return operand.reg;
    };
    auto require = [&](bool ok) {
        if (!ok) throw std::runtime_error("unsupported pixel operation at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
    };
    auto read = [&](const RdnaOperand& operand) -> std::string {
        switch (operand.kind) {
        case K::VectorRegister:
            if ((operand.reg == 2 || operand.reg == 3) && inputs.regs[operand.reg].empty()) {
                require(!inputs.partial[operand.reg]);
                result.position = true;
                return operand.reg == 2 ? "as_type<uint>(position.x)" : "as_type<uint>(position.y)";
            }
            return inputs.get(operand.reg,require);
        case K::VccLo: case K::VccHi: case K::ScalarRegister:
            return sm.read(physical(operand));
        case K::LiteralConstant: case K::IntegerInlineConstant: case K::FloatInlineConstant:
            return std::to_string(operand.value) + "u";
        default: throw std::runtime_error("unsupported pixel operand at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
        }
    };
    auto plain = [](const RdnaOperand& op) {
        return !op.explicitSdwaDst && !op.sdwaSext && op.sdwaSel == 6 &&
               !op.dpp && !op.dpp8 && !op.negate && !op.absolute && !op.clamp &&
               !op.opSel && !op.opSelHi && !op.negateHi && !op.omod;
    };
    for (const auto& i : program.instructions) try {
        opcode = static_cast<unsigned>(i.op);
        require(i.programCounter == pc && !ended && (!exported || i.op == O::SEndpgm));
        require(i.unsupportedReason.empty() && !i.clampResult && plain(i.destination) &&
                plain(i.source0) && plain(i.source1) && plain(i.source2) && plain(i.source3));
        const auto dst = physical(i.destination);
        switch (i.op) {
        case O::SInstPrefetch:
            // The instruction cache hint has no shader-visible result.
            // Accept only the GFX10 immediate forms covered by this profile.
            require(i.family == F::SOPP && i.wordCount == 1 &&
                    (i.rawWords[0] & 0xfffffffcu) == 0xbfa00000u);
            break;
        case O::SMovB32:
            require((i.rawWords[0] >> 8) == 0xbefc03 && result.m0 == 128 &&
                    i.source0.kind == K::ScalarRegister && sm.direct(i.source0.reg,1));
            result.m0 = i.source0.reg;
            break;
        case O::SMovB64:
            // Branchless whole-quad region for implicit texture derivatives.
            // Protect the saved pair from reads and clobber until restore.
            if ((i.rawWords[0] & ~0x7f0000u) == 0xbe80047e) {
                require(saved == 128 && !(dst & 1) && (dst <= 100 || dst == 106));
                sm.invalidate(dst);
                sm.invalidate(dst+1);
                saved = dst;
            } else {
                require(i.rawWords[0] == (0xbefe0400u | saved) && wqm);
                wqm = false;
                saved = 128;
            }
            break;
        case O::SWqmB64:
            require(i.rawWords[0] == 0xbefe0a7e && saved != 128 && !wqm);
            wqm = true;
            break;
        case O::VInterpP1F32: case O::VInterpP2F32: case O::VInterpMovF32:
            inputs.interpolate(i,result,require);
            break;
        case O::ImageSample: case O::ImageSampleLz:
            inputs.sample(i,result,body,wqm,sm,require);
            break;
        case O::SLoadDword: case O::SLoadDwordx2: case O::SLoadDwordx4:
        case O::SLoadDwordx8: case O::SLoadDwordx16:
        case O::SBufferLoadDword: case O::SBufferLoadDwordx2: case O::SBufferLoadDwordx4:
        case O::SBufferLoadDwordx8: case O::SBufferLoadDwordx16: {
            const auto base = i.source0.reg, count = i.dataDwordCount;
            require(i.source0.kind == K::ScalarRegister &&
                    (i.destination.kind == K::ScalarRegister || i.destination.kind == K::VccLo ||
                     i.destination.kind == K::VccHi) && count > 0 && count <= 16 &&
                    (dst+count <= saved || dst >= saved+2) &&
                    !(i.rawWords[0] & 0x3e000u) && (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
            sm.load(result.reads,args,i.opcodeId >= 8,base,dst,count,i.memoryOffset);
            pending = true;
            break;
        }
        case O::SWaitcnt:
            if (!(i.rawWords[0] & 0x3f00u)) { // lgkmcnt(0)
                sm.wait();
                pending = false;
            }
            inputs.wait((i.rawWords[0] & 15u) | ((i.rawWords[0] >> 10) & 48u));
            break;
        case O::VMacF32: case O::VMulF32:
        case O::VMovB32: case O::VBfrevB32: case O::VCvtPkrtzF16F32: {
            require(i.destination.kind == K::VectorRegister);
            const auto src = i.rawWords[0] & 511u;
            const bool simple = src < 249 || src >= 255; // no SDWA/DPP extensions
            std::string value = read(i.source0);
            if (i.op == O::VMulF32 || i.op == O::VMacF32) {
                require(i.family == F::VOP2 && simple);
                value = "as_type<float>(" + value + ") * as_type<float>(" + read(i.source1) + ")";
                if (i.op == O::VMacF32) value += " + as_type<float>(" + read(i.destination) + ")";
                value = "as_type<uint>(" + value + ")";
            } else if (i.op == O::VCvtPkrtzF16F32) {
                // Only unmodified VOP2 and VOP3 encodings.
                require((i.family == F::VOP2 && simple) ||
                        (i.family == F::VOP3 && (i.rawWords[0] >> 8) == 0xd52f00u &&
                         !(i.rawWords[1] >> 18)));
                value = "pack_rtz(" + value + ") | (pack_rtz(" + read(i.source1) + ") << 16)";
                pack = true;
            } else {
                require(i.family == F::VOP1 && simple);
                if (i.op == O::VBfrevB32) value = "reverse_bits(" + value + ")";
            }
            inputs.put(dst,"r" + std::to_string(pc),require);
            body += "    uint " + inputs.regs[dst] + " = " + value + ";\n";
            break;
        }
        case O::Exp:
            require(saved == 128 && !pending && i.exportTarget == 0 && i.exportEnableMask == 15 &&
                    i.exportIsLast && i.exportValidMask);
            if (i.exportIsCompressed) {
                require(mode == 4);
                body += "    return float4(float2(as_type<half2>(" + read(i.source0) +
                        ")), float2(as_type<half2>(" + read(i.source1) + ")));\n";
            } else {
                require(mode == 9);
                body += "    return as_type<float4>(uint4(" + read(i.source0) + ", " +
                        read(i.source1) + ", " + read(i.source2) + ", " + read(i.source3) + "));\n";
            }
            exported = true;
            break;
        case O::SEndpgm:
            require(exported && i.rawWords[0] == 0xbf810000u);
            ended = true;
            break;
        default: require(false);
        }
        pc += 4*i.wordCount;
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) == "unsupported scalar memory dataflow")
            throw std::runtime_error("unsupported pixel scalar dataflow at byte " + std::to_string(pc) +
                                     " (RDNA op " + std::to_string(opcode) + ")");
        throw;
    }
    require(ended);
    result.source = "#include <metal_stdlib>\nusing namespace metal;\n";
    // RTZ saturates finite overflow to the largest finite half. Preserve
    // signed zero, infinities and the high payload bits of quieted NaNs.
    if (pack) result.source += R"(
inline uint pack_rtz(uint bits) {
    uint sign = (bits >> 16) & 0x8000u;
    uint e = (bits >> 23) & 255u;
    uint m = bits & 0x7fffffu;
    if (e == 255u) return sign | 0x7c00u | (m ? 0x200u | (m >> 13) : 0u);
    if (e > 142u) return sign | 0x7bffu;
    if (e >= 113u) return sign | ((e-112u) << 10) | (m >> 13);
    if (e < 103u) return sign;
    return sign | ((m | 0x800000u) >> (126u-e));
}
)";
    inputs.finish(result,args,require);
    result.source += "fragment float4 archive_pixel(" + args + ") {\n    #pragma clang fp contract(off)\n" + body + "}\n";
    return result;
}
}
