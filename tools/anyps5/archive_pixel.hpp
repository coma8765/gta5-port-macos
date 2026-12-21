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
    std::array<std::string,108> literals{};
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
            if (!literals.at(physical(operand)).empty()) return literals[physical(operand)];
            return sm.read(physical(operand));
        case K::LiteralConstant: case K::IntegerInlineConstant: case K::FloatInlineConstant:
            return std::to_string(operand.value) + "u";
        default: throw std::runtime_error("unsupported pixel operand at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
        }
    };
    auto plain = [](const RdnaOperand& op, bool fp_source=false, bool fp_dest=false) {
        return (fp_dest || !op.explicitSdwaDst) && !op.sdwaSext && op.sdwaSel == 6 &&
               !op.dpp && !op.dpp8 && (fp_source || (!op.negate && !op.absolute)) &&
               (fp_dest || !op.clamp) &&
               !op.opSel && !op.opSelHi && !op.negateHi && (!op.omod || (fp_dest && op.explicitSdwaDst && op.omod <= 3));
    };
    for (const auto& i : program.instructions) try {
        opcode = static_cast<unsigned>(i.op);
        require(i.programCounter == pc && !ended && (!exported || i.op == O::SEndpgm));
        const bool mad = i.op == O::VMadF32 || i.op == O::VFmaF32;
        const bool mac64 = i.op == O::VMacF32 && i.family == F::VOP3;
        const bool sdwa = i.destination.explicitSdwaDst;
        const bool mods = (mad && i.family == F::VOP3) || mac64 || sdwa;
        if (sdwa) {
            // Full DWORD only, no sign extension or lane rearrangement.
            require(i.wordCount == 2 && i.destination.sdwaDstUnused == 0 &&
                    (i.rawWords[0] & 511u) == 249 &&
                    !(i.rawWords[1] & (i.family == F::VOP1 ? 0xff400000u : 0x40400000u)));
            switch (i.op) {
            case O::VAddF32: case O::VSubF32: case O::VSubrevF32:
            case O::VMulF32: case O::VMinF32: case O::VMaxF32:
            case O::VExpF32: case O::VLogF32: break;
            default: require(false);
            }
        }
        require(i.unsupportedReason.empty() && !i.clampResult && plain(i.destination,false,mods) &&
                plain(i.source0,mods) && plain(i.source1,mods) && plain(i.source2,mods) && plain(i.source3));
        const auto dst = physical(i.destination);
        auto fp = [&](const RdnaOperand& operand) {
            std::string x = "as_type<float>(" + read(operand) + ")";
            if (operand.absolute) x = "abs(" + x + ")";
            return operand.negate ? "-" + x : x;
        };
        auto emit_float = [&](std::string value) {
            require(i.destination.kind == K::VectorRegister);
            // SDWA applies the output multiplier before saturation.
            switch (i.destination.omod) {
            case 1: value = "(" + value + ") * 2.0f"; break;
            case 2: value = "(" + value + ") * 4.0f"; break;
            case 3: value = "(" + value + ") * 0.5f"; break;
            }
            if (i.destination.clamp) value = "saturate(" + value + ")";
            const auto name = "r" + std::to_string(pc);
            body += "    uint " + name + " = as_type<uint>(" + value + ");\n";
            inputs.put(dst,name,require);
        };
        switch (i.op) {
        case O::SNop:
            require(i.family == F::SOPP && i.wordCount == 1 && (i.rawWords[0] & ~15u) == 0xbf800000u);
            break;
        case O::SInstPrefetch:
            // The instruction cache hint has no shader-visible result.
            // Accept only the GFX10 immediate forms covered by this profile.
            require(i.family == F::SOPP && i.wordCount == 1 &&
                    (i.rawWords[0] & 0xfffffffcu) == 0xbfa00000u);
            break;
        case O::SMovB32:
            if ((i.rawWords[0] & ~0x7f0000u) == 0xbe8003ffu) {
                require(i.source0.kind == K::LiteralConstant && (dst <= 101 || dst == 106 || dst == 107) &&
                        (dst < saved || dst > saved+1));
                sm.invalidate(dst);
                literals[dst] = read(i.source0);
                break;
            }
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
                literals[dst].clear();
                literals[dst+1].clear();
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
            for (unsigned n = 0; n < count; ++n) literals.at(dst+n).clear();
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
        case O::VSinF32: case O::VCosF32:
        case O::VFloorF32: case O::VFractF32: case O::VRcpF32:
        case O::VSqrtF32: case O::VRsqF32: case O::VLogF32: case O::VExpF32:
        case O::VCvtF32I32: {
            const auto src = i.rawWords[0] & 511u;
            require(i.family == F::VOP1 && (sdwa || src < 249 || src >= 255));
            const auto x = fp(i.source0);
            switch (i.op) {
            // RDNA trigonometric input is measured in turns.
            case O::VSinF32: emit_float("sinpi(2.0f * " + x + ")"); break;
            case O::VCosF32: emit_float("cospi(2.0f * " + x + ")"); break;
            case O::VFloorF32: emit_float("floor(" + x + ")"); break;
            case O::VFractF32: emit_float(x + " - floor(" + x + ")"); break;
            case O::VRcpF32: emit_float("1.0f / " + x); break;
            case O::VSqrtF32: emit_float("sqrt(" + x + ")"); break;
            case O::VRsqF32: emit_float("rsqrt(" + x + ")"); break;
            case O::VLogF32: emit_float("log2(" + x + ")"); break;
            case O::VExpF32: emit_float("exp2(" + x + ")"); break;
            case O::VCvtF32I32: emit_float("float(as_type<int>(" + read(i.source0) + "))"); break;
            default: require(false);
            }
            break;
        }
        case O::VMin3F32: case O::VMax3F32: {
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 27));
            const std::string fn = i.op == O::VMin3F32 ? "fmin" : "fmax";
            emit_float(fn + "(" + fn + "(" + fp(i.source0) + ", " + fp(i.source1) + "), " + fp(i.source2) + ")");
            break;
        }
        case O::VAddF32: case O::VSubF32: case O::VSubrevF32:
        case O::VMinF32: case O::VMaxF32: case O::VMulF32: case O::VMacF32:
        case O::VMadF32: case O::VFmaF32: case O::VMadmkF32: case O::VMadakF32: {
            const auto src = i.rawWords[0] & 511u;
            if (mac64) {
                // MAC reads its old destination. LLVM fills unused SRC2 with
                // inline zero (128); captured binaries also encode field zero.
                const auto unused = (i.rawWords[1] >> 18) & 511u;
                require(!(i.rawWords[0] & 0x7c00u) && !(i.rawWords[1] & 0x98000000u) &&
                        (unused == 0 || unused == 128));
            } else if (mad) {
                // VOP3: allow ABS, NEG and CLAMP only, not OP_SEL or OMOD.
                require(mods && !(i.rawWords[0] & 0x7800u) && !(i.rawWords[1] & 0x18000000u));
            } else {
                require(i.family == F::VOP2 && (sdwa || src < 249 || src >= 255));
            }
            require(i.destination.kind == K::VectorRegister);
            const auto x = fp(i.source0), y = fp(i.source1);
            std::string value;
            switch (i.op) {
            case O::VAddF32: value = x + " + " + y; break;
            case O::VSubF32: value = x + " - " + y; break;
            case O::VSubrevF32: value = y + " - " + x; break;
            case O::VMinF32: value = "fmin(" + x + ", " + y + ")"; break;
            case O::VMaxF32: value = "fmax(" + x + ", " + y + ")"; break;
            case O::VMulF32: value = x + " * " + y; break;
            default: {
                const auto z = fp(i.op == O::VMacF32 ? i.destination : i.source2);
                // AnyPS5 maps fused and separate MAC/MK/AK to the same
                // opcodes; use the GFX10 encoding to preserve rounding.
                const bool fused = i.op == O::VFmaF32 || (!mad && (i.opcodeId & 255u) >= 0x2b);
                value = fused ? "fma(" + x + ", " + y + ", " + z + ")" :
                                x + " * " + y + " + " + z;
                break;
            }
            }
            emit_float(value);
            break;
        }
        case O::VMovB32: case O::VBfrevB32: case O::VCvtPkrtzF16F32: {
            require(i.destination.kind == K::VectorRegister);
            const auto src = i.rawWords[0] & 511u;
            const bool simple = src < 249 || src >= 255; // no SDWA/DPP extensions
            std::string value = read(i.source0);
            if (i.op == O::VCvtPkrtzF16F32) {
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
