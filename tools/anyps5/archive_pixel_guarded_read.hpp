#pragma once

#include "archive_pixel_exec_descriptor_272.hpp"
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

    static bool direct(const ShaderRecompiler::RdnaInstruction* i) {
        using namespace ShaderRecompiler;
        return i && i->op == RdnaOpcode::SBufferLoadDword && i->wordCount == 2 &&
               i->unsupportedReason.empty() && i->family == RdnaInstructionFamily::SMEM &&
               i->source0.kind == RdnaOperandKind::ScalarRegister &&
               (i->destination.kind == RdnaOperandKind::ScalarRegister ||
                i->destination.kind == RdnaOperandKind::VccLo) &&
               i->dataDwordCount == 1 && (i->rawWords[1] >> 25) == 125;
    }

    bool select(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                const std::string& bit, PixelPredicates& pred, ScalarMemory& sm,
                const PixelStageBuilder& stage, std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        const auto* a = FindInstructionAtProgramCounter(program,pc+4);
        const auto* jump = FindInstructionAtProgramCounter(program,pc+12);
        const auto* b = FindInstructionAtProgramCounter(program,pc+16);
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

    // Reuse only a mandatory direct prefix. Validate the instruction on
    // scratch state so neither the binding plan nor its extent can grow.
    void covered(const ShaderRecompiler::RdnaInstruction& i, const std::string& keep,
                 const PixelRequest* draw, PixelPredicates& pred, ScalarMemory& sm,
                 const PixelStageBuilder& stage, std::string& body, auto require) {
        require(sm.direct(i.source0.reg,4));
        const unsigned dst = pred.physical(i.destination);
        auto state = sm;
        std::vector<Read> reads;
        std::string args;
        scalar_load(state,reads,args,i,dst);
        const auto& word = reads.front();
        const auto owner = std::ranges::find_if(stage.reads,[&](const Read& r) {
            return r.prefix() && r.sgpr == word.sgpr && r.offset+r.bytes >= word.offset+word.bytes;
        });
        require(owner != stage.reads.end());
        if (draw) archive_graphics::bind(std::span(&*owner,1),draw->users,draw->memory);
        for (unsigned n = 0; n < i.dataDwordCount; ++n) {
            pred.overwrite(dst+n,require);
            sm.invalidate(dst+n);
            auto name = "p" + std::to_string(i.programCounter);
            if (i.dataDwordCount > 1) name += "_" + std::to_string(n);
            body += "    uint " + name + " = " + keep + " ? b" + std::to_string(owner->slot) +
                    "[" + std::to_string(word.offset/4+n) + "] : 0u;\n";
            waiting.push_back({dst+n,name});
        }
    }

    // Both terminal filters may reject every lane. Only reuse a prefix
    // already required before either filter. A larger snapshot alone does
    // not increase the bytes uploaded by bind(). The remaining path is
    // lane-local, so discarded helpers need no value from this load.
    void filtered(const ShaderRecompiler::RdnaInstruction& i, const std::string& keep,
                  const PixelRequest& request, PixelPredicates& pred, ScalarMemory& sm,
                  const PixelStageBuilder& stage, std::string& body, auto require) {
        require(direct(&i));
        covered(i,keep,&request,pred,sm,stage,body,require);
    }

    static bool before_drain(const ShaderRecompiler::RdnaInstruction& i) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using F = RdnaInstructionFamily;
        if (i.op == O::SWaitcnt)
            return i.family == F::SOPP && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu;
        if (i.destination.kind != RdnaOperandKind::VectorRegister ||
            (i.family != F::VOP1 && i.family != F::VOP2 && i.family != F::VOP3)) return false;
        switch (i.op) {
        case O::VMulF32: case O::VMadF32: case O::VMacF32: case O::VRsqF32:
        case O::VRcpF32: case O::VLogF32: case O::VExpF32: case O::VMed3F32:
        case O::VFloorF32: return true;
        default: return false;
        }
    }

    // check_complement verified both EXECZ targets and the saved quad.
    // A lane bit gates local uses only. It cannot decide a wave branch.
    // bind() requires the entire prefix on every draw, even on the bypass.
    void retained(const ShaderRecompiler::RdnaProgram& program,
                  const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
                  ScalarMemory& sm, const PixelStageBuilder& stage, std::string& body, auto require) {
        using namespace ShaderRecompiler;
        const auto& arm = pred.regions.front();
        require(i.family == RdnaInstructionFamily::SMEM && i.wordCount == 2 &&
                i.dataDwordCount == 4 && i.source0.kind == RdnaOperandKind::ScalarRegister &&
                i.destination.kind == RdnaOperandKind::ScalarRegister && (i.rawWords[1] >> 25) == 125 &&
                waiting.empty() && sm.pending_words().none() && !arm.alternate);
        if (pred.regions.size() == 1) {
            const auto* wait = FindInstructionAtProgramCounter(program,i.programCounter+8);
            require(wait && wait->programCounter < arm.target && wait->op == RdnaOpcode::SWaitcnt &&
                    wait->rawWords[0] == 0xbf8cc07fu);
        }
        // In the nested arm before_drain checks each operation until the
        // wait. overwrite records both owners so neither join keeps literals.
        covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
    }

    void validate(const PixelStageBuilder& stage, auto require) const {
        for (unsigned base = 0; base < required.size(); ++base)
            if (required[base]) require(std::ranges::any_of(stage.reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == base && r.offset+r.bytes >= required[base];
            }));
    }
};

// An unresolved EXECZ may skip the reload. Only the live arm may consume
// it, and the exact immutable span must already be bound. An isolated
// drain cannot retire any pre-branch work on the skipped edge.
inline bool pixel_local_reload(const ShaderRecompiler::RdnaProgram& program,
                               const ShaderRecompiler::RdnaInstruction& i,
                               const PixelPredicates& pred, const ScalarMemory& sm,
                               const PixelStageBuilder& stage) {
    using O = ShaderRecompiler::RdnaOpcode;
    using K = ShaderRecompiler::RdnaOperandKind;
    if (pred.regions.size() != 1 || i.op != O::SLoadDwordx4 || i.wordCount != 2 ||
        i.dataDwordCount != 4 || i.source0.kind != K::ScalarRegister ||
        i.destination.kind != K::ScalarRegister || (i.rawWords[1] >> 25) != 125 ||
        !sm.direct(i.source0.reg,2) || sm.pending_words().any()) return false;

    const auto& arm = pred.regions.back();
    const auto* save = FindInstructionAtProgramCounter(program,arm.start);
    const auto* restore = FindInstructionAtProgramCounter(program,arm.target);
    const auto* wait = pixel_exec_descriptor_wait(program,i.programCounter+8);
    if (arm.local_reload != pred.none || arm.restore == pred.none || arm.alternate ||
        !save || save->op != O::SAndSaveexecB64 || !restore ||
        restore->rawWords[0] != (0xbefe0400u | arm.restore) ||
        !wait || wait->programCounter >= arm.target || wait->op != O::SWaitcnt ||
        wait->rawWords[0] != 0xbf8cc07fu) return false;

    return std::ranges::any_of(stage.reads,[&](const Read& r) {
        return r.raw && r.parent == -1 && !r.program && !r.soffset &&
               r.sgpr == i.source0.reg && r.bytes == 16 && r.offset == i.memoryOffset;
    });
}

// Record a symbolic request for a proven path or an already required slot.
// ScalarMemory checks the entire descriptor definition and pending words.
// bind() resolves the resulting parent chain against this draw's user bank
// and snapshots. No descriptor bytes are cached across requests.
inline bool pixel_scalar_read(const ShaderRecompiler::RdnaProgram& program,
                              const ShaderRecompiler::RdnaInstruction& i,
                              PixelPredicates& pred, ScalarMemory& sm,
                              PixelStageBuilder& stage, std::string& args, auto require) {
    using K = ShaderRecompiler::RdnaOperandKind;
    using Activity = PixelPredicates::Activity;
    switch (pred.activity()) {
    case Activity::inactive: return false;
    case Activity::unresolved:
        if (pixel_local_reload(program,i,pred,sm,stage)) {
            pred.regions.back().local_reload = i.destination.reg;
            break; // scalar_load validates the encoding and reuses the existing slot
        }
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
