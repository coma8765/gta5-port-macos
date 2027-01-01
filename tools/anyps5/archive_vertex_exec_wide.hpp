#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// A varying lane mask does not prove the wave issued SMEM. Borrow only
// bytes and formatted views already required on the EXECZ bypass.
struct VertexExecWide {
    using Instruction = ShaderRecompiler::RdnaInstruction;
    using K = ShaderRecompiler::RdnaOperandKind;
    using Op = ShaderRecompiler::RdnaOpcode;

    // Exact zero-offset direct views. Recording a conditional VM issue
    // here would let an arm justify its own new binding.
    struct Views {
        // indexed_view accepts untyped XY and XYZW only with the same
        // identity RGBA control. Even XY requires all 16 bytes in each
        // record and binds stride*count. The guarded instruction still
        // uses its own index, bounds check, lane mask and VM retirement.
        std::bitset<32> rgba;

        static bool direct(const Instruction& i, const ScalarMemory& sm) {
            const bool xy = i.op == Op::BufferLoadFormatXy;
            return (xy || i.op == Op::BufferLoadFormatXyzw) && i.wordCount == 2 &&
                   i.dataDwordCount == (xy ? 2u : 4u) && !i.memoryOffset && i.idxen && !i.offen &&
                   i.rawWords[0] == (xy ? 0xe0042000u : 0xe00c2000u) &&
                   (i.rawWords[1] & 0xffe00000u) == 0x80000000u &&
                   i.source1.kind == K::ScalarRegister && sm.direct(i.source1.reg,4);
        }
        void record(const Instruction& i, const ScalarMemory& sm) {
            if (direct(i,sm)) rgba.set(i.source1.reg-8);
        }
    };

    unsigned dst, count, slot, first_word, wait_pc;
    bool waiting = true;

    // The guard has already verified the exact restore, including any
    // common scalar suffix. Check the straight-line region on both sides
    // of the issue before choosing a slot. VM readiness remains with VM.
    static VertexExecWide prove(const ShaderRecompiler::RdnaProgram& program, const Instruction& load,
            unsigned target, unsigned saved, const ScalarMemory& sm, std::span<const Read> reads,
            std::span<const unsigned> mandatory, const Views& views, auto check) {
        using enum ShaderRecompiler::RdnaOpcode;
        const auto* begin = program.instructions.data();
        const auto* branch = &load;
        // No scalar writes between EXECZ and the first x16. After it,
        // exclude the entire destination block below. Recheck all four
        // descriptor words here, even for a previously recorded base.
        Views required;
        auto request = [&](const Instruction& i) {
            check(Views::direct(i,sm));
            required.rgba.set(i.source1.reg-8);
        };
        while (branch != begin && (--branch)->op != SCbranchExecz) {
            if (branch->op == BufferLoadFormatXy || branch->op == BufferLoadFormatXyzw)
                request(*branch);
            else check(branch->op == VMulU32U24 || branch->op == VMadU32U24);
        }
        check(branch != begin && branch->op == SCbranchExecz && branch->branchTarget == target &&
              branch[-1].op == SAndSaveexecB64 && branch[-1].wordCount == 1 &&
              ((branch[-1].rawWords[0] >> 16) & 127) == saved);
        const unsigned base = load.source0.reg, dst = load.destination.reg;
        const auto offset = load.memoryOffset;
        check(!(base % 4) && sm.direct(base,4) && !(dst % 4));
        unsigned count = 0, wait = 0;
        for (auto pc = load.programCounter; pc < target;) {
            const auto* i = FindInstructionAtProgramCounter(program,pc);
            check(i && i->wordCount && i->unsupportedReason.empty());
            if (i->op == SBufferLoadDwordx16) {
                check(!wait && count < 32 && pc == load.programCounter + count/2 &&
                      i->wordCount == 2 && i->dataDwordCount == 16 &&
                      i->source0.kind == K::ScalarRegister && i->source0.reg == base &&
                      i->destination.kind == K::ScalarRegister && i->destination.reg == dst+count &&
                      i->rawWords[0] == (0xf4300000u | ((dst+count) << 6) | (base >> 1)) &&
                      (i->rawWords[1] & 0xfff00003u) == 0xfa000000u &&
                      i->memoryOffset == offset+4*count);
                count += 16;
                check(dst+count <= 106 && (dst+count <= saved || saved+2 <= dst) &&
                      (dst+count <= base || base+4 <= dst));
            } else if (i->op == BufferLoadFormatXy || i->op == BufferLoadFormatXyzw) {
                check(!wait && (i->source1.reg+4 <= dst || dst+count <= i->source1.reg));
                request(*i);
            } else if (i->op == SWaitcnt) {
                check(i->wordCount == 1 && (i->rawWords[0] & 0xffff00f0u) == 0xbf8c0070u);
                if (!wait) {
                    check(!(i->rawWords[0] & 0x3f00u)); // LGKM(0), preserve VM count
                    wait = pc;
                }
            } else {
                check(wait && i->destination.kind == K::VectorRegister &&
                      (i->op == VMovB32 || i->op == VMulF32 || i->op == VMacF32 || i->op == VMadF32));
            }
            const auto next = pc + 4*i->wordCount;
            check(next > pc && next <= target);
            pc = next;
        }
        check(wait && count);
        for (unsigned n : mandatory) {
            const auto& r = reads[n];
            if (!r.prefix() || r.sgpr != base-8 || r.offset+r.bytes < offset+4*count) continue;
            const auto missing = (required.rgba & ~views.rgba).count();
            if (missing)
                throw std::runtime_error("guarded scalar x16 requires unconditional formatted views (" +
                                         std::to_string(missing) + " missing) at byte " +
                                         std::to_string(load.programCounter));
            return {dst,count,r.slot,offset/4,wait};
        }
        throw std::runtime_error("guarded scalar x16 requires a covering unconditional buffer prefix at byte " +
                                 std::to_string(load.programCounter));
    }

    void discard(auto save) const {
        for (unsigned j = 0; j < count; ++j) save(dst+j,{});
    }
    void retire(const std::string& active, auto save, auto emit) {
        for (unsigned j = 0; j < count; ++j)
            save(dst+j,emit("(" + active + ") ? b" + std::to_string(slot) +
                            "[" + std::to_string(first_word+j) + "] : 0u"));
        waiting = false;
    }
};
}
