#pragma once
#include "archive_bindings.hpp"
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Nonlegacy NGG Vertex ABI, no embedded fetch offsets. Only link this
// position-only entry to a fragment stage with no parameter consumers.
// The draw must provide the original topology and vertex indices.
inline MetalStage vertex_msl(const ShaderRecompiler::RdnaProgram& program) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using F = RdnaInstructionFamily;
    using enum RdnaOpcode;
    using Arg = RdnaOperand;
    enum Value { unknown, counts, vertices, primitives, shifted, allocation, prim_shift, vertex_shift };
    std::array<Value, 108> scalar{};
    scalar[3] = counts;
    Value m0 = unknown;
    enum Phase { setup, allocated, prim_mask, exported, waited, body, position, finished };
    Phase phase = setup;
    std::array<std::string, 256> vgpr;
    vgpr[5] = "id";
    vgpr[8] = "inst";
    std::string params_msl = "uint id [[vertex_id]], uint inst [[instance_id]]";
    std::string msl;
    std::string result;
    std::vector<Read> reads;
    bool pending = false, ready = false;
    unsigned serial = 0, pc = 0, params = 0;
    unsigned opcode = 0;
    auto check = [&](bool ok) {
        if (!ok) throw std::runtime_error("unsupported vertex dataflow at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
    };
    auto sgpr = [&](Arg a) -> Value& {
        if (a.kind == K::VccLo) return scalar[106];
        if (a.kind == K::VccHi) return scalar[107];
        check(a.kind == K::ScalarRegister && a.reg < 106);
        return scalar[a.reg];
    };
    auto immediate = [](Arg a, unsigned n) {
        return (a.kind == K::IntegerInlineConstant || a.kind == K::LiteralConstant) && a.value == n;
    };
    auto reg = [&](Arg a) -> std::string& {
        check(a.kind == K::VectorRegister && a.reg < vgpr.size());
        return vgpr[a.reg];
    };
    auto read = [&](Arg a) {
        if (a.kind == K::IntegerInlineConstant || a.kind == K::FloatInlineConstant ||
            a.kind == K::LiteralConstant) return std::to_string(a.value) + "u";
        if (a.kind == K::VccLo) {
            check(ready);
            return "constants[" + std::to_string(reads.front().offset/4) + "]";
        }
        check(!reg(a).empty());
        return reg(a);
    };
    auto as_float = [&](Arg a) { return "as_type<float>(" + read(a) + ")"; };
    for (const auto& i : program.instructions) {
        opcode = static_cast<unsigned>(i.op);
        check(i.programCounter == pc && phase != finished && !i.clampResult && i.unsupportedReason.empty());
        const auto &a = i.source0, &b = i.source1, &c = i.source2, &d = i.destination;
        for (const auto& x : {a,b,c,i.source3,d})
            check(!x.absolute && !x.negate && !x.negateHi && !x.clamp && !x.omod &&
                  !x.opSel && !x.opSelHi && !x.dpp && !x.dpp8 && !x.explicitSdwaDst &&
                  !x.sdwaSext && x.sdwaSel == 6);
        // Track the two counts independently, including register reuse.
        // Primitive connectivity must be the unmodified input v0.
        switch (i.op) {
        case SInstPrefetch:
            check(phase == setup && a.value <= 31);
            break;
        case SBfeU32:
            check(phase == setup && sgpr(a) == counts && immediate(b, (8u << 16) | 8u));
            sgpr(d) = primitives;
            break;
        case SAndB32:
            check(phase == setup && sgpr(a) == counts && immediate(b, 255));
            sgpr(d) = vertices;
            break;
        case SLshlB32:
            check(phase == setup && sgpr(a) == primitives && immediate(b, 12));
            sgpr(d) = shifted;
            break;
        case SOrB32:
            check(phase == setup && d.kind == K::M0 &&
                  ((sgpr(a) == vertices && sgpr(b) == shifted) ||
                   (sgpr(b) == vertices && sgpr(a) == shifted)));
            m0 = allocation;
            break;
        case SSendmsg:
            check(phase == setup && m0 == allocation && immediate(a, 9));
            phase = allocated;
            break;
        case SSubI32:
            check(immediate(a, 64) && ((phase == allocated && sgpr(b) == primitives) ||
                  ((phase == exported || phase == waited) && sgpr(b) == vertices)));
            sgpr(d) = phase == allocated ? prim_shift : vertex_shift;
            break;
        case SLshrB64:
            check(d.kind == K::ExecLo && a.kind == K::IntegerInlineConstant &&
                  immediate(a, ~0u) && ((phase == allocated && sgpr(b) == prim_shift) ||
                  (phase == waited && sgpr(b) == vertex_shift)));
            phase = phase == allocated ? prim_mask : body;
            break;
        case SBufferLoadDword: {
            // Vertex user data begins at s8. Keep the bound buffer base
            // distinct from the SGPR number used by the instruction.
            check(phase == body && reads.empty() && a.kind == K::ScalarRegister &&
                  a.reg >= 8 && a.reg <= 36 && !(a.reg & 1) && d.kind == K::VccLo &&
                  i.dataDwordCount == 1 && !(i.rawWords[0] & 0x3e000u) &&
                  (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
            for (unsigned j = 0; j < 4; ++j) check(scalar[a.reg+j] == unknown);
            const unsigned slot = a.reg - 8;
            reads.push_back({slot, i.memoryOffset, 4});
            params_msl += ", const device uint* constants [[buffer(" + std::to_string(slot) + ")]]";
            pending = true;
            break;
        }
        case SWaitcnt:
            if (phase == body && pending) {
                check(immediate(a, 0xc07f));
                pending = false;
                ready = true;
                break;
            }
            check(phase == exported && immediate(a, 0xff0f)); // expcnt(0)
            phase = waited;
            break;
        case Exp:
            check(!i.exportIsCompressed && !i.exportValidMask);
            if (phase == prim_mask) {
                check(i.exportTarget == 20 && i.exportEnableMask == 1 && i.exportIsLast &&
                      a.kind == K::VectorRegister && a.reg == 0);
                phase = exported;
            } else {
                check(i.exportEnableMask == 15 && i.sourceCount == 4);
                for (auto src : {a,b,c,i.source3}) check(!reg(src).empty());
                if (phase == body) {
                    check(i.exportTarget == 12 && i.exportIsLast);
                    result = "float4(" + as_float(a) + ", " + as_float(b) + ", " +
                             as_float(c) + ", " + as_float(i.source3) + ")";
                    phase = position;
                } else {
                    check(phase == position && !i.exportIsLast && i.exportTarget == 32 + params);
                    ++params;
                }
            }
            break;
        case SEndpgm:
            check(phase == position && immediate(a, 0));
            phase = finished;
            break;
        default: {
            check(phase == body);
            // Reject all VOP3 ABS, OP_SEL, CLAMP, OMOD and NEG bits,
            // including reserved combinations ignored by the decoder.
            if (i.family == F::VOP3)
                check(!(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] & 0xf8000000u));
            std::string expr;
            if (i.family == F::VOP1 && i.op == VMovB32) expr = read(a);
            else if (i.family == F::VOP1 && i.op == VCvtF32U32)
                expr = "as_type<uint>(float(" + read(a) + "))";
            else if (i.family == F::VOP1 && i.op == VCvtF32I32)
                expr = "as_type<uint>(float(as_type<int>(" + read(a) + ")))";
            else if (i.family == F::VOP3 && i.op == VLshlAddU32)
                expr = "(" + read(a) + " << (" + read(b) + " & 31u)) + " + read(c);
            else if (i.family == F::VOP2 && i.op == VAndB32)
                expr = read(a) + " & " + read(b);
            else if (i.family == F::VOP2 && i.op == VLshrrevB32)
                expr = read(b) + " >> (" + read(a) + " & 31u)";
            else if (i.family == F::VOP3 && i.op == VMadF32) {
                // MAD rounds the product separately. Compile without fast math.
                auto product = "p" + std::to_string(serial);
                msl += "    float " + product + " = " + as_float(a) + " * " + as_float(b) + ";\n";
                expr = "as_type<uint>(" + product + " + " + as_float(c) + ")";
            } else check(false);
            auto name = "r" + std::to_string(serial++);
            msl += "    uint " + name + " = " + expr + ";\n";
            reg(d) = name;
        }
        }
        pc += i.wordCount * 4;
    }
    check(phase == finished && !pending);
    return {"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 archive_vertex(" +
            params_msl + ") {\n" + msl + "    return " + result + ";\n}\n", std::move(reads)};
}
} // namespace archive_graphics
