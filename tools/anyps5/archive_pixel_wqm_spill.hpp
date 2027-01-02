#pragma once

#include "archive_pixel_exec_spill.hpp"
#include "archive_pixel_predicates.hpp"
#include <optional>
#include <utility>

namespace archive_graphics {
// An exact copy of unfiltered whole-quad EXEC. Neither word is scalar
// data, and restoring the pair must leave the outer coverage save intact.
struct PixelWqmSpill {
    using O = ShaderRecompiler::RdnaOpcode;
    using K = ShaderRecompiler::RdnaOperandKind;
    using F = ShaderRecompiler::RdnaInstructionFamily;
    using Instruction = ShaderRecompiler::RdnaInstruction;
    static constexpr unsigned none = ~0u;
    struct Lanes {
        unsigned high = none, low = none;
        bool contains(unsigned key) const { return key == high || key == low; }
    };
    Lanes expanded, original;
    unsigned pair = none;
    bool complete = false;
    unsigned orn_pair = none, vcc_pair = none;
    enum class Reload { before_wait, ready, consumed };
    struct Filter {
        PixelPredicates::ExecCopy copy;
        unsigned source;
        bool intersected{};
        bool can_replace_literal{}; // Reject clobbering an unread definition.
        Reload reload = Reload::before_wait;
    };
    std::optional<Filter> filtered;
    bool recovering = false;
    std::bitset<108> bypass; // SGPRs still outstanding on the taken VCCZ edge

    const Lanes& next() const { return expanded.high != none ? expanded : original; }
    bool live() const { return next().high != none; }
    bool contains(unsigned key) const { return expanded.contains(key) || original.contains(key); }

    void store(const Instruction& i, unsigned key, auto require) {
        auto& [high,low] = expanded;
        require(original.high == none && i.wordCount == 2 && i.rawWords[0] == (0xd7610000u | key/64) &&
                i.rawWords[1] == (0x10000u | ((key%64) << 9) | (live() ? 126u : 127u)));
        if (!live()) {
            require(i.source0.kind == K::ExecHi);
            high = key;
        } else {
            require(low == none && i.source0.kind == K::ExecLo && key/64 == high/64 && key != high);
            low = key;
        }
    }

    static void check_read(const Instruction& i, unsigned key, auto require) {
        const auto dst = i.destination.reg;
        require(i.destination.kind == K::ScalarRegister && dst < 102);
        require(i.wordCount == 2 && i.rawWords[0] == (0xd7600000u | dst) &&
                i.rawWords[1] == (0x10100u | ((key%64) << 9) | key/64));
    }

    // Only a known scalar lane can replace the low SGPR. Both masks must
    // already occupy disjoint lanes of this same intact VGPR. Route the
    // original keys here too, so they cannot use the independent spill
    // handler before expanded EXEC has been restored.
    void displace(const Instruction& i, unsigned key, const PixelExecSpill& outer,
                  PixelPredicates& pred, auto require) {
        check_read(i,key,require);
        require(i.destination.reg == pred.saved && expanded.low != none && pair == none &&
                outer.low != none && outer.restoring == none &&
                outer.high/64 == key/64 && expanded.high/64 == key/64);
        original = {outer.high,outer.low};
        pred.saved = pred.none;
    }

    void reload(const Instruction& i, unsigned key, PixelPredicates& pred, auto require) {
        check_read(i,key,require);
        const auto dst = i.destination.reg;
        const auto& [high,low] = next();
        if (original.high != none) require(pred.copies.empty() && pred.saved == pred.none);
        if (pair == none) {
            require(key == low && !(dst & 1u));
            pair = dst;
        } else {
            require(!complete && key == high && dst == pair+1);
            if (expanded.high == none) {
                // Protect both original words through the normal outer restore.
                pred.saved = pair;
                // A pending read can outlive both EXEC snapshots.
                *this = {.bypass = bypass};
                return;
            }
            // Both words passed the ordinary scalar overwrite checks.
            // Protect them until the exact local EXEC restore.
            pred.copies.push_back({pair,0});
            complete = true;
        }
    }

    // Only the adjacent in-place AND defines this local copy. Both it
    // and live EXEC started with the same whole-quad mask W. For the
    // intact source M = VCC | ~W, both intersections are W & M, including
    // helpers. Inactive bits of M cannot activate a lane or prove SCC.
    void intersect(const Instruction& i, PixelPredicates& pred, auto require) {
        require(filtered && !filtered->intersected && original.low != none && expanded.low != none &&
                pair == none && pred.saved == pred.none && pred.copies.empty());
        const auto src = filtered->source;
        require(i.wordCount == 1 && i.sourceCount == 2 && i.dataDwordCount == 2 &&
                i.source0.kind == K::ExecLo && i.source1.kind == K::ScalarRegister &&
                i.source1.reg == src && i.rawWords[0] == (0x87fe007eu | (src << 8)));
        const auto& active = pred.masks[filtered->copy.pair];
        const auto mask = pred.mask(i.source1,require);
        require(!active.bit.empty() && !active.uniform && !mask.uniform &&
                !pred.masks[106].uniform && mask.bit == pred.masks[106].bit);
        pred.scc.clear();
        filtered->intersected = true;
    }

    // EXEC is a subset of VCC, so a taken VCCZ skips only lanes that
    // cannot write. The converse need not hold: inactive VCC bits may
    // force fallthrough with empty EXEC. Merge pure vector writes using
    // the filtered lane bit, never a wave vote. The earlier EXECZ has
    // already checked the exact local restore at this same target.
    void branch(const Instruction& i, PixelPredicates& pred, const PixelInputs& inputs, auto require) const {
        require(filtered && filtered->intersected && !pred.guarded() &&
                i.op == O::SCbranchVccz && i.wordCount == 1 &&
                (i.rawWords[0] & 0xffff8000u) == 0xbf860000u &&
                i.branchTarget == i.programCounter+4+4*(i.rawWords[0] & 0xffffu) &&
                i.branchTarget == filtered->copy.restore_pc &&
                inputs.issued == inputs.retired &&
                std::ranges::all_of(inputs.partial, [](unsigned n){ return !n; }));
        const auto local = filtered->copy.pair;
        pred.enter(pred.masks[local].bit,i.programCounter,i.branchTarget,local,inputs,require);
    }

    // Only a full LGKM drain with VM_CNT and EXP_CNT left at their maxima.
    // The guarded arm cannot issue memory operations. Its sole outstanding
    // read must be one intact, direct x16 buffer load from before VCCZ.
    void wait(const Instruction& i, const PixelPredicates& pred, ScalarMemory& sm,
              std::span<const Read> reads, auto require) {
        require(i.family == F::SOPP && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu &&
                i.sourceCount == 1 && i.source0.kind == K::LiteralConstant && i.source0.value == 0xc07fu);
        const auto words = sm.pending_words();
        if (!filtered) {
            // Only a common wait can discharge the bypass after the join.
            require(!pred.guarded() && words == bypass);
            sm.wait();
            bypass.reset();
            return;
        }
        require(bypass.none() && words.count() == 16 && !reads.empty() &&
                reads.back().prefix() && reads.back().bytes == 64);
        unsigned first = 0;
        while (!words[first]) ++first;
        require(words == (std::bitset<108>(0xffff) << first));
        // Inspect the reaching load and word indices on the waited edge.
        // Two adjacent x8 loads do not establish the same counter state.
        sm.wait();
        for (unsigned offset : {0u,8u}) {
            const auto ref = sm.reference(first+offset,8);
            require(ref.load == int(reads.size()-1) && ref.word == offset);
        }
        bypass = words;
        filtered->reload = Reload::ready;
    }

    // The VCCZ decision precedes any scratch writes. Even an empty EXEC
    // can reach these scalar instructions. Translate the fallthrough with
    // its own definitions and let join() forget every written word. The
    // independent local pair, including helper bits, still gates VGPRs.
    void guarded(const Instruction& i, const PixelPredicates& pred, auto require) {
        const auto& arm = pred.regions.back();
        const auto source = filtered->source;
        require(arm.condition == pred.masks[arm.restore].bit && pred.scc.empty());
        if (i.op == O::SWaitcnt) {
            // This scalar effect also runs on empty-EXEC fallthrough.
            // wait() checks the counters and the complete pending set.
            require(arm.written[106] && arm.written[source] && !arm.written[107] &&
                    !pred.literals[106].empty() && pred.masks[106].bit.empty());
            return;
        }
        if (i.op == O::SMovB32) {
            // save() checks the pending word and invalidates the entire
            // ballot. Its untouched high half remains opaque on both edges.
            require(i.family == F::SOP1 && i.wordCount == 2 && i.sourceCount == 1 &&
                    i.dataDwordCount == 1 && i.destination.kind == K::VccLo &&
                    i.source0.kind == K::LiteralConstant && i.rawWords[0] == 0xbeea03ffu &&
                    i.rawWords[1] == i.source0.value && (!arm.written[106] || filtered->can_replace_literal));
            filtered->can_replace_literal = false;
            return;
        }
        if (i.op == O::VReadlaneB32) {
            // The source pair has served both intersections. Replace its
            // low word only, using a fixed scalar spill in the same VGPR.
            // The ordinary lane handler verifies the reaching key and
            // pending writes. This transfer also ignores EXEC.
            require(arm.written[106] && i.destination.reg == source &&
                    i.source0.kind == K::VectorRegister &&
                    i.source0.reg == expanded.high/64 && i.source1.kind == K::IntegerInlineConstant &&
                    i.source1.value < 64);
            const auto key = i.source0.reg*64 + i.source1.value;
            require(!contains(key));
            check_read(i,key,require);
            if (arm.written[source]) {
                // Each replacement needs a use of the preceding definition.
                require(filtered->reload == Reload::consumed);
                filtered->reload = Reload::ready;
            }
            return;
        }
        require(i.destination.kind == K::VectorRegister && i.destination.reg != expanded.high/64);
        const bool literal = i.family == F::VOP2 && i.wordCount == 2 &&
            i.source0.kind == K::LiteralConstant && i.source1.kind == K::VectorRegister &&
            (i.rawWords[0] & 511u) == 255u;
        if (i.op == O::VSubF32 && literal) return;
        // From here on, accept only full lane-local writes. The shared
        // ALU handlers validate modifiers and read operands before put().
        require(arm.written[106] && arm.written[source]);
        const bool binary = i.family == F::VOP2 && i.wordCount == 1 && i.sourceCount == 2 &&
            i.source1.kind == K::VectorRegister;
        const bool vectors = binary && i.source0.kind == K::VectorRegister;
        switch (i.op) {
        case O::VSubF32: case O::VSubrevF32:
            if (i.op == O::VSubF32 && vectors) return;
            require(binary && i.source0.kind == K::ScalarRegister && i.source0.reg < 106);
            if (!arm.written[i.source0.reg]) return; // unchanged scalar
            // Only the checked READLANE above can define this low word.
            // Use it on the waited fallthrough with the current vector
            // definition. The local join forgets the conditional word.
            require(i.source0.reg == source && filtered->reload != Reload::before_wait &&
                    !arm.written[source+1] && pred.masks[source].bit.empty() &&
                    !pred.literals[source].empty() && i.source1.reg != expanded.high/64);
            filtered->reload = Reload::consumed;
            return;
        case O::VMulF32: require(vectors); return;
        case O::VMacF32:
            // Only the unmodified, non-fused VOP2 form. The shared MAC
            // reads both factors and the old destination before put(),
            // including when a factor aliases the accumulator.
            require(vectors && i.opcodeId == 0x1f);
            return;
        case O::VMinF32: require(literal || vectors); return;
        case O::VMaxF32:
            require(vectors || (binary && i.source0.kind == K::IntegerInlineConstant && !i.source0.value));
            return;
        case O::VMadF32:
            require(i.family == F::VOP3 && i.wordCount == 2 && !(i.rawWords[0] & 0xff00u) &&
                    !(i.rawWords[1] >> 27) && i.source0.kind == K::VectorRegister &&
                    i.source1.kind == K::VectorRegister && i.source2.kind == K::VectorRegister);
            return;
        case O::VMadmkF32:
            require(i.family == F::VOP2 && i.wordCount == 2 && i.opcodeId == 0x20 &&
                    i.source0.kind == K::VectorRegister && i.source1.kind == K::LiteralConstant &&
                    i.source2.kind == K::VectorRegister);
            return;
        case O::VSqrtF32:
            require(i.family == F::VOP1 && i.wordCount == 1 && i.source0.kind == K::VectorRegister);
            return;
        case O::VAddF32:
            if (literal) return;
            // Only the checked S_MOV above can define VCC_LO in this arm.
            // Reads leave that definition intact. Each replacement goes
            // through save() again and the join forgets the last one.
            require(!pred.literals[106].empty() && !arm.written[107] &&
                    pred.literals[107].empty() && pred.masks[106].bit.empty() &&
                    i.family == F::VOP2 && i.wordCount == 2 && i.sourceCount == 2 &&
                    i.destination.explicitSdwaDst && (i.rawWords[0] & 511u) == 249u &&
                    (i.rawWords[1] & ~0x10000000u) == 0x2686066au && i.source0.kind == K::VccLo &&
                    i.source1.kind == K::VectorRegister && i.source1.absolute);
            filtered->can_replace_literal = true;
            return;
        default: require(false);
        }
    }

    // The lane handlers check the keys and pending writes. Keep the two
    // stores adjacent and the two reloads adjacent. Permit only operations
    // with known effects while the snapshot is live.
    void check(const Instruction& i, PixelPredicates& pred, ScalarMemory& sm, bool& pending, auto require) {
        if (!live()) return;
        const auto previous_orn = std::exchange(orn_pair,none);
        const auto previous_vcc = std::exchange(vcc_pair,none);
        const auto& [high,low] = next();
        if (pred.guarded()) {
            require(filtered && filtered->intersected && pred.regions.size() == 1 &&
                    pred.regions.back().restore == filtered->copy.pair &&
                    pred.regions.back().target == filtered->copy.restore_pc);
            if (i.programCounter != filtered->copy.restore_pc) {
                guarded(i,pred,require);
                return;
            }
        }
        if (filtered) {
            if (i.op == O::SAndB64 && i.destination.kind == K::ExecLo) return;
            if (i.op == O::SCbranchVccz) return;
            // The local restore can now narrow EXEC. Let the normal handler
            // check its exact pair and EXECZ target, but elide its effect
            // only if nothing can observe it before expanded EXEC returns.
            require(i.op == O::SMovB64 && i.destination.kind == K::ExecLo &&
                    i.source0.kind == K::ScalarRegister && i.source0.reg == filtered->copy.pair &&
                    i.wordCount == 1 && i.rawWords[0] == (0xbefe0400u | filtered->copy.pair));
            // The guarded path already owns the restore through its region.
            if (!pred.guarded()) pred.copies.push_back(filtered->copy);
            if (bypass.any()) {
                // Both paths retain the same scalar definitions. Readiness
                // on fallthrough alone cannot justify a read or overwrite.
                require(pred.guarded() && !pending && sm.pending_words().none() &&
                        (pred.regions.back().written & bypass).none());
                sm.restore_pending(bypass);
                pending = true;
            }
            filtered.reset();
            recovering = true;
            return;
        }
        if (low == none) {
            require(i.op == O::VWritelaneB32 && i.source0.kind == K::ExecLo);
            return;
        }
        // A filtered restore permits only the two fixed-lane reads (which
        // ignore EXEC even when empty) and the exact expanded restore.
        if ((recovering || pair != none) && !complete) {
            const auto key = pair == none ? low : high;
            require(i.op == O::VReadlaneB32 && i.source0.kind == K::VectorRegister &&
                    i.source1.kind == K::IntegerInlineConstant &&
                    i.source0.reg == key/64 && i.source1.value == key%64);
            return;
        }
        if (recovering) require(i.op == O::SMovB64 && i.destination.kind == K::ExecLo);
        switch (i.op) {
        case O::SMovB64:
            if (i.destination.kind == K::VccLo) {
                // Only the adjacent OR-NOT owns this pair. Its ordinary
                // write checked both words and retained no wave decision.
                // The shared move transfers that lane bit and checks both
                // VCC writes without touching the EXEC copy stack.
                require(previous_orn != none && i.source0.kind == K::ScalarRegister &&
                        i.source0.reg == previous_orn && i.wordCount == 1 &&
                        i.sourceCount == 1 && i.dataDwordCount == 2 &&
                        i.rawWords[0] == (0xbeea0400u | previous_orn));
                const auto mask = pred.mask(i.source0,require);
                require(!mask.uniform && mask.bit == pred.masks[106].bit && pred.scc.empty());
                vcc_pair = previous_orn;
                return;
            }
            // The normal local-copy handler verifies the exact encoding,
            // source pair and any EXECZ target before popping the copy.
            require(i.destination.kind == K::ExecLo && pred.local_copy());
            if (complete) {
                require(pred.copies.back().pair == pair);
                expanded = {};
                pair = none;
                complete = false;
                recovering = false;
            }
            return;
        case O::SCbranchExecz:
            // Only the existing proven nonempty fallthrough is compatible.
            require(!complete && pred.local_copy());
            return;
        case O::SOrn2B64:
            // Only displace() proves both disjoint wave64 snapshots. Stop
            // admitting OR-NOT as soon as either reload starts. EXEC has
            // not changed, so the shared VCC | ~EXEC handler can use the
            // reaching lane predicate, check both SGPR writes and clear SCC.
            require(original.low != none && expanded.low != none && pair == none &&
                    i.destination.kind == K::ScalarRegister && pred.pair(i.destination) &&
                    i.rawWords[0] == (0x8b807e6au | (i.destination.reg << 16)));
            orn_pair = i.destination.reg;
            return;
        case O::SAndB64: {
            // Consume just the intact local WQM copy, in place. Its bit
            // is set on every represented lane. Neither spill is consumed.
            require(previous_vcc != none && pred.copies.size() == 1 && pred.local_copy());
            const auto local = pred.copies.back().pair;
            require(i.wordCount == 1 && i.sourceCount == 2 && i.dataDwordCount == 2 &&
                    i.destination.kind == K::ScalarRegister && pred.pair(i.destination) &&
                    i.destination.reg == local &&
                    i.source0.kind == K::ScalarRegister && i.source0.reg == local &&
                    i.source1.kind == K::ScalarRegister && i.source1.reg == previous_vcc &&
                    i.rawWords[0] == (0x87800000u | (local << 16) | (previous_vcc << 8) | local));
            const auto mask = pred.mask(i.source1,require);
            require(local != previous_vcc && pred.masks[local].bit.empty() &&
                    !mask.uniform && !pred.masks[106].uniform && mask.bit == pred.masks[106].bit);
            // The ordinary AND snapshots both operands, checks both writes
            // and clears SCC. Keep the restore obligation separately.
            filtered = Filter{pred.copies.back(),previous_vcc};
            pred.copies.pop_back();
            pred.masks[local] = {"true",false};
            return;
        }
        case O::VReadlaneB32: case O::VWritelaneB32:
        case O::SNop: case O::SWaitcnt: case O::SMovB32:
        case O::SCmpLtI32: case O::SCselectB64:
            return;
        case O::VMovB32: case O::VMulF32: case O::VMadF32:
        case O::VMacF32: case O::VAddF32: case O::VRsqF32:
            require(i.destination.kind == K::VectorRegister && i.destination.reg != high/64);
            return;
        default:
            require(i.family == ShaderRecompiler::RdnaInstructionFamily::SMEM &&
                    i.destination.kind == K::ScalarRegister);
        }
    }
};
}
