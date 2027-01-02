#pragma once

#include "archive_pixel_exec_spill.hpp"
#include "archive_pixel_loop.hpp"
#include "archive_pixel_predicates.hpp"
#include <map>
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
        unsigned selected = none, false_value{}, true_value{};
    };
    std::optional<Filter> filtered;
    bool recovering = false;
    std::bitset<108> bypass; // SGPRs still outstanding on the taken VCCZ edge

    struct Cycle {
        PixelLoop work;
        unsigned key{}, gate{}, selected{}, match{};
        std::bitset<64> payload; // fixed scalar lanes read before the nested split
        std::string kept;
    };
    std::optional<Cycle> cycle;
    using Spills = std::map<unsigned,std::string>;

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

    // The first read displaces the saved pair. On subsequent trips it
    // reloads the counter written before the latch. The SGPR is scratch
    // in between. Carry the value of the fixed lane across the back edge.
    void begin(const ShaderRecompiler::RdnaProgram& program, unsigned header, unsigned latch,
               unsigned key, PixelPredicates& pred, PixelInputs& inputs, ScalarMemory& sm,
               Spills& spills, std::string& body, auto require) {
        require(!cycle && !filtered && !contains(key) && pred.copies.size() == 1 && pred.local_copy() &&
                pred.copies.back().restore_pc == latch+4 && pred.checked_latch(program,header,latch,latch+4) &&
                inputs.issued == inputs.retired && spills.at(key) == "0u");
        auto at = [&](unsigned pc) -> const Instruction& {
            const auto* i = FindInstructionAtProgramCounter(program,pc);
            require(i && i->unsupportedReason.empty());
            return *i;
        };
        const auto& test = at(header);
        require(test.op == O::SCbranchExecz && test.branchTarget == latch+4 &&
                at(latch).branchTarget == header);
        auto& c = cycle.emplace();
        auto& work = c.work;
        c.key = key;
        work.entry = header;
        work.latch = latch;
        work.counter = at(header+4).destination.reg;
        work.prefix = "spill" + std::to_string(header);
        c.kept = work.prefix + "Kept";

        // No other scalar use precedes the signed test. With a zero
        // seed and a positive inline bound, the first trip always reaches
        // the guarded wait and no returning trip can overflow the counter.
        unsigned pc = header+12;
        while (at(pc).op == O::VMovB32) {
            const auto& move = at(pc);
            require(move.wordCount == 1 && (move.source0.kind == K::IntegerInlineConstant ||
                                            move.source0.kind == K::FloatInlineConstant));
            pc += 4;
        }
        const auto& cmp = at(pc);
        const auto limit = cmp.source1.value;
        require(cmp.op == O::SCmpLtI32 && cmp.wordCount == 1 &&
                cmp.source0.kind == K::ScalarRegister && cmp.source0.reg == work.counter &&
                cmp.source1.kind == K::IntegerInlineConstant && limit && limit <= 64 &&
                cmp.rawWords[0] == (0xbf040000u | ((128u+limit)<<8) | work.counter));
        pc += 4;
        while (at(pc).op == O::SNop) pc += 4;
        require(at(pc).rawWords[0] == 0x85ea807eu && at(pc).op == O::SCselectB64 &&
                at(pc+4).op == O::SOrn2B64 && at(pc+4).destination.reg == work.counter &&
                at(pc+8).op == O::SMovB64 && at(pc+12).op == O::SAndB64 &&
                at(pc+16).op == O::SAndB64 && at(pc+20).op == O::SCbranchVccz);
        c.gate = pc+20;
        require(latch > c.gate+24 && at(latch-24).op == O::VWritelaneB32);
        for (const auto& i : program.instructions) {
            // The decoder fills branchTarget for non-branches such as NOP too.
            if (i.branchTarget >= header && i.branchTarget <= latch && IsDirectBranchOpcode(i.op))
                require(i.programCounter == latch && i.branchTarget == header);
            if (i.programCounter < header || i.programCounter > latch) continue;
            if (i.destination.kind != K::VectorRegister || i.op == O::VWritelaneB32) continue;
            require(i.destination.reg < work.writes.size() && i.destination.reg != key/64);
            work.writes.set(i.destination.reg);
        }
        body += "    bool " + c.kept + " = false;\n";
        work.begin(pred,inputs,sm,body,require);
        spills.at(key) = work.prefix;
    }

    bool counter_store(unsigned pc) const { return cycle && pc+24 == cycle->work.latch; }
    bool retained_arm(unsigned pc) const { return cycle && pc > cycle->work.latch+4; }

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

    unsigned scalar_key(const Instruction& i, auto require) const {
        require(i.source0.kind == K::VectorRegister && i.source0.reg == expanded.high/64 &&
                i.source1.kind == K::IntegerInlineConstant && i.source1.value < 64);
        const auto key = i.source0.reg*64 + i.source1.value;
        require(!contains(key));
        check_read(i,key,require);
        return key;
    }

    void read_scalar(const Instruction& i, const PixelPredicates::Region& arm, auto require) {
        const auto source = filtered->source;
        // The source pair has served both intersections. Replace its
        // low word only, using a fixed scalar spill in the same VGPR.
        // The ordinary lane handler verifies the reaching key and
        // pending writes. This transfer also ignores EXEC.
        require(arm.written[106] && i.destination.reg == source);
        const auto key = scalar_key(i,require);
        if (cycle) {
            require((key == cycle->key) == (filtered->selected != none));
            if (key != cycle->key) cycle->payload.set(key%64);
        }
        if (arm.written[source]) {
            // Each replacement needs a use of the preceding definition.
            require(filtered->reload == Reload::consumed);
            filtered->reload = Reload::ready;
        }
    }

    void consume_comparison(const Instruction& i, const PixelPredicates& pred, auto require) {
        const auto& arm = pred.regions.front();
        // Only the ordered comparison writes VCC_HI in this arm.
        // Consume that predicate before either word can be recycled.
        require(arm.written[106] && !pred.masks[106].bit.empty() && !pred.masks[106].uniform &&
                pred.literals[106].empty() && pred.literals[107].empty());
        if (filtered->selected != none) {
            // CMPX retains exactly the false lanes of the select.
            // Equality on the selected bits includes unordered inputs.
            const auto r = filtered->selected;
            require(i.op == O::VCmpxEqU32 && i.family == F::VOPC && i.wordCount == 1 &&
                    i.destination.kind == K::ExecLo && i.sourceCount == 2 &&
                    i.source0.kind == K::IntegerInlineConstant && i.source0.value == filtered->false_value &&
                    i.source1.kind == K::VectorRegister && i.source1.reg == r &&
                    i.rawWords[0] == (0x7da40000u | (r << 9) | (128u+i.source0.value)));
            return;
        }
        const auto dst = i.destination.reg;
        const auto a = i.source0.value, b = i.source1.value;
        require(i.op == O::VCndmaskB32 && i.family == F::VOP2 &&
                i.wordCount == 2 && i.sourceCount == 2 && i.destination.explicitSdwaDst &&
                i.destination.kind == K::VectorRegister && dst != expanded.high/64 &&
                i.source0.kind == K::IntegerInlineConstant && a <= 64 &&
                i.source1.kind == K::IntegerInlineConstant && b <= 64 && a != b &&
                i.rawWords[0] == (0x020000f9u | (dst << 17) | ((128u+b) << 9)) &&
                i.rawWords[1] == (0x86860600u | (128u+a)));
        filtered->selected = dst;
        filtered->false_value = a;
        filtered->true_value = b;
    }

    static void check_literal(const Instruction& i, auto require) {
        require(i.family == F::SOP1 && i.wordCount == 2 && i.sourceCount == 1 &&
                i.dataDwordCount == 1 && i.destination.kind == K::VccLo &&
                i.source0.kind == K::LiteralConstant && i.rawWords[0] == 0xbeea03ffu &&
                i.rawWords[1] == i.source0.value);
    }

    // CMPX narrowed EXEC but left VCC and SCC alone. EXECZ may skip
    // this entire suffix. Both regions track every scalar overwrite.
    void narrowed(const Instruction& i, const PixelPredicates& pred, const PixelInputs& inputs, auto require) {
        const auto& inner = pred.regions.back();
        const auto source = filtered->source;
        if (cycle && i.programCounter >= cycle->work.latch-24) {
            // Only the checked read, in-place +1 and ordered comparison
            // can have written these words. Both VCC halves must survive.
            require(inner.written[source] && !inner.written[source+1] &&
                    inner.written[106] && inner.written[107] && !pred.masks[106].bit.empty() &&
                    !pred.masks[106].uniform && !pred.literals[source].empty() &&
                    source == cycle->work.counter && filtered->reload == Reload::ready && bypass.any());
            if (counter_store(i.programCounter)) {
                const auto key = cycle->key;
                require(!pred.scc.empty() && i.op == O::VWritelaneB32 && i.wordCount == 2 &&
                        i.destination.kind == K::VectorRegister && i.destination.reg == key/64 &&
                        i.source0.kind == K::ScalarRegister && i.source0.reg == source &&
                        i.source1.kind == K::IntegerInlineConstant && i.source1.value == key%64 &&
                        i.rawWords[0] == (0xd7610000u | key/64) &&
                        i.rawWords[1] == (0x10000u | ((key%64)<<9) | source));
            }
            return; // lower() checks the two intersections and the latch.
        }
        if (inner.written[106]) {
            require(!inner.written[107] && !pred.literals[106].empty() && pred.masks[106].bit.empty() &&
                    inner.written[source] && !pred.literals[source].empty());
            if (i.op == O::VCmpLtF32) {
                // The increment leaves the literal intact. The shared
                // compare reads it before replacing both VCC words.
                const auto r = i.source1.reg;
                require(!pred.scc.empty() && i.family == F::VOPC && i.wordCount == 1 && i.sourceCount == 2 &&
                        i.destination.kind == K::VccLo && i.source0.kind == K::VccLo &&
                        i.source1.kind == K::VectorRegister && r != expanded.high/64 &&
                        i.rawWords[0] == (0x7c02006au | (r << 9)) && inputs.get(r,require) != inner.before[r]);
                return;
            }
            // Only the nested fixed-lane read can supply the increment.
            // The scalar ALU snapshots it before the in-place write and
            // records signed overflow in SCC, local to the fallthrough.
            require(pred.scc.empty() && i.op == O::SAddI32 && i.family == F::SOP2 && i.wordCount == 1 &&
                    i.destination.kind == K::ScalarRegister && i.destination.reg == source &&
                    i.source0.kind == K::ScalarRegister && i.source0.reg == source &&
                    i.source1.kind == K::IntegerInlineConstant && i.source1.value == 1 &&
                    i.rawWords[0] == (0x81008100u | (source << 16) | source));
            return;
        }
        require(pred.scc.empty());
        if (i.op == O::VReadlaneB32) {
            read_scalar(i,pred.regions.front(),require);
            return;
        }
        if (i.op == O::SMovB32) {
            require(inner.written[source] && !pred.masks[106].bit.empty());
            check_literal(i,require);
            return;
        }
        require((i.op == O::VAddF32 || (i.op == O::VMacF32 && i.opcodeId == 0x1f)) &&
                i.family == F::VOP2 && i.wordCount == 1 &&
                i.sourceCount == 2 && i.source0.kind == K::VectorRegister &&
                i.source1.kind == K::VectorRegister && i.destination.kind == K::VectorRegister &&
                i.destination.reg != expanded.high/64);
    }

    static bool literal_binary(const Instruction& i) {
        return i.family == F::VOP2 && i.wordCount == 2 && i.sourceCount == 2 &&
               i.source0.kind == K::LiteralConstant && i.source1.kind == K::VectorRegister &&
               (i.rawWords[0] & 511u) == 255u;
    }

    // Full, lane-local operations with no scalar or mask dependency.
    // Both guarded regions use the ordinary ALU for operand readiness,
    // source snapshots (including aliases) and the actual computation.
    static bool vector_math(const Instruction& i) {
        const bool binary = i.family == F::VOP2 && i.wordCount == 1 && i.sourceCount == 2 &&
            i.source1.kind == K::VectorRegister;
        const bool vectors = binary && i.source0.kind == K::VectorRegister;
        switch (i.op) {
        case O::VSubF32: case O::VMulF32: return vectors;
        case O::VMinF32: return vectors || literal_binary(i);
        case O::VMaxF32:
            return vectors || (binary && i.source0.kind == K::IntegerInlineConstant && !i.source0.value);
        case O::VMadF32:
            return i.family == F::VOP3 && i.wordCount == 2 && !(i.rawWords[0] & 0xff00u) &&
                   !(i.rawWords[1] >> 27) && i.source0.kind == K::VectorRegister &&
                   i.source1.kind == K::VectorRegister && i.source2.kind == K::VectorRegister;
        case O::VMadmkF32:
            return i.family == F::VOP2 && i.wordCount == 2 && i.opcodeId == 0x20 &&
                   i.source0.kind == K::VectorRegister && i.source1.kind == K::LiteralConstant &&
                   i.source2.kind == K::VectorRegister;
        case O::VSqrtF32:
            return i.family == F::VOP1 && i.wordCount == 1 && i.source0.kind == K::VectorRegister;
        default: return false;
        }
    }

    // The VCCZ decision precedes any scratch writes. Even an empty EXEC
    // can reach these scalar instructions. Translate the fallthrough with
    // its own definitions and let join() forget every written word. The
    // independent local pair, including helper bits, still gates VGPRs.
    void guarded(const Instruction& i, const PixelPredicates& pred, const PixelInputs& inputs, auto require) {
        const auto& arm = pred.regions.back();
        const auto source = filtered->source;
        require(arm.condition == pred.masks[arm.restore].bit && pred.scc.empty());
        if (arm.written[107]) {
            consume_comparison(i,pred,require);
            return;
        }
        if (i.op == O::VCmpGtF32) {
            // The previous low literal and the waited reload have both
            // been read. Compare the literal in this instruction against
            // a full definition made under this same EXEC, helpers included.
            // write_pair kills both scalar words. Only the lane predicate
            // inside this guard is usable, never a wave-wide zero flag.
            const auto r = i.source1.reg;
            require(filtered->reload == Reload::consumed && filtered->can_replace_literal &&
                    arm.written[106] && !pred.literals[106].empty() &&
                    pred.literals[107].empty() && pred.masks[106].bit.empty() &&
                    i.family == F::VOPC && i.wordCount == 2 && i.sourceCount == 2 &&
                    i.destination.kind == K::VccLo && i.source0.kind == K::LiteralConstant &&
                    i.source1.kind == K::VectorRegister && r != expanded.high/64 &&
                    i.rawWords[0] == (0x7c0800ffu | (r << 9)) && i.rawWords[1] == i.source0.value &&
                    inputs.get(r,require) != arm.before[r]);
            return;
        }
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
            require(!arm.written[106] || filtered->can_replace_literal);
            check_literal(i,require);
            filtered->can_replace_literal = false;
            return;
        }
        if (i.op == O::VReadlaneB32) {
            read_scalar(i,arm,require);
            return;
        }
        require(i.destination.kind == K::VectorRegister && i.destination.reg != expanded.high/64);
        if (i.op == O::VSubF32 && literal_binary(i)) return;
        // From here on, accept only full lane-local writes. The shared
        // ALU handlers validate modifiers and read operands before put().
        require(arm.written[106] && arm.written[source]);
        if (vector_math(i)) return;
        const bool binary = i.family == F::VOP2 && i.wordCount == 1 && i.sourceCount == 2 &&
            i.source1.kind == K::VectorRegister;
        switch (i.op) {
        case O::VSubF32: case O::VSubrevF32:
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
        case O::VMacF32:
            // Only the unmodified, non-fused VOP2 form. The shared MAC
            // reads both factors and the old destination before put(),
            // including when a factor aliases the accumulator.
            require(binary && i.source0.kind == K::VectorRegister && i.opcodeId == 0x1f);
            return;
        case O::VAddF32:
            if (literal_binary(i)) return;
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

    // A returning lane participated in every previous increment. Thus
    // its induction value agrees with the wave counter even if the lane
    // holding that scalar is inactive. Lanes leaving at CMPX keep their
    // pre-increment VGPRs. Only that exit remains in the local EXEC copy.
    bool lower(const ShaderRecompiler::RdnaProgram& program, const Instruction& i,
               PixelPredicates& pred, PixelInputs& inputs, Spills& spills,
               std::string& body, auto require) {
        auto& c = *cycle;
        auto& work = c.work;
        const unsigned pc = i.programCounter;
        if (retained_arm(pc)) return retained(program,i,pred,inputs,spills,require);
        if (pc == work.latch+4) return false; // ordinary local EXEC restore
        auto leave = [&](const std::string& condition, bool keep) {
            body += "        if (" + condition + ") {\n";
            work.transfer(inputs,body,keep,require);
            if (keep) body += "            " + c.kept + " = true;\n";
            body += "            break;\n        }\n";
        };
        if (pc == c.gate) {
            require(filtered && filtered->intersected && filtered->source == work.counter);
            // At the bound the working set is empty. Inactive VCC bits
            // can still cause fallthrough, but only to a redundant wait,
            // scalar scratch writes and the inner EXECZ bypass.
            leave("!" + pred.masks[filtered->copy.pair].bit,false);
        }
        if (pc < work.latch-24) {
            if (i.op == O::SCbranchExecz) {
                require(pred.regions.size() == 2 && !pred.regions.back().target);
                // Every lane reaches this split on its first trip.
                // Record only definitions available by that point.
                leave("!" + pred.regions.back().condition,true);
            }
            return false;
        }
        require(filtered && pred.regions.size() == 2 && inputs.issued == inputs.retired);
        const auto local = filtered->copy.pair;
        if (counter_store(pc)) {
            require(spills.at(c.key) == work.prefix);
            return false; // retain all ordinary lane and protected-pair checks
        }
        require(i.wordCount == 1 && spills.at(c.key) == pred.literals[work.counter]);
        switch (work.latch-pc) {
        case 16:
            require(i.op == O::SAndn2B64 && i.rawWords[0] == 0x8afe6a7eu);
            // VCC is zero outside the working set, so removing it from
            // both EXEC and the saved set cannot remove an earlier exit.
            leave(pred.masks[106].bit,false);
            pred.scc.clear();
            return true;
        case 12:
            require(i.op == O::SAndn2B64 && i.rawWords[0] == (0x8a806a00u | (local<<16) | local));
            return true;
        case 8:
            require(i.op == O::SCbranchExecz && i.rawWords[0] == 0xbf880002u &&
                    i.branchTarget == filtered->copy.restore_pc);
            return true;
        case 4:
            require(i.op == O::VMovB32 && i.destination.reg == filtered->selected &&
                    i.source0.kind == K::IntegerInlineConstant && !i.source0.value &&
                    i.rawWords[0] == (0x7e000280u | (filtered->selected<<17)));
            return false;
        default:
            require(pc == work.latch && i.op == O::SBranch && i.branchTarget == work.entry &&
                    filtered->copy.restore_pc == pc+4 && pred.copies.empty());
        }
        work.transfer(inputs,body,false,require);
        body += "        " + work.prefix + " = " + spills.at(c.key) + ";\n    }\n";
        // The last wave-wide write may have occurred after this lane
        // left. Neither its old nor its new value is a post-loop scalar.
        spills.erase(c.key);
        for (unsigned r = 0; r < work.writes.size(); ++r) if (work.writes[r]) {
            inputs.packed[r] = 0;
            inputs.regs[r] = work.defined[r] ? work.carried(r) : "";
            pred.conditional.set(r,!work.defined[r]);
        }
        pred.forget_writes(pred.regions.front());
        pred.regions.clear();
        pred.scc.clear();
        pred.masks[local] = {};
        pred.copies.push_back(filtered->copy);
        c.selected = filtered->selected;
        c.match = filtered->true_value;
        filtered.reset();
        bypass.reset(); // the nonempty first iteration retired the x16
        return true;
    }

    // Start a temporary with a full write under the retained EXEC. A
    // source written in this same straight-line arm covers helpers too.
    // The shared ALU reads it before put(), so an undefined self-alias
    // cannot supply its own input. Never manufacture a value for EXECZ.
    static void retained_definition(const Instruction& i, const PixelPredicates::Region& arm,
                                    const PixelInputs& inputs, const Spills& spills, auto require) {
        const unsigned dst = i.destination.reg;
        auto unspilled = [&](unsigned r) {
            const auto spill = spills.lower_bound(r*64);
            return spill == spills.end() || spill->first/64 != r;
        };
        require(dst >= inputs.allocated && unspilled(dst));
        auto local = [&](unsigned r) {
            return r < arm.before.size() && unspilled(r) && inputs.get(r,require) != arm.before[r];
        };
        if (i.op == O::VAddF32) {
            const unsigned src = i.source1.reg;
            require(literal_binary(i) && local(src) &&
                    i.rawWords[0] == (0x060000ffu | (dst<<17) | (src<<9)) &&
                    i.rawWords[1] == i.source0.value);
            return;
        }
        // The two-vector MAX and SUB read both current lane values and
        // replace a full DWORD. Leave fmax and ordered x-y to the ALU.
        if (i.op == O::VMaxF32 || i.op == O::VSubF32) {
            const unsigned x = i.source0.reg, y = i.source1.reg;
            const auto op = i.op == O::VMaxF32 ? 0x20000100u : 0x08000100u;
            require(vector_math(i) && i.source0.kind == K::VectorRegister &&
                    local(x) && local(y) &&
                    i.rawWords[0] == (op | (dst<<17) | (y<<9) | x));
            return;
        }
        // MADMK reads factor * literal + addend, never the old destination.
        // Either source may have a bypass value. Require a newer definition
        // for each under this EXEC, leaving both entry versions for join().
        const unsigned factor = i.source0.reg, addend = i.source2.reg;
        require(i.op == O::VMadmkF32 && vector_math(i) && i.sourceCount == 3 &&
                local(factor) && local(addend) &&
                i.rawWords[0] == (0x40000100u | (dst<<17) | (addend<<9) | factor) &&
                i.rawWords[1] == i.source1.value);
    }

    // CMPX immediately retests the selected true value. Only those
    // lanes survived in the restored set, and none executed the latch
    // move. The outer spill reload is unconditional even on EXECZ.
    bool retained(const ShaderRecompiler::RdnaProgram& program, const Instruction& i,
                  PixelPredicates& pred, const PixelInputs& inputs, const Spills& spills, auto require) {
        auto& c = *cycle;
        const auto pc = i.programCounter;
        if (pc == c.work.latch+8) {
            require(!pred.guarded() && pred.copies.empty() && !filtered &&
                    i.op == O::VCmpxEqU32 && i.wordCount == 1 && i.destination.kind == K::ExecLo &&
                    i.source0.kind == K::IntegerInlineConstant && i.source0.value == c.match &&
                    i.source1.kind == K::VectorRegister && i.source1.reg == c.selected &&
                    i.rawWords[0] == (0x7da40000u | (c.selected<<9) | (128u+c.match)) &&
                    inputs.get(c.selected,require) == c.work.carried(c.selected));
            pred.enter(c.kept,pc,0,pred.none,inputs,require);
            return true;
        }
        require(pred.regions.size() == 1 && pred.regions.front().condition == c.kept);
        auto& arm = pred.regions.front();
        if (pc == c.work.latch+12) {
            require(i.op == O::SCbranchExecz && i.wordCount == 1 &&
                    (i.rawWords[0] & 0xffff8000u) == 0xbf880000u &&
                    i.branchTarget == pc+4+4*(i.rawWords[0] & 0xffffu));
            const auto* reload = FindInstructionAtProgramCounter(program,i.branchTarget);
            require(reload && reload->op == O::VReadlaneB32 && reload->unsupportedReason.empty() &&
                    !(reload->destination.reg & 1u));
            check_read(*reload,expanded.low,require);
            arm.target = i.branchTarget;
            return true;
        }
        require(pc < arm.target);
        if (i.op == O::SMovB32) {
            if (i.destination.kind == K::VccLo) {
                require(!arm.written[106]);
                check_literal(i,require);
            } else {
                require(arm.written[106] && !arm.written[107] && i.destination.kind == K::VccHi &&
                        i.family == F::SOP1 && i.wordCount == 2 && i.source0.kind == K::LiteralConstant &&
                        i.rawWords[0] == 0xbeeb03ffu && i.rawWords[1] == i.source0.value);
            }
            return false;
        }
        const auto scratch = c.work.counter;
        if (i.op == O::VReadlaneB32) {
            // Only the counter lane could change on a returning trip.
            // Re-read an invariant payload via the normal spill map even
            // when its source lane is inactive. Reuse the dead SGPR as
            // scratch. join() forgets that definition at the EXECZ target.
            const auto key = scalar_key(i,require);
            require(key != c.key && c.payload[key%64] && i.destination.reg == scratch &&
                    !arm.written[scratch] && pred.literals[scratch].empty() &&
                    pred.masks[scratch].bit.empty() && pred.scc.empty() &&
                    arm.written[106] && arm.written[107]);
            return false;
        }
        require(i.destination.kind == K::VectorRegister && i.destination.reg != expanded.high/64);
        const bool reloaded = arm.written[scratch];
        if (reloaded) {
            const auto dst = i.destination.reg;
            require(!pred.literals[scratch].empty() && !arm.written[scratch+1] &&
                    dst < arm.before.size());
            // An empty entry stays empty in arm.before. The only reads
            // before join() are lane-local under the unchanged guard.
            // At the expanded reload join() drops every such definition.
            if (arm.before[dst].empty() && inputs.regs[dst].empty())
                retained_definition(i,arm,inputs,spills,require);
            if (vector_math(i)) return false;
        }
        require(i.family == F::VOP2 && i.sourceCount == 2 && i.source1.kind == K::VectorRegister);
        if (i.op == O::VSubF32) {
            require(literal_binary(i) ||
                    (i.wordCount == 1 && i.source0.kind == K::ScalarRegister &&
                     i.source0.reg < 106 && (!arm.written[i.source0.reg] || i.source0.reg == scratch)));
            return false;
        }
        require(i.op == O::VAddF32);
        if (i.wordCount == 1 && i.source0.kind == K::FloatInlineConstant) return false;
        if (reloaded && literal_binary(i)) return false;
        if (reloaded && i.source0.kind == K::VccHi) {
            // A separate literal, never the high bits of a ballot.
            require(arm.written[107] && !pred.literals[107].empty() &&
                    i.wordCount == 2 && i.destination.explicitSdwaDst &&
                    (i.rawWords[0] & 511u) == 249u && i.rawWords[1] == 0x3686066bu);
            return false;
        }
        require(arm.written[106] && arm.written[107] && !pred.literals[106].empty() &&
                i.wordCount == 2 && i.destination.explicitSdwaDst && i.source0.kind == K::VccLo &&
                (i.rawWords[0] & 511u) == 249u && (i.rawWords[1] & ~0x10000000u) == 0x2686066au);
        return false;
    }

    // The lane handlers check the keys and pending writes. Keep the two
    // stores adjacent and the two reloads adjacent. Permit only operations
    // with known effects while the snapshot is live.
    void check(const Instruction& i, PixelPredicates& pred, const PixelInputs& inputs,
               ScalarMemory& sm, bool& pending, auto require) {
        if (!live()) return;
        const auto previous_orn = std::exchange(orn_pair,none);
        const auto previous_vcc = std::exchange(vcc_pair,none);
        const auto& [high,low] = next();
        if (retained_arm(i.programCounter)) {
            if (pred.guarded() && pred.regions.back().target == i.programCounter) {
                // Join before the checked, EXEC-independent expanded reload.
                cycle.reset();
                recovering = true;
            }
            return; // lower() validates the retained arm after the ordinary modifier checks
        }
        if (pred.guarded()) {
            require(filtered && filtered->intersected && pred.regions.size() <= 2 &&
                    pred.regions.front().restore == filtered->copy.pair &&
                    pred.regions.front().target == filtered->copy.restore_pc);
            if (pred.regions.size() == 2) {
                const auto& inner = pred.regions.back();
                require(filtered->selected != none && inner.restore == filtered->copy.pair);
                if (!inner.target) {
                    // The shared EXECZ handler checks the restore and
                    // joins this region before the outer VCCZ region.
                    require(i.op == O::SCbranchExecz && i.wordCount == 1 &&
                            (i.rawWords[0] & 0xffff8000u) == 0xbf880000u &&
                            i.branchTarget == filtered->copy.restore_pc);
                    return;
                }
                require(inner.outer_restore && inner.target == filtered->copy.restore_pc);
                if (i.programCounter != inner.target) {
                    narrowed(i,pred,inputs,require);
                    return;
                }
            }
            if (i.programCounter != filtered->copy.restore_pc) {
                guarded(i,pred,inputs,require);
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
                        (pred.regions.front().written & bypass).none());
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
