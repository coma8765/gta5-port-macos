#pragma once
#include "RdnaDecoder/RdnaProgram.hpp"
#include <array>

namespace archive_graphics {
// A guarded pair can use the first mandatory binding when the very next
// instruction after restore reads the identical bytes. The guard controls
// only the two vector results. No lane is asked to decide wave activity.
struct VertexExecLiteralPair {
    std::array<unsigned,2> literals;

    static VertexExecLiteralPair prove(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& load, unsigned saved, unsigned target,
            auto check) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const unsigned pc = load.programCounter, base = load.source0.reg;
        check(pc >= 8 && target == pc+44 && !(base % 4));
        const auto* save = at(pc-8);
        const auto* branch = at(pc-4);
        const auto* restore = at(target);
        const auto* next = at(target+4);
        check(save && save->op == SAndSaveexecB64 && save->wordCount == 1 &&
              save->rawWords[0] == (0xbe80246au | (saved << 16)) &&
              branch && branch->op == SCbranchExecz && branch->branchTarget == target &&
              restore && restore->op == SMovB64 && restore->wordCount == 1 &&
              restore->rawWords[0] == (0xbefe0400u | saved));
        check(next && next->op == SBufferLoadDwordx2 && next->wordCount == 2 &&
              next->destination.kind == K::ScalarRegister &&
              next->rawWords[0] == (0xf4240000u | (saved << 6) | (base >> 1)) &&
              next->rawWords[1] == load.rawWords[1]);
        const auto* wait = at(pc+24);
        check(wait && wait->op == SWaitcnt && wait->wordCount == 1 &&
              wait->rawWords[0] == 0xbf8cc07fu);
        VertexExecLiteralPair pair{};
        for (unsigned j = 0; j < 2; ++j) {
            const auto* literal = at(pc+8+8*j);
            const auto* product = at(pc+28+8*j);
            check(literal && literal->op == SMovB32 && literal->wordCount == 2 &&
                  literal->destination.kind == K::ScalarRegister &&
                  literal->source0.kind == K::LiteralConstant);
            const unsigned r = literal->destination.reg;
            check(r < 106 && (r < saved || r >= saved+2) && (r < base || r >= base+4) &&
                  literal->rawWords[0] == (0xbe8003ffu | (r << 16)));
            pair.literals[j] = r;
            // Full-word SDWA multiply, literal SGPR times retired VCC half.
            check(product && product->op == VMulF32 && product->wordCount == 2 &&
                  (product->rawWords[0] & ~0x01fe0000u) == (0x100000f9u | ((106+j) << 9)) &&
                  product->rawWords[1] == (0x86860600u | r));
        }
        check(pair.literals[0] != pair.literals[1]);
        return pair;
    }
};
}
