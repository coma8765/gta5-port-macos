#pragma once

#include "archive_pixel_predicates.hpp"
#include "archive_pixel_signed_quad_112.hpp"
#include "archive_pixel_signed_quad_264_empty.hpp"

namespace archive_graphics {
// Both unsigned x > 0 and 0 != x test all 32 bits. A VCC scalar
// operand is one physical word, never a lane vote or a float predicate.
struct PixelScc {
    ScalarOffset::Term source;
    bool nonzero;
    uint32_t mask{}; // zero selects the existing whole-word comparison

    bool signed_empty{};
    bool signed_quad_264_empty{};

    // Resolve only the pointer pair and its child, never the indexed
    // descriptor or any other request on the selected edge.
    static bool bit_set(ScalarOffset::Term src, uint32_t mask, std::span<const Read> reads,
                        std::span<const uint32_t> users,
                        std::span<const ps5::gpu::Snapshot> memory) {
        using ps5::gpu::Error;
        if (!mask || (mask & (mask-1)) || src.op != ScalarOffset::loaded ||
            src.value >= reads.size() || src.word)
            throw Error{"invalid_scalar_predicate",src.value};
        auto child = reads[src.value];
        if (!child.raw || child.bytes != 4 || child.soffset || child.program ||
            child.parent_word || unsigned(child.parent) >= src.value)
            throw Error{"invalid_scalar_predicate",src.value};
        const auto& parent = reads[child.parent];
        if (!parent.raw || parent.bytes != 8 || parent.parent != -1 || parent.soffset ||
            parent.program || parent.slot == child.slot)
            throw Error{"invalid_scalar_parent",src.value};
        child.parent = 0;
        const std::array chain{parent,child};
        const auto bound = archive_graphics::bind(chain,users,memory);
        return (resolve_word({{{ScalarOffset::loaded,1,0}}},chain,bound,users) & mask) != 0;
    }

    static bool indexed_word(const ShaderRecompiler::RdnaInstruction& i) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        const auto a = i.rawWords[0], b = i.rawWords[1];
        return i.family == RdnaInstructionFamily::MUBUF && i.op == RdnaOpcode::BufferLoadDword &&
               i.unsupportedReason.empty() && i.wordCount == 2 && i.dataDwordCount == 1 &&
               i.idxen && !i.offen && !i.lds && !i.glc && !i.dlc && !i.slc &&
               (a & 0xfffff003u) == 0xe0302000u && i.memoryOffset == (a & 4095u) &&
               (b & 0xffe00000u) == 0x80000000u && i.sourceCount == 3 &&
               i.source0.kind == K::VectorRegister && i.source0.reg == (b & 255u) &&
               i.destination.kind == K::VectorRegister && i.destination.reg == ((b >> 8) & 255u) &&
               i.source1.kind == K::ScalarRegister && i.source1.reg == ((b >> 16) & 31u)*4 &&
               i.source2.kind == K::IntegerInlineConstant && !i.source2.value;
    }

    // Limit specialization to forward scalar skips with a read before
    // the next control transfer. Later independent loops are irrelevant.
    static bool guards_read(const ShaderRecompiler::RdnaProgram& program,
                            const ShaderRecompiler::RdnaInstruction& branch) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        for (unsigned pc = branch.programCounter+4; pc < branch.branchTarget;) {
            const auto* i = FindInstructionAtProgramCounter(program,pc);
            if (!i || !i->wordCount || !i->unsupportedReason.empty() ||
                pc+4*i->wordCount > branch.branchTarget) return false;
            if (i->family == RdnaInstructionFamily::SMEM)
                return i->op == O::SBufferLoadDwordx2 || i->op == O::SBufferLoadDwordx8 ||
                       i->op == O::SLoadDwordx4 || i->op == O::SLoadDwordx8;
            if (i->family == RdnaInstructionFamily::SOPP) return false;
            pc += 4*i->wordCount;
        }
        return false;
    }

    // Resolve only the defining word's request and its optional raw V#
    // parent. Other stage resources belong to the final bind, not control.
    static bool evaluate(ScalarOffset::Term src, std::span<const Read> reads,
                         std::span<const uint32_t> users,
                         std::span<const ps5::gpu::Snapshot> memory) {
        using ps5::gpu::Error;
        if (src.op == ScalarOffset::user) {
            if (src.value >= users.size()) throw Error{"missing_scalar_predicate",src.value};
            return users[src.value] != 0;
        }
        if (src.op != ScalarOffset::loaded || src.value >= reads.size())
            throw Error{"invalid_scalar_predicate",src.value};
        const auto& child = reads[src.value];
        if (child.raw || child.soffset || child.parent_word || src.word >= child.bytes/4 ||
            (child.bytes != 4 && child.bytes != 8))
            throw Error{"invalid_scalar_predicate",src.value};
        std::span<const uint32_t> descriptor;
        std::array<uint32_t,4> indirect;
        if (child.parent == -1) {
            if (child.sgpr > 28 || child.sgpr+4 > users.size())
                throw Error{"invalid_scalar_descriptor_slot",child.sgpr};
            descriptor = users.subspan(child.sgpr,4);
        } else {
            if (unsigned(child.parent) >= src.value) throw Error{"invalid_scalar_parent",src.value};
            const auto& parent = reads[child.parent];
            if (!parent.raw || parent.parent != -1 || parent.soffset || parent.bytes != 16 ||
                parent.sgpr != child.sgpr) throw Error{"invalid_scalar_parent",src.value};
            const auto bound = archive_graphics::bind(reads.subspan(child.parent,1),users,memory);
            std::memcpy(indirect.data(),bound.front().data.data(),sizeof(indirect));
            descriptor = indirect;
        }
        // Validate the entire issued load, even if only its high word is
        // compared. A larger Metal prefix is checked separately at bind.
        const ps5::gpu::Float4Buffer view(descriptor,descriptor[2]);
        if (child.bytes == 4) return view.load<1>(child.offset,memory)[0] != 0;
        return view.load<2>(child.offset,memory)[src.word] != 0;
    }
};

// Keep control evidence even for a user-only skip with no resource reads.
// Check it before resolving any pointer on the previously selected edge.
struct PixelReadPlan : std::span<const Read> {
    std::vector<PixelScc> controls;
};

inline std::vector<Bound> bind(const PixelReadPlan& plan, std::span<const uint32_t> users,
                               std::span<const ps5::gpu::Snapshot> memory) {
    for (const auto& c : plan.controls)
        if ((c.signed_quad_264_empty ? PixelSignedQuad264Empty::empty(c.source,plan,users,memory) :
             c.signed_empty ? PixelSignedQuad112::empty(c.source,plan,users,memory) :
             c.mask ? PixelScc::bit_set(c.source,c.mask,plan,users,memory) :
                      PixelScc::evaluate(c.source,plan,users,memory)) != c.nonzero)
            throw ps5::gpu::Error{"stale_scalar_predicate",c.source.value};
    return archive_graphics::bind(std::span<const Read>(plan),users,memory);
}

// Expose a read-only binding plan over the completed stage's storage.
// Moving the stage transfers its vector storage along with the view.
struct PixelStage : PixelStageBuilder {
    PixelReadPlan reads;
    PixelStage(PixelStageBuilder stage, std::vector<PixelScc> controls)
        : PixelStageBuilder(std::move(stage)), reads{PixelStageBuilder::reads,std::move(controls)} {}
    PixelStage(PixelStage&&) = default;
    PixelStage& operator=(PixelStage&&) = default;
    PixelStage(const PixelStage& other)
        : PixelStage(other,other.reads.controls) {}
    PixelStage& operator=(const PixelStage& other) {
        return *this = PixelStage(other);
    }
    bool specialized() const { return !reads.controls.empty() || PixelStageBuilder::specialized(); }
};
}
