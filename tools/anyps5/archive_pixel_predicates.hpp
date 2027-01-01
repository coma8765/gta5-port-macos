#pragma once

#include "archive_pixel_inputs.hpp"
#include <bitset>
#include <vector>

namespace archive_graphics {

// Each invocation can observe its own bit. Only a comparison uniform across
// the active lanes also tells us whether the entire wave's mask is nonzero.
// There is no guest wave ballot or lane numbering in the pixel ABI.
struct PixelMask {
    std::string bit;
    bool uniform{};
};

struct PixelPredicates {
    using K = ShaderRecompiler::RdnaOperandKind;
    using Operand = ShaderRecompiler::RdnaOperand;
    static constexpr unsigned none = 128;
    std::array<PixelMask,108> masks{};
    std::array<std::string,108> literals{};
    std::string scc;
    unsigned saved = none; // outer EXEC snapshot for whole-quad mode
    bool compare_float{};

    // Induction over a scalar-controlled prefix, including checked loop
    // back edges. No entry VGPR is defined except through a position read
    // (checked at the compare). With unchanged EXEC, each iteration and
    // either zero-trip edge preserve agreement. Validated image reads use
    // the same immutable view and coordinates, without implicit derivatives.
    static bool preserves_uniformity(const ShaderRecompiler::RdnaInstruction& i) {
        using O = ShaderRecompiler::RdnaOpcode;
        switch (i.op) {
        case O::SInstPrefetch: case O::SWaitcnt:
        case O::SLoadDwordx4: case O::SBufferLoadDword:
        case O::SBufferLoadDwordx2: case O::SBufferLoadDwordx4:
        case O::SMovB32: case O::SAddI32: case O::SSubI32: case O::SAndB32:
        case O::SCmpEqU32: case O::SCmpLtU32: case O::SCselectB64:
        case O::SCbranchScc0: case O::SCbranchScc1: case O::SBranch:
        case O::VMovB32: case O::VLshrrevB32: case O::VCvtF32U32:
        case O::VAddF32: case O::VSubF32: case O::VMulF32: case O::VMacF32:
        case O::VMadF32: case O::VMinF32: case O::VMaxF32: case O::VRcpF32:
        case O::VExpF32: case O::VLogF32: case O::VCmpNeqF32: case O::VCmpGtF32:
        case O::VCndmaskB32: case O::ImageLoad:
            return true;
        case O::ImageSample: case O::ImageSampleLz:
            return i.imageSampleFlags == ShaderRecompiler::RdnaImageSampleFlagLevelZero ||
                   i.imageSampleFlags == ShaderRecompiler::RdnaImageSampleFlagLod;
        case O::SMovB64:
            return i.destination.kind != K::ExecLo;
        default:
            return false;
        }
    }

    enum class Activity { inactive, active, unresolved };
    struct Region {
        std::string condition, entry_scc;
        unsigned start{}, target{}, restore = none;
        std::array<std::string,256> before;
        std::array<unsigned,256> packed_before;
        std::bitset<108> written;
        unsigned local_reload = none; // waited x4 definition valid only before EXEC restore
        bool alternate{};
        bool outer_restore{};
        bool discarded{};
        unsigned restore_pc{};
        std::bitset<108> first_wait{};
        bool full_wait_after_restore{};
        unsigned filter_restore{}; // exact EXECZ target, possibly beyond a scalar join
    };
    std::vector<Region> regions;
    // A nested copy is opaque. An unchanged stack of arms proves that
    // EXEC still denotes exactly the saved lanes, including WQM helpers.
    struct ExecCopy { unsigned pair; size_t depth; unsigned restore_pc{}; };
    std::vector<ExecCopy> copies;
    bool expanding{};
    bool local_copy() const { return !copies.empty() && copies.back().depth == regions.size(); }
    // Only the first arm of an intact whole quad can supply every helper's
    // operands. Require EXECZ, a fresh local copy and WQM consecutively:
    // earlier masked writes would need their own merge before expansion.
    void expand(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                const PixelInputs& inputs, auto require) {
        using namespace ShaderRecompiler;
        require(regions.size() == 1 && copies.size() == 1 && local_copy());
        const auto& arm = regions.back();
        const auto* start = FindInstructionAtProgramCounter(program,arm.start);
        const auto* restore = FindInstructionAtProgramCounter(program,arm.target);
        require(start && !arm.alternate && arm.restore != none && !arm.restore_pc &&
                pc == arm.start + 4*start->wordCount + 8 && arm.target > pc+4 &&
                restore && restore->rawWords[0] == (0xbefe0400u | arm.restore) &&
                inputs.issued == inputs.retired &&
                std::ranges::all_of(inputs.partial, [](unsigned n){ return !n; }));
        expanding = true;
        // WQM sets SCC on the live edge only. It proves no wave decision
        // after reconvergence, and the local EXEC copy remains opaque.
        scc.clear();
    }

    void restore_helpers(unsigned pc, const PixelInputs& inputs, std::string& body, auto require) {
        require(std::ranges::all_of(inputs.partial, [](unsigned n){ return !n; }));
        auto& arm = regions.back();
        // Pure expressions run on all four lanes. Preserve helper writes
        // in the inactive side of the later lane join exactly when any
        // lane in this quad passed. Never use a wave-wide reduction here.
        const auto name = "quad" + std::to_string(pc);
        body += "    bool " + name + " = (";
        for (unsigned lane = 0; lane < 4; ++lane) {
            if (lane) body += " | ";
            body += "quad_shuffle(uint(" + arm.condition + "), ushort(" + std::to_string(lane) + "))";
        }
        body += ") != 0u;\n";
        for (unsigned r = 0; r < arm.before.size(); ++r) {
            auto& old = arm.before[r];
            const auto& value = inputs.regs[r];
            if (value == old || old.empty()) continue;
            const auto merged = name + "_" + std::to_string(r);
            body += "    uint " + merged + " = " + name + " ? " + value + " : " + old + ";\n";
            old = merged;
            arm.packed_before[r] = 0;
        }
        expanding = false;
    }

    bool guarded() const { return !regions.empty(); }

    // A loop can revisit an EXECZ even when entry EXEC was nonempty.
    // Accept only a unique latch reached through the same empty exit
    // and a lane-local move. No edge may bypass that test. This proves
    // nonemptiness only, not lane identity or the loop-carried values.
    static bool checked_latch(const ShaderRecompiler::RdnaProgram& program,
                              unsigned header, unsigned latch, unsigned exit) {
        using namespace ShaderRecompiler;
        if (latch <= header+8 || latch+4 != exit) return false;
        const auto* test = FindInstructionAtProgramCounter(program,latch-8);
        const auto* move = FindInstructionAtProgramCounter(program,latch-4);
        const auto* jump = FindInstructionAtProgramCounter(program,latch);
        if (!test || test->op != RdnaOpcode::SCbranchExecz || test->branchTarget != exit ||
            !move || move->op != RdnaOpcode::VMovB32 || move->family != RdnaInstructionFamily::VOP1 ||
            move->destination.kind != K::VectorRegister || !jump || jump->op != RdnaOpcode::SBranch)
            return false;
        for (auto* i : {test,move,jump})
            if (i->wordCount != 1 || !i->unsupportedReason.empty()) return false;
        for (const auto& i : program.instructions)
            if (i.branchTarget == latch || i.branchTarget == latch-4 ||
                (i.branchTarget == header && i.programCounter > header && i.programCounter != latch))
                return false;
        return true;
    }
    std::string active_lanes() const {
        std::string result;
        for (const auto& r : regions) {
            if (!result.empty()) result += " && ";
            result += regions.size() == 1 ? r.condition : "(" + r.condition + ")";
        }
        return result;
    }
    bool narrowed() const {
        for (const auto& r : regions)
            if (r.restore != none && r.condition != "true") return true;
        return false;
    }
    // An EXEC mask by itself does not suppress scalar instructions. Only
    // an explicit branch can prove that the wave skips the instruction.
    Activity activity() const {
        bool uncertain = false;
        for (const auto& r : regions) {
            // EXEC alone masks vector lanes. It does not skip scalar work.
            if (!r.target) continue;
            if (r.condition == "false") return Activity::inactive;
            uncertain |= r.condition != "true";
        }
        return uncertain ? Activity::unresolved : Activity::active;
    }
    static std::string invert(const std::string& bit) {
        if (bit == "true") return "false";
        if (bit == "false") return "true";
        return "!" + bit;
    }
    void forward(unsigned pc, unsigned target, auto require) const {
        require(target > pc);
        for (const auto& r : regions) require(!r.target || target <= r.target);
    }
    std::bitset<256> conditional; // no reaching VGPR definition on the skipped path

    static bool pair(const Operand& operand) {
        return operand.kind == K::VccLo ||
               (operand.kind == K::ScalarRegister && operand.reg <= 100 && !(operand.reg & 1));
    }

    static unsigned physical(const Operand& operand) {
        if (operand.kind == K::VccLo) return 106;
        if (operand.kind == K::VccHi) return 107;
        return operand.reg;
    }

    // A lane bit (even a uniform one) is not the two words of a ballot.
    // Read both halves through the normal scalar readiness checks.
    std::array<std::string,2> scalar_pair(Operand low, auto read, auto require) const {
        require(pair(low));
        const auto base = physical(low);
        require(masks[base].bit.empty() && base != saved);
        for (const auto& copy : copies) require(base != copy.pair);
        for (const auto& arm : regions) require(base != arm.restore);
        auto high = low;
        if (low.kind == K::VccLo) high.kind = K::VccHi;
        else ++high.reg;
        return {read(low),read(high)};
    }

    PixelMask mask(const Operand& operand, auto require) const {
        if (operand.kind == K::ExecLo) return {"true",!narrowed()};
        if (operand.kind == K::IntegerInlineConstant && !operand.value) return {"false",true};
        require(pair(operand));
        const auto& value = masks[physical(operand)];
        require(!value.bit.empty());
        return value;
    }

    void overwrite(unsigned reg, auto require) {
        const unsigned base = reg & ~1u;
        require(reg < literals.size() && base != saved);
        for (const auto& copy : copies) require(base != copy.pair);
        masks[base] = {};
        literals[reg].clear();
        for (auto& r : regions) {
            require(base != r.restore || r.outer_restore);
            r.written.set(reg);
        }
    }

    void write_pair(const Operand& operand, PixelMask value, ScalarMemory& sm, auto require) {
        require(pair(operand));
        const auto dst = physical(operand);
        for (unsigned reg : {dst,dst+1}) {
            overwrite(reg,require);
            sm.invalidate(reg);
        }
        masks[dst] = std::move(value);
    }

    void enter(std::string condition, unsigned pc, unsigned target, unsigned restore,
               const PixelInputs& inputs, auto require) {
        require(regions.size() < 32 && !condition.empty());
        if (target) forward(pc,target,require);
        regions.push_back({std::move(condition),scc,pc,target,restore,inputs.regs,inputs.packed,{}});
    }

    // EXEC &= ~VCC consumes a local WQM snapshot, never the original
    // coverage pair. Only a scalar bypass can enter the filtered suffix
    // with the full incoming mask. Both paths must use the same restore.
    void filter(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                const Operand& vcc, const PixelInputs& inputs, auto require) {
        using namespace ShaderRecompiler;
        require(copies.size() == 1 && !copies.back().depth && !copies.back().restore_pc &&
                inputs.issued == inputs.retired &&
                std::ranges::all_of(inputs.partial, [](unsigned n){ return !n; }));
        const auto pair = copies.back().pair;
        const auto* branch = FindInstructionAtProgramCounter(program,pc+4);
        require(branch && branch->op == RdnaOpcode::SCbranchExecz && branch->wordCount == 1 &&
                branch->unsupportedReason.empty() && branch->branchTarget > pc+8);
        const auto end = branch->branchTarget;
        const auto* restore = FindInstructionAtProgramCounter(program,end);
        require(restore && restore->wordCount == 1 && restore->unsupportedReason.empty() &&
                restore->rawWords[0] == (0xbefe0400u | pair));
        unsigned target = end;
        if (guarded()) {
            const auto& outer = regions.back();
            const auto* start = FindInstructionAtProgramCounter(program,outer.start);
            require(regions.size() == 1 && outer.restore == none && !outer.alternate &&
                    start && start->op == RdnaOpcode::SCbranchScc0 &&
                    outer.target > pc+8 && outer.target < end);
            target = outer.target;
        }
        const auto rejected = mask(vcc,require);
        copies.pop_back();
        scc.clear(); // a lane bit cannot establish a wave-wide nonzero result
        enter("!(" + rejected.bit + ")",pc,target,pair,inputs,require);
        regions.back().filter_restore = end;
    }

    void filter_join(unsigned pc, PixelInputs& inputs, std::string& body, auto require) {
        const auto& arm = regions.back();
        if (!arm.filter_restore || pc != arm.target || pc == arm.filter_restore) return;
        // Merge the filtered prefix, then the scalar bypass. In the suffix
        // a lane runs if the wave bypassed the filter or the lane survived.
        const auto end = arm.filter_restore, pair = arm.restore;
        const auto active = "(!(" + regions.front().condition + ") || " + arm.condition + ")";
        join(pc,inputs,body,require);
        join(pc,inputs,body,require);
        inputs.guard(0,require);
        enter(active,pc,end,pair,inputs,require);
        regions.back().filter_restore = end;
    }

    void forget_writes(const Region& region) {
        // ScalarMemory was invalidated by the writer. Do not resurrect
        // either the original descriptor or a conditional replacement.
        for (unsigned r = 0; r < literals.size(); ++r) {
            if (!region.written[r]) continue;
            literals[r].clear();
            masks[r & ~1u] = {};
        }
        if (scc != region.entry_scc) scc.clear();
    }

    void alternate(unsigned pc, unsigned target, PixelInputs& inputs, auto require) {
        auto& r = regions.back();
        require(!r.alternate && !local_copy());
        // End the first arm and begin the second from the pre-branch queue.
        inputs.alternate(regions.size(),require);
        r.alternate = true;
        r.start = pc;
        r.target = target;
        if (target) forward(pc,target,require);
        r.condition = invert(r.condition);
        // Translate the other arm from the original VGPR state. Keep
        // the first arm's definitions for the final select.
        std::swap(r.before,inputs.regs);
        std::swap(r.packed_before,inputs.packed);
        if (r.condition != "false") forget_writes(r);
    }

    void join(unsigned pc, PixelInputs& inputs, std::string& body, auto require) {
        auto& region = regions.back();
        require(!local_copy() && (!region.target || pc == region.target));
        if (region.discarded || (region.condition == "false" && region.target)) {
            // Only the opposite arm can export. In a verified lane-local
            // suffix even a definition exclusive to that arm is sufficient.
            // Unlike a skipped arm, a discarded arm may have scalar effects.
            inputs.regs = std::move(region.before);
            inputs.packed = region.packed_before;
            if (region.discarded) forget_writes(region);
            regions.pop_back();
            return;
        }
        if (region.condition == "true") {
            regions.pop_back();
            return;
        }
        // All expressions are pure. Select only at the join so an intermediate
        // register may be defined and consumed entirely inside the region.
        for (unsigned r = 0; r < inputs.regs.size(); ++r) {
            auto& value = inputs.regs[r];
            const auto& old = region.before[r];
            // Only a packing mode present on both paths is evidence at export.
            const auto mode = inputs.packed[r], other = region.packed_before[r];
            if (mode != other) {
                require(!mode || !other || mode == packed_zero || other == packed_zero);
                inputs.packed[r] = mode == packed_zero ? other : other == packed_zero ? mode : 0;
            }
            if (value == old) continue;
            if (old.empty() || value.empty()) {
                value.clear();
                conditional.set(r);
                continue;
            }
            const auto name = "join" + std::to_string(pc) + "_" + std::to_string(r) +
                              (regions.size() > 1 ? "_" + std::to_string(region.start) : "");
            body += "    uint " + name + " = " + region.condition + " ? " + value + " : " + old + ";\n";
            value = name;
        }
        forget_writes(region);
        regions.pop_back();
    }
};
}
