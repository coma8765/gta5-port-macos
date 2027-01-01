#pragma once
#include "archive_vector_memory.hpp"
#include <bitset>

namespace archive_graphics {
// Structural evidence only. This neither binds a view nor executes a loop.
// Called at the first X read after normal lowering has checked the saved
// pair, CMPX, retired multiply source, zero-to-one step and index ALU.
struct VertexCounterLoop {
    static constexpr unsigned prefix_size = 9; // seed through last index add
    unsigned bound, header, restore;
    std::array<unsigned,2> descriptors{};
    unsigned weight_base{}, element_base{};

    // Keep the actual issue order and register allocation. In particular
    // the last MAC need not read the last component of the last load.
    struct Update {
        unsigned source, destination;
        bool factor_first;
        bool operator==(const Update&) const = default;
    };
    struct Recurrence {
        std::array<unsigned,6> indices{};
        std::array<Update,12> updates{};
        unsigned factor{}, scale_bits{}, saved_exec{};
        std::bitset<256> pending;
        bool operator==(const Recurrence&) const = default;
    } arithmetic;
    bool separate_mac{};

    struct Join {
        Recurrence alternate;
        unsigned target, bound, element_base, weight_base, stride;
        bool vote{};
        std::array<unsigned,2> extra{};
        unsigned high_word{};
        bool operator==(const Join&) const = default;
    };
    std::optional<Join> join;

    static VertexCounterLoop prove(std::span<const ShaderRecompiler::RdnaInstruction> ops,
                                   unsigned saved, unsigned restore, const ScalarMemory& sm, ReadQueue queue,
                                   const auto& incoming, const auto& byte_counts, auto check) {
        auto first = arm(ops,saved,restore,sm,queue,incoming,byte_counts,false,check);
        // Failure of the optional join proof must leave the original local
        // stop intact. Never apply the first arm's VM retirements to its peer.
        struct Mismatch {};
        auto require = [](bool ok) { if (!ok) throw Mismatch{}; };
        try {
            using enum ShaderRecompiler::RdnaOpcode;
            const auto skip = std::ranges::find(ops,restore+4,&ShaderRecompiler::RdnaInstruction::programCounter);
            require(skip != ops.end() && skip->op == SBranch && skip->wordCount == 1 &&
                    skip->unsupportedReason.empty() && ops.end()-skip > 21);
            auto tail = ops.subspan(skip-ops.begin()+1);
            std::bitset<256> seeds;
            for (const auto& i : tail.first(12)) {
                const unsigned dst = i.destination.reg;
                require(i.op == VMovB32 && i.wordCount == 1 && i.unsupportedReason.empty() &&
                        i.rawWords[0] == (0x7e000280u | (dst << 17)) &&
                        !seeds.test(dst) && !queue.pending[dst]);
                seeds.set(dst);
            }
            tail = tail.subspan(12);
            const auto alt = arm(tail,saved,tail[3].branchTarget,sm,queue,incoming,byte_counts,true,require);
            const unsigned stride = ops[5].source0.reg;
            require(skip->branchTarget == alt.restore+4 &&
                    std::ranges::any_of(tail,[&](const auto& i) { return i.programCounter == skip->branchTarget; }) &&
                    first.separate_mac && alt.separate_mac && first.descriptors == alt.descriptors &&
                    first.bound == alt.bound && first.weight_base == alt.weight_base &&
                    first.element_base == alt.element_base && tail[5].source0.reg == stride &&
                    first.arithmetic.scale_bits == alt.arithmetic.scale_bits);
            for (unsigned base : first.descriptors)
                require(saved+1 < base || saved >= base+4);
            // Compare by logical component, independent of issue order,
            // temporary allocation and which operand holds the factor.
            auto mapping = [&](const Recurrence& r) {
                std::array<unsigned,12> result{};
                for (auto u : r.updates) {
                    require(seeds.test(u.destination));
                    for (unsigned j = 0; j < 12; ++j)
                        if (u.source == r.indices[3+j/4]+j%4) result[j] = u.destination;
                }
                return result;
            };
            require(mapping(first.arithmetic) == mapping(alt.arithmetic));
            first.join = Join{alt.arithmetic,skip->branchTarget,first.bound,first.element_base,first.weight_base,stride};
        } catch (Mismatch&) {}
        return first;
    }

private:
    static VertexCounterLoop arm(std::span<const ShaderRecompiler::RdnaInstruction> ops,
                                   unsigned saved, unsigned restore, const ScalarMemory& sm, ReadQueue queue,
                                   const auto& incoming, const auto& byte_counts, bool narrow, auto check) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        check(ops.size() > prefix_size && ops[0].rawWords[0] == 0xbeeb0380u &&
              ops[1].rawWords[0] == (0xbe80047eu | (saved << 16)) &&
              ops[2].op == VCmpxLtI32 && ops[2].source0.kind == K::VccHi &&
              ops[2].source1.kind == K::VectorRegister && ops[3].op == SCbranchExecz &&
              ops[3].branchTarget == restore && ops[4].op == VAddNcU32 &&
              ops[5].op == SMulI32 && ops[6].rawWords[0] == 0x816b816bu &&
              ops[7].op == VAddNcU32 && (narrow || ops[8].op == VAddNcU32));
        VertexCounterLoop loop{ops[2].source1.reg,ops[2].programCounter,restore};
        loop.arithmetic.saved_exec = saved;
        for (unsigned r = 0; r < queue.pending.size(); ++r)
            loop.arithmetic.pending[r] = queue.pending[r] != 0;
        check(byte_counts.contains(incoming.at(loop.bound)));
        const auto stride = ops[5].source0.reg;
        const unsigned prefix = prefix_size - unsigned(narrow);
        bool exact = ops[2].rawWords[0] == (0x7d22006bu | (loop.bound << 9)) &&
                     ops[5].rawWords[0] == (0x936a6b00u | stride) &&
                     (stride & ~1u) != saved;
        for (const auto& i : ops.first(prefix)) exact &= i.unsupportedReason.empty();
        // EXEC only loses lanes. At step k a surviving lane has k < bound
        // <= 255, so the one signed increment cannot overflow. No other
        // instruction may change EXEC, the bound, SCC or either scalar pair.
        std::bitset<256> invariant, defined;
        invariant.set(loop.bound);

        const auto index = [&](const auto& add, K word, unsigned& base) {
            const auto& a = add.source0;
            const auto& b = add.source1;
            check((a.kind == word && b.kind == K::VectorRegister) ||
                  (b.kind == word && a.kind == K::VectorRegister));
            base = a.kind == word ? b.reg : a.reg;
            check(!incoming.at(base).empty());
            invariant.set(base);
            // Plain scalar + VGPR, or full DWORD SDWA with the
            // sources exchanged and no extension or output modifiers.
            const unsigned scalar = word == K::VccHi ? 107 : 106;
            const unsigned bits = 0x4a000000u | (add.destination.reg << 17);
            exact &= (add.wordCount == 1 && add.rawWords[0] == (bits | (base << 9) | scalar)) ||
                     (add.wordCount == 2 && add.rawWords[0] == (bits | (scalar << 9) | 249) &&
                      add.rawWords[1] == (0x86060600u | base));
            return unsigned(add.destination.reg);
        };
        const auto weight = index(ops[4],K::VccHi,loop.weight_base);
        const auto element = index(ops[7],K::VccLo,loop.element_base);
        if (!narrow) check(ops[8].source0.kind == K::IntegerInlineConstant && ops[8].source0.value == 1 &&
              ops[8].source1.kind == K::VectorRegister && ops[8].source1.reg == element);
        const unsigned adjacent = narrow ? 0 : ops[8].destination.reg;
        if (!narrow)
            exact &= ops[8].wordCount == 1 &&
                     ops[8].rawWords[0] == (0x4a000081u | (adjacent << 17) | (element << 9));
        const std::array addresses{element,weight,adjacent};
        for (unsigned r : std::span(addresses).first(narrow ? 2 : 3)) {
            check(!invariant.test(r) && !defined.test(r));
            defined.set(r);
        }
        // Validate the two batches without registering any resources. Each
        // address is consumed before its own in-place load overwrites it.
        ops = ops.subspan(prefix);
        auto take = [&](RdnaOpcode op) -> const RdnaInstruction& {
            check(!ops.empty() && ops.front().op == op && ops.front().unsupportedReason.empty());
            const auto& i = ops.front();
            ops = ops.subspan(1);
            return i;
        };
        // Work on a private queue. A zero-trip edge retires no prior load.
        auto wait = [&](unsigned n) {
            check(take(SWaitcnt).rawWords[0] == (0xbf8c3f70u | n));
            queue.wait(n);
        };
        auto batch = [&](unsigned group, std::array<unsigned,3> indices) {
            const unsigned width = group ? 4 : 1;
            for (unsigned k = 0; k < (!group && narrow ? 2 : 3); ++k) {
                const auto& i = take(group ? BufferLoadFormatXyzw : BufferLoadFormatX);
                const unsigned base = i.source1.reg, addr = indices[k];
                check(i.family == F::MUBUF && i.wordCount == 2 && sm.direct(base,4) &&
                      i.rawWords[0] == (group ? 0xe00c2000u : 0xe0002000u) &&
                      (i.rawWords[1] & 0xffe00000u) == 0x80000000u &&
                      i.source0.reg == addr && i.destination.reg == addr && addr+width <= 256);
                if (!k) loop.descriptors[group] = base;
                check(loop.descriptors[group] == base);
                loop.arithmetic.indices[group*3+k] = addr;
                queue.issue(check);
                for (unsigned n = addr; n < addr+width; ++n) {
                    check(!invariant[n] && !queue.pending[n]);
                    queue.pending[n] = queue.issued;
                    defined.set(n);
                }
            }
        };
        batch(0,addresses);
        wait(1);
        auto triple = [&] {
            const auto& i = take(VLshlAddU32);
            check(!queue.pending[element] && i.rawWords[0] == (0xd7460000u | element) &&
                  i.rawWords[1] == ((256u+element) | (129u << 9) | ((256u+element) << 18)));
        };
        // With two X reads, VM(1) releases the complete element, but
        // the weight is still outstanding. There is no high byte merge.
        if (narrow) {
            triple();
            wait(0);
        }
        const auto& cvt = take(VCvtF32U32);
        check(!queue.pending[weight] && cvt.wordCount == 1 &&
              cvt.source0.kind == K::VectorRegister && cvt.source0.reg == weight && cvt.destination.reg == weight);
        auto scale = [&] {
            const auto& i = take(VMulF32);
            const unsigned factor = i.destination.reg;
            check(i.rawWords[0] == (0x100000ffu | (weight << 9) | (factor << 17)) &&
                  !invariant[factor] && factor != element);
            loop.arithmetic.factor = factor;
            loop.arithmetic.scale_bits = i.rawWords[1];
            loop.separate_mac = exact && cvt.rawWords[0] == (0x7e000d00u | (weight << 17) | weight) &&
                                i.wordCount == 2 && i.source0.kind == K::LiteralConstant;
            invariant.set(factor);
        };
        if (!narrow) {
            wait(0);
            const auto& combine = take(VLshlOrB32);
            check(combine.rawWords[0] == (0xd76f0000u | element) &&
                  combine.rawWords[1] == ((256u+adjacent) | (136u << 9) | ((256u+element) << 18)));
            scale();
            triple();
        }
        auto offset = [&](unsigned n) {
            const auto& add = take(VAddNcU32);
            const unsigned dst = add.destination.reg;
            check(add.rawWords[0] == (0x4a000080u | (dst << 17) | (element << 9) | n) &&
                  !invariant[dst] && dst != element && (!narrow || dst != weight));
            return dst;
        };
        const unsigned next = offset(1), last = offset(2);
        if (narrow) {
            scale();
            check(!invariant[next] && !invariant[last]);
        }
        batch(1,{element,next,last});
        // Each component feeds one distinct, initialized accumulator.
        std::bitset<256> consumed;
        const auto factor = loop.arithmetic.factor;
        for (unsigned k = 0; k < 12; ++k) {
            if (k == 0) wait(2);
            if (k == 3) wait(1);
            if (k == 7) wait(0);
            const auto& mac = take(VMacF32);
            const unsigned dst = mac.destination.reg;
            const bool reversed = mac.source0.reg == factor;
            const unsigned x = reversed ? mac.source1.reg : mac.source0.reg;
            check(mac.wordCount == 1 && mac.source0.kind == K::VectorRegister &&
                  mac.source1.kind == K::VectorRegister && (reversed || mac.source1.reg == factor) &&
                  !queue.pending[x] && !queue.pending[dst] && !consumed[x] && !defined[dst] && !invariant[dst] &&
                  !incoming[dst].empty() && std::ranges::any_of(std::span(loop.arithmetic.indices).last(3),
                      [&](unsigned base) { return x >= base && x < base+4; }));
            // VOP2 0x1f and 0x2b share a decoder name. Only the former
            // rounds its product before the addition. A fused instruction
            // can still describe memory evidence, never this recurrence.
            loop.separate_mac &= mac.family == F::VOP2 && mac.opcodeId == 0x1f &&
                mac.rawWords[0] == (0x3e000100u | (dst << 17) | (mac.source1.reg << 9) | mac.source0.reg);
            loop.arithmetic.updates[k] = {x,dst,reversed};
            consumed.set(x);
            defined.set(dst);
        }
        const auto& edge = take(SBranch);
        const auto& exit = take(SMovB64);
        check(queue.issued == queue.retired && edge.branchTarget == loop.header &&
              edge.programCounter+4 == restore && exit.programCounter == restore &&
              exit.rawWords[0] == (0xbefe0400u | saved));
        return loop;
    }
};
}
