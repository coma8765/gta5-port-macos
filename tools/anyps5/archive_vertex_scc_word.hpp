#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// A private VCC_LO word with a single consumer. No request is appended:
// even on the SCC0 bypass, the complete prefix must already be bound.
struct VertexSccWord {
    unsigned wait_pc, slot, index;

    static std::optional<VertexSccWord> prove(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& load, unsigned join, const ScalarMemory& sm,
            std::span<const Read> reads, std::span<const unsigned> unconditional) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        const unsigned pc = load.programCounter, base = load.source0.reg;
        if (pc < 12 || load.op != SBufferLoadDword || load.wordCount != 2 ||
            load.destination.kind != K::VccLo || load.dataDwordCount != 1 ||
            load.source0.kind != K::ScalarRegister || base % 4 || !sm.direct(base,4) ||
            load.rawWords[0] != (0xf4201a80u | (base >> 1)) ||
            (load.rawWords[1] & 0xfff00003u) != 0xfa000000u ||
            load.memoryOffset != (load.rawWords[1] & 0xfffffu)) return {};

        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto move = [](const RdnaInstruction* i) {
            return i && i->op == VMovB32 && i->wordCount == 1 &&
                   i->source0.kind == K::VectorRegister && i->destination.kind == K::VectorRegister;
        };
        const auto* branch = at(pc-8);
        if (!branch || branch->op != SCbranchScc0 || branch->wordCount != 1 ||
            branch->branchTarget != join || !at(join) || !move(at(pc-4))) return {};

        // Require a single straight-line entry. The translator already read
        // both operands at the compare, so later register reuse is harmless.
        const RdnaInstruction* writer = nullptr;
        for (const auto& i : program.instructions) {
            if (IsBranchOpcode(i.op) &&
                (i.programCounter < pc-8 || i.branchTarget <= i.programCounter)) return {};
            if (i.programCounter >= pc-8) continue;
            switch (i.op) {
            case SWaitcnt: case BufferLoadFormatXyz: case BufferLoadFormatXyzw:
            case VAddF32: case VMulF32: case VMacF32: case VMadF32:
            case VAddNcU32: case VLshlAddU32: case VMovB32: break;
            default: writer = &i;
            }
        }
        if (!writer || writer->op != SCmpGtU32 || writer->wordCount != 1 ||
            writer->source0.kind != K::ScalarRegister ||
            writer->rawWords[0] != (0xbf088000u | writer->source0.reg)) return {};

        // No read, write or exit can intervene before lgkmcnt(0). Only
        // the two canonical unsigned nonzero tests can consume the word.
        unsigned wait = pc+8;
        while (wait < join && move(at(wait))) wait += 4;
        if (wait >= join || join-wait <= 12) return {};
        const auto* drain = at(wait);
        const auto* test = at(wait+4);
        const auto* inner = at(wait+8);
        if (!drain || drain->op != SWaitcnt || drain->wordCount != 1 ||
            drain->rawWords[0] != 0xbf8cc07fu || !test || test->wordCount != 1 ||
            !((test->op == SCmpGtU32 && test->rawWords[0] == 0xbf08806au) ||
              (test->op == SCmpLgU32 && test->rawWords[0] == 0xbf076a80u)) ||
            !inner || inner->op != SCbranchScc0 || inner->wordCount != 1 ||
            inner->branchTarget <= wait+12 || inner->branchTarget > join ||
            !at(inner->branchTarget)) return {};

        for (unsigned n : unconditional) {
            if (n >= reads.size()) return {};
            const auto& r = reads[n];
            if (r.prefix() && r.parent == -1 && !r.program && !r.parent_word &&
                r.sgpr == base-8 && uint64_t(r.offset)+r.bytes >= load.memoryOffset+4)
                return VertexSccWord{wait,r.slot,load.memoryOffset/4};
        }
        return {};
    }
};
}
