#pragma once
#include "archive_smem.hpp"
#include <string>

namespace archive_graphics {
// AnyPS5 7251c7a vMovrelsB32 uses the entire unsigned M0. Only accept
// in-range reads. Never truncate the offset or synthesize the v0 fallback.
struct RelativeSource {
    // Keep rejecting unrelated M0 writes, including overwritten definitions.
    bool unused = false;
    unsigned limit = 256;
    std::string index;

    void set(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm,
             auto read, auto check) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        using E = ScalarOffset;
        check(!unused && i.family == RdnaInstructionFamily::SOP1 && (i.rawWords[0] >> 8) == 0xbefc03 &&
              (i.source0.kind == K::IntegerInlineConstant || i.source0.kind == K::LiteralConstant ||
               i.source0.kind == K::ScalarRegister));
        unused = true;
        const auto proof = scalar_result(sm,i);
        const auto& terms = proof.terms;
        if (terms.size() == 1 && terms.front().op == E::literal) {
            limit = terms.front().value;
            index.clear();
            return;
        }
        // A final AND with a literal bounds even a runtime load. Snapshot
        // its SSA value at the move, before subsequent SGPR overwrites.
        check(terms.size() >= 3 && terms.back().op == E::bit_and &&
              terms[terms.size()-2].op == E::literal);
        limit = terms[terms.size()-2].value;
        check(limit < 8); // bound select expansion
        index = read(i.source0);
    }

    std::string select(const ShaderRecompiler::RdnaInstruction& i, auto get, auto check) {
        using namespace ShaderRecompiler;
        const auto base = i.source0.reg;
        check(i.family == RdnaInstructionFamily::VOP1 && i.wordCount == 1 &&
              i.source0.kind == RdnaOperandKind::VectorRegister &&
              i.destination.kind == RdnaOperandKind::VectorRegister &&
              base < 256 && limit < 256 - base);
        // Resolve every possible source before writing an aliasing destination.
        auto value = get(base + limit);
        if (!index.empty()) {
            for (unsigned n = limit; n-- > 0;)
                value = index + " == " + std::to_string(n) + "u ? " + get(base+n) + " : " + value;
        }
        unused = false;
        return value;
    }
};
}
