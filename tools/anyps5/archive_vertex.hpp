#pragma once
#include "archive_vector_memory.hpp"
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Nonlegacy NGG Vertex ABI, no embedded fetch offsets. The pixel stage
// must consume only components supplied in the varying masks.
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
    MetalStage stage;
    VectorMemory vm;
    bool pending = false;
    ScalarMemory sm(8);
    std::array<std::string, 108> literals{}, masks{};
    auto overwrite = [&](unsigned dst) {
        literals.at(dst).clear();
        masks.at(dst & ~1u).clear();
    };
    std::array<unsigned, 32> varying_masks{};
    std::string fields, attributes;
    unsigned serial = 0, pc = 0, params = 0;
    unsigned opcode = 0;
    auto check = [&](bool ok) {
        if (!ok) throw std::runtime_error("unsupported vertex dataflow at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
    };
    auto physical = [&](Arg a) -> unsigned {
        if (a.kind == K::VccLo) return 106;
        if (a.kind == K::VccHi) return 107;
        check(a.kind == K::ScalarRegister && a.reg < 106);
        return a.reg;
    };
    auto sgpr = [&](Arg a) -> Value& {
        return scalar[physical(a)];
    };
    auto assign = [&](Arg a, Value value) {
        sm.invalidate(physical(a));
        sgpr(a) = value;
    };
    auto immediate = [](Arg a, unsigned n) {
        return (a.kind == K::IntegerInlineConstant || a.kind == K::LiteralConstant) && a.value == n;
    };
    auto reg = [&](Arg a) -> std::string& {
        check(a.kind == K::VectorRegister && a.reg < vgpr.size() && !vm.pending[a.reg]);
        return vgpr[a.reg];
    };
    auto read = [&](Arg a) {
        if (a.kind == K::IntegerInlineConstant || a.kind == K::FloatInlineConstant ||
            a.kind == K::LiteralConstant) return std::to_string(a.value) + "u";
        if (a.kind == K::VccLo || a.kind == K::VccHi || a.kind == K::ScalarRegister)
            return literals[physical(a)].empty() ? sm.read(physical(a)) : literals[physical(a)];
        check(!reg(a).empty());
        return reg(a);
    };
    auto as_float = [&](Arg a) { return "as_type<float>(" + read(a) + ")"; };
    for (const auto& i : program.instructions) try {
        opcode = static_cast<unsigned>(i.op);
        check(i.programCounter == pc && phase != finished && !i.clampResult && i.unsupportedReason.empty());
        const auto &a = i.source0, &b = i.source1, &c = i.source2, &d = i.destination;
        for (const auto& x : {a,b,c,i.source3,d})
            check(!x.absolute && !x.negate && !x.negateHi && !x.clamp && !x.omod &&
                  !x.opSel && !x.opSelHi && !x.dpp && !x.dpp8 && (!x.explicitSdwaDst ||
                  ((i.op == VSubF32 || i.op == VCmpEqU32 || i.op == VCndmaskB32) &&
                   (i.rawWords[0] & 511) == 249)) &&
                  !x.sdwaSext && x.sdwaSel == 6);
        // Track the two counts independently, including register reuse.
        // Primitive connectivity must be the unmodified input v0.
        switch (i.op) {
        case SNop:
            check(i.family == F::SOPP && i.wordCount == 1 && (i.rawWords[0] & ~15u) == 0xbf800000u);
            break;
        case VNop:
            check(i.family == F::VOP1 && i.wordCount == 1 && i.rawWords[0] == 0x7e000000u);
            break;
        case SInstPrefetch:
            check(phase == setup && a.value <= 31);
            break;
        case SBfeU32:
            check(phase == setup && sgpr(a) == counts && immediate(b, (8u << 16) | 8u));
            assign(d, primitives);
            break;
        case SAndB32:
            check(phase == setup && sgpr(a) == counts && immediate(b, 255));
            assign(d, vertices);
            break;
        case SLshlB32:
            check(phase == setup && sgpr(a) == primitives && immediate(b, 12));
            assign(d, shifted);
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
            assign(d, phase == allocated ? prim_shift : vertex_shift);
            break;
        case SLshrB64:
            check(d.kind == K::ExecLo && a.kind == K::IntegerInlineConstant &&
                  immediate(a, ~0u) && ((phase == allocated && sgpr(b) == prim_shift) ||
                  (phase == waited && sgpr(b) == vertex_shift)));
            phase = phase == allocated ? prim_mask : body;
            break;
        case SMovB32: {
            check(phase == body && i.family == F::SOP1 &&
                  (a.kind == K::IntegerInlineConstant || a.kind == K::LiteralConstant ||
                   a.kind == K::FloatInlineConstant));
            const unsigned dst = physical(d);
            sm.invalidate(dst);
            overwrite(dst);
            literals[dst] = read(a);
            break;
        }
        case VCmpEqU32: {
            // Only lane-local CNDMASK consumers. Reserve both halves so
            // no SGPR read can observe this predicate as a scalar value.
            check(phase == body && i.family == F::VOPC);
            if ((i.rawWords[0] & 511) == 249)
                check((i.rawWords[1] & 0xffff8000u) == 0x06868000u);
            const auto dst = physical(d);
            check(!(dst & 1));
            auto comparison = read(a) + " == " + read(b);
            for (auto word : {dst, dst+1}) {
                sm.invalidate(word);
                overwrite(word);
            }
            masks[dst] = comparison;
            break;
        }
        case SLoadDword: case SLoadDwordx2: case SLoadDwordx4:
        case SLoadDwordx8: case SLoadDwordx16:
        case SBufferLoadDword: case SBufferLoadDwordx2: case SBufferLoadDwordx4:
        case SBufferLoadDwordx8: case SBufferLoadDwordx16: {
            // SMEM immediate byte offset and null SOFFSET only.
            check(phase == body && a.kind == K::ScalarRegister && !(a.reg & 1) &&
                  !(i.rawWords[0] & 0x3e000u) && (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
            const bool buffer = i.op >= SBufferLoadDword && i.op <= SBufferLoadDwordx16;
            sm.load(stage.reads, params_msl, buffer, a.reg, physical(d), i.dataDwordCount, i.memoryOffset);
            for (unsigned j = 0; j < i.dataDwordCount; ++j) overwrite(physical(d)+j);
            pending = true;
            break;
        }
        case ImageLoad:
        case BufferLoadDword: case BufferLoadDwordx2: case BufferLoadDwordx3:
        case BufferLoadDwordx4: case BufferLoadFormatX: case BufferLoadFormatXyzw: {
            check(phase == body);
            auto get = [&](unsigned r) {
                check(r < vgpr.size() && !vm.pending[r] && !vgpr[r].empty());
                return vgpr[r];
            };
            auto put = [&](unsigned r, auto x) {
                check(r < vgpr.size() && !vm.pending[r]);
                vgpr[r] = std::move(x);
            };
            if (i.op == ImageLoad) vm.image_load(i,stage,msl,sm,get,put,check);
            else vm.buffer_load(i,stage,msl,sm,get,put,check);
            break;
        }
        case SWaitcnt:
            if (phase == body && (pending || vm.issued != vm.retired)) {
                if (!(i.rawWords[0] & 0x3f00u)) {
                    pending = false;
                    sm.wait();
                }
                vm.wait((i.rawWords[0] & 15u) | ((i.rawWords[0] >> 10) & 48u));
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
                    check(params < varying_masks.size());
                    varying_masks[params] = i.exportEnableMask;
                    auto n = std::to_string(params++);
                    fields += "    float4 attr" + n + " [[user(locn" + n + ")]];\n";
                    attributes += ", float4(" + as_float(a) + ", " + as_float(b) + ", " +
                                  as_float(c) + ", " + as_float(i.source3) + ")";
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
            else if (i.family == F::VOP2 && i.op == VLshlrevB32)
                expr = read(b) + " << (" + read(a) + " & 31u)";
            else if (i.family == F::VOP2 && i.op == VAddNcU32)
                expr = read(a) + " + " + read(b);
            else if (i.family == F::VOP2 && i.op == VSubNcU32)
                expr = read(a) + " - " + read(b);
            else if (i.family == F::VOP3 && i.op == VMulHiU32)
                expr = "mulhi(" + read(a) + ", " + read(b) + ")";
            else if (i.family == F::VOP3 && i.op == VBfeU32)
                expr = "(" + read(a) + " >> (" + read(b) + " & 31u)) & ((1u << (" +
                       read(c) + " & 31u)) - 1u)";
            else if ((i.family == F::VOP2 || i.family == F::VOP3) && i.op == VCndmaskB32) {
                if (i.family == F::VOP2 && (i.rawWords[0] & 511) == 249)
                    check((i.rawWords[1] & ~255u) == 0x86860600u);
                const auto predicate = i.family == F::VOP3 ? physical(c) : 106u;
                check(!masks[predicate].empty());
                expr = "(" + masks[predicate] + ") ? " + read(b) + " : " + read(a);
            } else if (i.family == F::VOP2 && i.op == VSubF32) {
                // Whole-DWORD scalar SDWA operands, no modifiers.
                if ((i.rawWords[0] & 511) == 249)
                    check((i.rawWords[1] & ~255u) == 0x86860600u);
                expr = "as_type<uint>(" + as_float(a) + " - " + as_float(b) + ")";
            } else if (i.family == F::VOP3 && i.op == VMadF32) {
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
    } catch (const ScalarMemory::DataflowError&) {
        throw std::runtime_error("unsupported vertex scalar dataflow at byte " + std::to_string(pc) +
                                 " (RDNA op " + std::to_string(opcode) + ")");
    }
    check(phase == finished && !pending && vm.issued == vm.retired);
    vm.textures(stage,params_msl);
    vm.buffers(stage,params_msl,check);
    std::string source = "#include <metal_stdlib>\nusing namespace metal;\n";
    if (params) {
        source += "struct ArchiveVertexOut {\n    float4 pos [[position]];\n" + fields +
                  "};\nvertex ArchiveVertexOut ";
        result = "ArchiveVertexOut{" + result + attributes + "}";
    } else source += "vertex float4 ";
    source += "archive_vertex(" + params_msl + ") {\n" + msl + "    return " + result + ";\n}\n";
    stage.source = std::move(source);
    stage.varyings = varying_masks;
    return stage;
}
} // namespace archive_graphics
