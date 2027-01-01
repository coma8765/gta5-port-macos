#pragma once

#include "archive_pixel_predicates.hpp"
#include "archive_smem.hpp"

namespace archive_graphics {
// A uniform VCCZ with one direct dword load per arm can select the
// index at execution time. Never add either arm to the eager bind list.
// An independent direct read must already own the slot, and its bound
// prefix (possibly extended by a later unconditional read) must cover
// both choices. Indirect descriptors bind exact spans, not prefixes.
struct PixelReadChoice {
    struct Word { unsigned dst; std::string name; };
    std::vector<Word> waiting;
    std::array<unsigned,32> required{};

    bool select(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                const std::string& bit, PixelPredicates& pred, ScalarMemory& sm,
                const PixelStageBuilder& stage, std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        const auto* a = FindInstructionAtProgramCounter(program,pc+4);
        const auto* jump = FindInstructionAtProgramCounter(program,pc+12);
        const auto* b = FindInstructionAtProgramCounter(program,pc+16);
        auto direct = [](const RdnaInstruction* i) {
            return i && i->op == O::SBufferLoadDword && i->wordCount == 2 &&
                   i->unsupportedReason.empty() && i->family == RdnaInstructionFamily::SMEM &&
                   i->source0.kind == RdnaOperandKind::ScalarRegister &&
                   (i->destination.kind == RdnaOperandKind::ScalarRegister ||
                    i->destination.kind == RdnaOperandKind::VccLo) &&
                   i->dataDwordCount == 1 && (i->rawWords[1] >> 25) == 125;
        };
        if (!direct(a) || !direct(b) || a->rawWords[0] != b->rawWords[0] ||
            !jump || jump->op != O::SBranch || jump->wordCount != 1 ||
            !jump->unsupportedReason.empty() || jump->branchTarget != pc+24 ||
            !FindInstructionAtProgramCounter(program,pc+24)) return false;
        const unsigned base = a->source0.reg, dst = pred.physical(a->destination);
        if (!sm.direct(base,4)) return false;
        const auto slot = std::ranges::find_if(stage.reads,[&](const Read& r) {
            return r.prefix() && r.sgpr == base;
        });
        if (slot == stage.reads.end()) return false;
        // Validate each encoding and its reaching definitions independently.
        for (auto* arm : {a,b}) {
            auto state = sm;
            std::vector<Read> reads;
            std::string args;
            scalar_load(state,reads,args,*arm,dst);
            required[base] = std::max(required[base],reads.front().offset+4);
        }
        for (const auto& word : waiting) require(word.dst != dst);
        pred.overwrite(dst,require);
        sm.invalidate(dst);
        const auto name = "p" + std::to_string(pc);
        body += "    uint " + name + " = b" + std::to_string(slot->slot) + "[(" + bit +
                ") ? " + std::to_string(a->memoryOffset/4) + "u : " +
                std::to_string(b->memoryOffset/4) + "u];\n";
        waiting.push_back({dst,name});
        return true;
    }

    void validate(const PixelStageBuilder& stage, auto require) const {
        for (unsigned base = 0; base < required.size(); ++base)
            if (required[base]) require(std::ranges::any_of(stage.reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == base && r.offset+r.bytes >= required[base];
            }));
    }
};

// Record a symbolic request only after proving the wave reaches this load.
// ScalarMemory checks the entire descriptor definition and pending words.
// bind() resolves the resulting parent chain against this draw's user bank
// and snapshots. No descriptor bytes are cached across requests.
inline bool pixel_scalar_read(const ShaderRecompiler::RdnaInstruction& i,
                              PixelPredicates& pred, ScalarMemory& sm,
                              PixelStageBuilder& stage, std::string& args, auto require) {
    using K = ShaderRecompiler::RdnaOperandKind;
    using Activity = PixelPredicates::Activity;
    switch (pred.activity()) {
    case Activity::inactive: return false;
    case Activity::unresolved:
        throw std::runtime_error("unproven pixel scalar read path at byte " +
                                 std::to_string(i.programCounter));
    case Activity::active: break;
    }
    const auto dst = pred.physical(i.destination);
    const auto count = i.dataDwordCount;
    require((i.destination.kind == K::ScalarRegister || i.destination.kind == K::VccLo ||
             i.destination.kind == K::VccHi) && count > 0 && count <= 16);
    scalar_load(sm,stage.reads,args,i,dst);
    for (unsigned n = 0; n < count; ++n) pred.overwrite(dst+n,require);
    return true;
}
}
