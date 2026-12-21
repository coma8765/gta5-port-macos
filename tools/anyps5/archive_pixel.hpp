#pragma once

#include "archive_bindings.hpp"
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
    std::array<std::string,256> vgpr{};
    std::array<std::string,106> sgpr{};
    std::array<bool,29> slots{};
    std::string args, body;
    bool pending = false, exported = false, ended = false, pack = false;
    unsigned pc = 0;
    unsigned opcode = 0;
    auto require = [&](bool ok) {
        if (!ok) throw std::runtime_error("unsupported pixel operation at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
    };
    auto read = [&](const RdnaOperand& operand) -> std::string {
        switch (operand.kind) {
        case K::VectorRegister:
            require(operand.reg < vgpr.size() && !vgpr[operand.reg].empty());
            return vgpr[operand.reg];
        case K::ScalarRegister:
            require(!pending && operand.reg < sgpr.size() && !sgpr[operand.reg].empty());
            return sgpr[operand.reg];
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
    for (const auto& i : program.instructions) {
        opcode = static_cast<unsigned>(i.op);
        require(i.programCounter == pc && !ended && (!exported || i.op == O::SEndpgm));
        require(i.unsupportedReason.empty() && !i.clampResult && plain(i.destination) &&
                plain(i.source0) && plain(i.source1) && plain(i.source2) && plain(i.source3));
        const auto dst = i.destination.reg;
        switch (i.op) {
        case O::SInstPrefetch:
            // The instruction cache hint has no shader-visible result.
            // Accept only the GFX10 immediate forms covered by this profile.
            require(i.family == F::SOPP && i.wordCount == 1 &&
                    (i.rawWords[0] & 0xfffffffcu) == 0xbfa00000u);
            break;
        case O::SBufferLoadDword: case O::SBufferLoadDwordx2: case O::SBufferLoadDwordx4:
        case O::SBufferLoadDwordx8: case O::SBufferLoadDwordx16: {
            const auto base = i.source0.reg, count = i.dataDwordCount;
            require(!pending && i.source0.kind == K::ScalarRegister && base < slots.size() &&
                    base % 2 == 0 && i.destination.kind == K::ScalarRegister &&
                    count > 0 && count <= 16 && dst <= sgpr.size() - count &&
                    !(i.rawWords[0] & 0x3e000u) && (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
            for (unsigned n = 0; n < 4; ++n) require(sgpr[base+n].empty());
            auto name = "b" + std::to_string(base);
            if (!slots[base]) {
                if (!args.empty()) args += ", ";
                args += "const device uint* " + name + " [[buffer(" + std::to_string(base) + ")]]";
                slots[base] = true;
            }
            result.reads.push_back({base,i.memoryOffset,4*count});
            for (unsigned n = 0; n < count; ++n)
                sgpr[dst+n] = name + "[" + std::to_string(i.memoryOffset/4+n) + "]";
            pending = true;
            break;
        }
        case O::SWaitcnt:
            require((i.rawWords[0] & 0x3f00u) == 0); // lgkmcnt(0)
            pending = false;
            break;
        case O::VMovB32: case O::VBfrevB32: case O::VCvtPkrtzF16F32: {
            require(i.destination.kind == K::VectorRegister && dst < vgpr.size());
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
            vgpr[dst] = "r" + std::to_string(pc);
            body += "    uint " + vgpr[dst] + " = " + value + ";\n";
            break;
        }
        case O::Exp:
            require(!pending && i.exportTarget == 0 && i.exportEnableMask == 15 &&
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
    result.source += "fragment float4 archive_pixel(" + args + ") {\n" + body + "}\n";
    return result;
}
}
