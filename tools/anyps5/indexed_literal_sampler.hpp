#pragma once
#include "gpu/indexed_literal_sampler.hpp"
#include <RdnaDecoder/RdnaInstructionDecoder.hpp>

namespace indexed_literals {
// Accept a single array sample fed by direct image user SGPRs and four
// local immediate definitions in its basic block. No unknown write, jump
// into the block, or subsequent back edge can establish this provenance.
inline std::optional<ps5::gpu::IndexedSamplerSites> prove(std::span<const uint32_t> code) {
    using namespace ShaderRecompiler;
    using Op=RdnaOpcode;
    using Family=RdnaInstructionFamily;
    if (code.empty() || code.size()>16384) return {};
    const auto program=RdnaInstructionDecoder{}.Decode(code);
    const RdnaInstruction* use=nullptr;
    uint32_t block=0;
    for (const auto& x:program.instructions) {
        if (x.op==Op::Unknown || x.op==Op::SSetpcB64 || x.op==Op::SSwappcB64 ||
            x.op==Op::SCallB64 || x.op==Op::SSubvectorLoopBegin || x.op==Op::SSubvectorLoopEnd)
            return {};
        if (IsDirectBranchOpcode(x.op)) {
            if (x.branchTarget<=x.programCounter) return {};
            if (!use) block=x.programCounter+4*x.wordCount;
        }
        if (!x.imageSampler || x.imageDimension!=RdnaImageDimension::Dim2DArray) continue;
        if (use || x.wordCount!=2 || x.imageR128 || x.source1.kind!=RdnaOperandKind::ScalarRegister ||
            x.source2.kind!=RdnaOperandKind::ScalarRegister) return {};
        use=&x;
    }
    if (!use) return {};
    const auto image=use->source1.reg, sampler=use->source2.reg;
    ps5::gpu::IndexedSamplerSites sites;
    sites.fill(use->programCounter/4);
    for (const auto& x:program.instructions) {
        if (&x==use) break;
        if (IsDirectBranchOpcode(x.op)) {
            if (x.branchTarget<=use->programCounter && x.branchTarget>block) return {};
            continue;
        }
        if (x.destination2.kind==RdnaOperandKind::ScalarRegister) return {};
        unsigned width=1;
        switch (x.family) {
        case Family::SOP1: case Family::SOP2: case Family::SOPK: case Family::SOPP:
            switch (x.op) {
            case Op::SInstPrefetch: case Op::SWaitcnt: continue;
            case Op::SMovB32: case Op::SMovkI32: case Op::SBfmB32: break;
            case Op::SWqmB64: case Op::SAndSaveexecB64: case Op::SMovB64: width=2; break;
            default: return {};
            }
            break;
        case Family::SMEM:
            width=x.dataDwordCount;
            if (!width || width>16) return {};
            break;
        case Family::VOP1: case Family::VOP2: case Family::VOP3:
        case Family::VOPC: case Family::VINTRP: case Family::MIMG:
            if (x.destination.kind==RdnaOperandKind::ScalarRegister) return {};
            continue;
        default: return {};
        }
        if (x.destination.kind!=RdnaOperandKind::ScalarRegister) continue;
        const auto begin=x.destination.reg;
        if (begin<image+8 && begin+width>image) return {};
        if (begin>=sampler+4 || begin+width<=sampler) continue;
        if (width!=1 || x.family==Family::SMEM || x.programCounter<block) return {};
        sites[begin-sampler]=x.programCounter/4;
    }
    if (!ps5::gpu::indexed_literal_sampler(code,sites)) return {};
    return sites;
}
}
