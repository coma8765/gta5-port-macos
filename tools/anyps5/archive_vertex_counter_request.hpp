#pragma once
#include "archive_vertex_counter.hpp"
#include <cfenv>
#include <limits>

namespace archive_graphics {
// Resolve one step or the entire linked, contiguous draw at this stop.
// Evidence owns no guest spans and authorizes no dispatch. A step
// says nothing about other lanes in the same wave.
struct VertexCounterRequest final : std::runtime_error {
    using Words = std::array<uint32_t,4>;
    static constexpr unsigned trip_words = 3 + 3*4; // X, X, X, then three XYZW
    struct Selection {
        unsigned key_root, table_root, key_offset, table_offset;
        uint64_t key_pointer, table_pointer;
        uint32_t key;
        Words raw_descriptor;
        bool operator==(const Selection&) const = default;
    };
    struct XY {
        unsigned descriptor_word, addend_offset, index;
        bool operator==(const XY&) const = default;
    };
    struct Inputs {
        unsigned vertices;
        uint64_t allocation;
        std::array<unsigned,7> inputs{}; // SGPR roots and exact scalar word
        std::optional<Selection> selection;
        std::vector<Selection> later;
        std::vector<Words> prefix_descriptors, pending_descriptors;
        std::vector<uint32_t> prefix_words;
        uint32_t stride{};
        std::array<Words,4> descriptors{}; // scalar, packed, indices, records
        bool operator==(const Inputs&) const = default;
    };
    struct Step : Inputs {
        unsigned id, iteration;
        uint32_t packed{};
        std::optional<XY> xy;
        std::vector<Words> pending_data;
        std::array<unsigned,6> indices{};
        std::array<Words,6> data{};
        bool active{};
        bool operator==(const Step&) const = default;
    };

    struct Draw : Inputs {
        std::optional<VertexCounterLoop::Recurrence> recurrence;
        std::optional<VertexCounterLoop::Join> join;
        unsigned active_vertices{};
        uint64_t iterations{};
        std::optional<XY> first_xy;
        // Exact words in vertex, iteration and issue order. Packed counts
        // delimit lanes, and the index words determine all record addresses.
        std::vector<uint32_t> selected;
        bool operator==(const Draw&) const = default;
    };

    // A table pointer and its view displacement must depend on the
    // same retired DWORD, including the word number of a paired load.
    static bool selected_view(const MetalStage& stage, unsigned n, unsigned selectors = 1) {
        using E = ScalarOffset;
        const unsigned t = stage.reads.size()-selectors+n;
        const auto& table = stage.reads[t];
        const auto& input = stage.buffers[n];
        if (!table.raw || table.parent != -1 || table.program || table.bytes != 16 ||
            !table.soffset || input.descriptor.computed.size() != 4) return false;
        const auto source = table.soffset.terms.front();
        if (source.op != E::loaded || source.value >= stage.reads.size()-selectors) return false;
        const auto& meta = stage.reads[source.value];
        if (!meta.raw || meta.parent != -1 || meta.program || meta.soffset ||
            source.word >= meta.bytes/4) return false;
        for (unsigned j = 0; j < 3; ++j)
            if (input.descriptor.computed[j] != E{{{E::loaded,t,j}}}) return false;
        const E key{{source}};
        const auto literal = [](unsigned n) { return E{{{E::literal,n}}}; };
        const auto offset = E::combine(E::shr,key,literal(14));
        const auto index = E::combine(E::bit_and,key,literal(31));
        return input.base_offset == E::combine(E::bit_and,offset,literal(4095)) &&
               table.soffset == E::combine(E::shl,index,literal(4));
    }

    // XYZ still uses the second selector. XY instead uses an intact
    // user descriptor and ((id + addend - origin) << 2) + 3. Trace both
    // scalar operands through the selector scratch writes. The origin
    // must be the high word of the very pair supplying the stride.
    static bool indexed_xy(std::span<const ShaderRecompiler::RdnaInstruction> tail,
                           unsigned stride, unsigned pair, const MetalStage& stage,
                           const ScalarMemory& sm, const VertexCounterLoop& loop) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using E = ScalarOffset;
        const auto& add = tail[2];
        const auto& xy = tail[7];
        const auto& view = stage.buffers.back();
        const unsigned bias = add.source1.reg, sum = add.destination.reg;
        const unsigned index = xy.source0.reg, base = xy.source1.reg;
        const unsigned tmp = tail[14].destination.reg;
        if (pair+1 >= stage.reads.size()-2 || stride >= 105 ||
            stage.reads[pair].bytes != 8 || !stage.reads[pair+1].prefix() ||
            stage.reads[pair+1].bytes != 4 || stage.reads[pair+1].sgpr != stage.reads[pair].sgpr ||
            add.source1.kind != K::ScalarRegister ||
            sm.value(stride+1) != E{{{E::loaded,pair,1}}} ||
            sm.value(bias) != E{{{E::loaded,pair+1,0}}}) return false;
        if (tail[0].rawWords[0] != (0x81eb0080u | ((stride+1) << 8)) ||
            add.rawWords[0] != (0xd76d0000u | sum) ||
            add.rawWords[1] != (261u | (bias << 9) | (107u << 18)) ||
            tail[3].rawWords[0] != 0x926a8090u ||
            tail[4].rawWords[0] != (0xbf088100u | stride) ||
            tail[5].rawWords[0] != (0xd7460000u | index) ||
            tail[5].rawWords[1] != ((256u+sum) | (130u << 9) | (131u << 18)) ||
            sum == index || tail[6].destination.reg == index ||
            tail[6].rawWords[0] != (0x34000082u | (sum << 9) | (tail[6].destination.reg << 17)))
            return false;
        if (xy.op != BufferLoadFormatXy || xy.rawWords[0] != 0xe0042000u ||
            (xy.rawWords[1] >> 24) != 128 || !sm.direct(base,4) ||
            view.descriptor != DescriptorRef{-1,base-8} || view.base_offset ||
            view.typed != TypedFormat::none || view.formatted_words != 2 ||
            view.extent != 8 || view.formatted_offset) return false;
        // VM(2) releases X alone. VM(0) precedes the high-half move
        // from Y and vector compare, which must preserve the scalar guard.
        return tail[8].rawWords[0] == 0xbf8c3f72u && tail[13].rawWords[0] == 0xbf8c3f70u &&
               tmp != loop.bound && tmp != loop.element_base && tmp != loop.weight_base &&
               tail[14].rawWords[0] == (0x7e0002f9u | (tmp << 17)) &&
               tail[14].rawWords[1] == (0x50600u | (xy.destination.reg+1u)) &&
               tail[15].rawWords[0] == (0x7d8800f9u | (tmp << 9)) &&
               tail[15].rawWords[1] == (0x0686806au | (tail[15].destination.reg << 8)) &&
               tail[16].op == SCbranchScc0;
    }

    // Each additional selector interleaves one earlier VM issue. Only
    // the oldest (packed X) retires before the count is extracted.
    static bool overlapping_inputs(std::span<const ShaderRecompiler::RdnaInstruction> before,
                                   unsigned stride, unsigned stride_read, const MetalStage& stage,
                                   unsigned& packed_reg, bool xy) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        const unsigned count = xy ? 2 : stage.buffers.size();
        const auto tail = before.last(xy ? 17 : 8);
        if (count < 2 || count > 3 || stage.reads.size() <= count) return false;
        if (!xy && (tail[0].rawWords[0] != (0xbf088100u | stride) || tail[7].op != SCbranchScc0 ||
                    tail[2].rawWords[0] != 0xbf8c3f70u+count-1)) return false;
        const auto first = std::ranges::find_if(before,[](const auto& i) {
            return i.op == SLoadDword || i.op == SLoadDwordx2;
        });
        auto ops = before.subspan(first-before.begin());
        std::vector<ScalarOffset::Term> keys;
        unsigned r = 0;
        while (!ops.empty() && ops.front().op != SWaitcnt) {
            const auto& i = ops.front();
            ops = ops.subspan(1);
            if (i.op == SNop || (i.op == SMovB32 && i.source0.kind == K::LiteralConstant &&
                                 i.destination.kind == K::ScalarRegister)) continue;
            if (r >= stage.reads.size()-count) return false;
            const auto& read = stage.reads[r];
            if (read.raw) {
                if ((i.op != SLoadDword && i.op != SLoadDwordx2) || read.program ||
                    read.parent != -1 || read.soffset) return false;
                for (unsigned word = 0; word < read.bytes/4; ++word)
                    keys.push_back({ScalarOffset::loaded,r,word});
            } else if (!read.prefix() || (i.op != SBufferLoadDword && i.op != SBufferLoadDwordx4 &&
                       i.op != SBufferLoadDwordx16 && !(xy && r == stride_read && i.op == SBufferLoadDwordx2)))
                return false;
            const auto stride_op = xy ? SBufferLoadDwordx2 : SBufferLoadDword;
            if ((r == stride_read) != (i.op == stride_op && i.destination.reg == stride)) return false;
            ++r;
        }
        if (r != stage.reads.size()-count || stride_read >= r || keys.size() != count ||
            ops.size() != 20*count+tail.size() || ops.front().rawWords[0] != 0xbf8cc07fu) return false;
        ops = ops.subspan(1);
        for (unsigned n = 0; n < count; ++n) {
            if (!selected_view(stage,n,count)) return false;
            const auto key_word = stage.reads[r+n].soffset.terms.front();
            if (std::erase(keys,key_word) != 1) return false;
            // Seven selector instructions, table load, LGKM drain and
            // ten scalar control operations. X issues after the next
            // compare, the first XYZ after the next offset extraction.
            const auto group = ops.first(n ? 20 : 19);
            ops = ops.subspan(group.size());
            const unsigned gap = n == 1 ? 4 : 1;
            auto at = [&](unsigned k) -> const auto& { return group[k+(n && k >= gap)]; };
            const auto& load = n+1 == count ? tail[1] : ops[n ? 1 : 4];
            const auto& view = stage.buffers[n];
            if (load.rawWords[0] != (n ? 0xe0082000u : 0xe0002000u) ||
                view.typed != TypedFormat::none || view.formatted_words != (n ? 3u : 1u) ||
                view.extent != 4*view.formatted_words || view.formatted_offset) return false;
            if (!n) packed_reg = load.destination.reg;
            const unsigned index = load.source0.reg;
            const unsigned key = at(1).source0.reg;
            const unsigned flag = n ? 107 : 106;
            const unsigned mask = (at(4).rawWords[0] >> 16) & 127;
            const unsigned low = (at(2).rawWords[0] >> 16) & 127;
            const unsigned shift = (at(5).rawWords[0] >> 16) & 127;
            // The shift must consume the same low bits that follow
            // the flag extraction. The select may not kill that source.
            if (at(0).op != SBfeU32 || at(0).source0.reg != key || at(0).rawWords[1] != 0xc000eu ||
                at(0).destination.reg == key || at(1).source0.kind != K::ScalarRegister ||
                at(1).rawWords[0] != (0x9380ff00u | (flag << 16) | key) ||
                at(1).rawWords[1] != 0x1001au || low == flag ||
                at(2).rawWords[0] != (0x87009f00u | (low << 16) | key) ||
                at(3).rawWords[0] != (0xbf060080u | (flag << 8)) ||
                at(4).rawWords[0] != (0x8580807eu | (mask << 16)) ||
                (mask & 1) || (low & ~1u) == mask || (shift & ~1u) == mask ||
                at(5).rawWords[0] != (0x8f008400u | (shift << 16) | low) ||
                at(7).op != SLoadDwordx4 || (at(7).rawWords[1] >> 25) != shift ||
                at(8).rawWords[0] != 0xbf8cc07fu) return false;
            if (mask == 106) {
                if (at(6).rawWords[0] != (0x02000b08u | (index << 17))) return false;
            } else if (at(4).destination.kind != K::ScalarRegister ||
                       at(6).rawWords[0] != (0xd5010000u | index) ||
                       at(6).rawWords[1] != (0x20b08u | (mask << 18))) return false;
            for (unsigned j = 9; j < 19; ++j) {
                const auto op = at(j).op;
                if (op != SAndB32 && op != SBfeU32 && op != SLshlB32 && op != SOrB32 &&
                    op != SLshl4AddU32 && op != SBfeU64 && op != SCmpEqU32 &&
                    op != SCselectB32) return false;
            }
        }
        return true;
    }

    // Follow an EXEC/zero select through CNDMASK before the descriptor
    // load reuses the saved predicate pair. The metadata DWORD drives
    // both the index choice and two independently checked displacements.
    static bool computed_input(std::span<const ShaderRecompiler::RdnaInstruction> before,
                               unsigned stride, const MetalStage& stage) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        if (!selected_view(stage,0) || stage.reads[0].bytes != 4) return false;
        const auto load = std::ranges::find(before,SLoadDword,&RdnaInstruction::op);
        if (load == before.end()) return false;
        const auto ops = before.subspan(load-before.begin());
        const auto tail = before.last(8);
        const bool vote = tail[7].op == SCbranchVccz;
        if (ops.size() != (vote ? 34u : 32u)) return false;
        const unsigned key_reg = ops[0].destination.reg;
        if (ops[0].destination.kind != K::ScalarRegister || key_reg == stride) return false;
        for (const auto& move : ops.subspan(1,2))
            if (move.op != SMovB32 || move.source0.kind != K::LiteralConstant ||
                move.destination.kind != K::ScalarRegister || move.destination.reg == key_reg) return false;
        if (ops[3].op != SBufferLoadDword ||
            ops[3].destination.reg != stride || ops[4].rawWords[0] != 0xbf8cc07fu ||
            ops[5].op != SBfeU32 || ops[5].destination.reg == key_reg ||
            ops[6].rawWords[0] != (0x93eaff00u | key_reg) || ops[6].rawWords[1] != 0x1001au ||
            ops[7].op != SAndB32 || ops[7].destination.kind != K::VccHi ||
            ops[8].rawWords[0] != 0xbf066a80u || ops[9].op != SCselectB64 ||
            ops[9].source0.kind != K::ExecLo || ops[9].source1.kind != K::IntegerInlineConstant ||
            ops[9].source1.value || ops[9].destination.kind != K::ScalarRegister ||
            ops[10].op != SLshlB32 || ops[10].destination.kind != K::VccLo ||
            ops[11].rawWords[0] != (0xd5010000u | tail[1].source0.reg) ||
            ops[11].rawWords[1] != (0x20b08u | (ops[9].destination.reg << 18)) ||
            ops[12].op != SLoadDwordx4) return false;
        // The alternate scheduling snapshots the same uniform stride
        // comparison as EXEC/zero, then copies that intact pair to VCC.
        if (vote) {
            const unsigned pair = ops[14].destination.reg;
            if (ops[13].rawWords[0] != (0xbf088100u | stride) ||
                ops[14].rawWords[0] != (0x8580807eu | (pair << 16)) ||
                ops[14].destination.kind != K::ScalarRegister || (pair & 1) ||
                tail[0].rawWords[0] != (0xbeea0400u | pair)) return false;
        } else if (tail[0].rawWords[0] != (0xbf088100u | stride) || tail[7].op != SCbranchScc0)
            return false;
        const auto finish = ops.subspan(vote ? 15 : 13,11);
        if (finish.front().rawWords[0] != 0xbf8cc07fu) return false;
        for (const auto& op : finish.subspan(1)) {
            if (op.op != SAndB32 && op.op != SBfeU32 && op.op != SLshlB32 &&
                op.op != SOrB32 && op.op != SLshl4AddU32 && op.op != SBfeU64 &&
                op.op != SCmpEqU32 && op.op != SCselectB32) return false;
            if (vote && op.destination.kind == K::ScalarRegister) {
                const unsigned first = op.destination.reg;
                const unsigned last = first + (op.op == SBfeU64);
                const unsigned pair = ops[14].destination.reg;
                if (first <= pair+1 && last >= pair) return false;
            }
        }
        return true;
    }

    // At the first loop load the normal translator has already checked
    // operand readiness. Trace the packed word back to an unconditional
    // unmodified vertex ID load and the stride to the same retired SMEM
    // word used by the branch, initial weight base and loop product.
    static std::optional<VertexCounterRequest> match(
            std::span<const ShaderRecompiler::RdnaInstruction> before,
            const VertexCounterLoop& loop, const MetalStage& stage,
            const ScalarMemory& sm, const auto& incoming, unsigned pc) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        const bool overlap = stage.buffers.size() > 1;
        const bool computed = stage.reads.size() == 3;
        if (before.size() < VertexCounterLoop::prefix_size || stage.buffers.empty() ||
            (!overlap && !computed && stage.reads.size() != 1) || incoming[5] != "id" ||
            ((computed || overlap) && incoming[8] != "inst")) return {};
        const auto prefix = before.last(VertexCounterLoop::prefix_size);
        before = before.first(before.size()-prefix.size());
        std::bitset<256> initialized;
        bool zero_seeds = true;
        while (!before.empty() && before.back().op == VMovB32) {
            const auto& move = before.back();
            if (move.destination.reg == loop.element_base || move.destination.reg == loop.weight_base ||
                move.destination.reg == loop.bound) return {};
            const unsigned dst = move.destination.reg;
            zero_seeds &= move.wordCount == 1 && !initialized.test(dst) &&
                          move.rawWords[0] == (0x7e000280u | (dst << 17));
            initialized.set(dst);
            before = before.first(before.size()-1);
        }
        const bool xy = stage.buffers.size() == 3 && stage.buffers.back().formatted_words == 2;
        if (before.size() < (xy ? 17 : 8)) return {};
        // No earlier branch may bypass the compare or enter the middle
        // of the index calculation. Do not infer execution from layout.
        for (const auto& op : before.first(before.size()-8))
            if (op.op == SAndSaveexecB64 || op.op == SBranch ||
                (op.family == RdnaInstructionFamily::SOPP && op.op != SWaitcnt &&
                 op.op != SInstPrefetch && op.op != SSendmsg && op.op != SNop)) return {};
        const auto ops = before.last(8);
        const unsigned stride = prefix[5].source0.reg;
        unsigned packed = ops[1].destination.reg;
        const auto src = sm.value(stride);
        if (src.terms.size() != 1 || src.terms[0].op != ScalarOffset::loaded ||
            src.terms[0].value >= stage.reads.size() || !stage.reads[src.terms[0].value].prefix() ||
            (!overlap && src.terms[0].value != unsigned(computed))) return {};
        const unsigned element = loop.element_base, weight = loop.weight_base;
        const auto& input = stage.buffers.front();
        // stride > 1, packed[id], wait, count = packed & 255,
        // element = packed >> 8, weight = element + stride * count.
        if (overlap) {
            const auto pair = src.terms[0].value;
            if (!overlapping_inputs(before,stride,pair,stage,packed,xy) ||
                (xy && (src.terms[0].word || !indexed_xy(before.last(17),stride,pair,stage,sm,loop))))
                return {};
        } else if (computed) {
            if (!computed_input(before,stride,stage)) return {};
        } else if (ops[0].rawWords[0] != (0xbf088100u | stride) || ops[7].op != SCbranchScc0 ||
                   ops[1].source0.reg != 5 || input.base_offset || !sm.direct(ops[1].source1.reg,4) ||
                   input.descriptor != DescriptorRef{-1,ops[1].source1.reg-8u}) return {};
        // The same four operations follow the partial or full VM wait.
        const auto extract = (xy ? before.last(9) : ops.subspan(2)).subspan(1,4);
        if ((!overlap && (ops[1].op != BufferLoadFormatX || ops[1].rawWords[0] != 0xe0002000u ||
                          ops[2].rawWords[0] != 0xbf8c3f70u)) ||
            input.typed != TypedFormat::none || input.formatted_words != 1 ||
            input.extent != 4 || input.formatted_offset ||
            extract[0].rawWords[0] != (0x360000ffu | (loop.bound << 17) | (packed << 9)) ||
            extract[0].rawWords[1] != 255 || packed == loop.bound || packed == element ||
            extract[1].rawWords[0] != (0x2c000088u | (element << 17) | (packed << 9)) ||
            extract[2].rawWords[0] != (0xd5690000u | packed) ||
            extract[2].rawWords[1] != (stride | ((256u+loop.bound) << 9)) ||
            extract[3].rawWords[0] != (0x4a000100u | (weight << 17) | (packed << 9) | element) ||
            weight == element) return {};
        VertexCounterRequest request(pc,stage.reads,src,stage.buffers,loop);
        if (loop.separate_mac && zero_seeds && initialized.count() == loop.arithmetic.updates.size() &&
            std::ranges::all_of(loop.arithmetic.updates,[&](auto u) { return initialized.test(u.destination); }))
            request.recurrence = loop.arithmetic;
        // match() has proved the unsigned stride > 1 compare, including
        // the EXEC/zero copy used by VCCZ. Check the taken destination
        // independently of the first loop's EXECZ exit.
        if (request.recurrence && loop.join && before.back().branchTarget == loop.restore+8 &&
            loop.bound != element && loop.bound != weight) {
            auto join = *loop.join;
            join.vote = before.back().op == SCbranchVccz;
            // Keep the order of earlier XYZ issues. On a zero-trip wave
            // the pending mask still applies to these exact destinations.
            std::bitset<256> pending;
            unsigned n = 0;
            if (overlap) {
                for (const auto& i : before) {
                    if (i.op != BufferLoadFormatXyz && i.op != BufferLoadFormatXy) continue;
                    const unsigned width = i.op == BufferLoadFormatXyz ? 3 : 2;
                    if (n == join.extra.size() || n+1 >= stage.buffers.size() ||
                        stage.buffers[n+1].formatted_words != width || i.destination.reg+width > 256)
                        return request;
                    join.extra[n++] = i.destination.reg;
                    if (!xy)
                        for (unsigned j = 0; j < width; ++j) pending.set(i.destination.reg+j);
                }
                if (n+1 != stage.buffers.size()) return request;
                if (xy) join.high_word = before.last(3).front().destination.reg;
            }
            if (pending == loop.arithmetic.pending && !(pending & initialized).any())
                request.join = join;
        }
        return request;
    }

    Step step(const auto& state, unsigned id, unsigned iteration) const {
        return resolve(state,id,iteration,nullptr);
    }

    Draw validate(const auto& state) const {
        return validate_draw(state,Scope::all);
    }

    // Separate transcript for the common join. The existing first-arm
    // validate/bypass contract must never mistake this for a skipped arm.
    Draw validate_join(const auto& state) const {
        if (!join) throw ps5::gpu::Error{"unproven_counter_join",0};
        return validate_draw(state,Scope::join);
    }

    // A scalar branch selects one complete arm. Both paths seed exactly
    // the same accumulators and save EXEC in the same pair. Neither stride
    // nor a per-wave sample establishes that their CMPX masks are empty.
    unsigned bypass_join(const auto& state, const Draw* prior, const auto& guards) const {
        if (!join || guards.size() != 2 || !guards.back().local_exec ||
            guards.front().alternate_end || guards.front().target != guards.back().target+8 ||
            guards.back().restore != join->alternate.saved_exec) return 0;
        return empty_draw(state,prior) ? join->target : 0;
    }

    // Only the two adjacent joins proven by the loop and the outer
    // stride branch are eligible. Rebind before changing either snapshot.
    // Never touch the real VM queue or consume a conditional view here.
    bool bypass(const auto& state, const Draw* prior, auto& guards) const {
        if (guards.size() != 2 || !guards.back().local_exec || guards.front().alternate_end ||
            guards.front().target != guards.back().target+4) return false;
        if (join) return false;
        const auto stride = empty_draw(state,prior);
        if (!stride) return false;

        // Stride <= 1 skips even the initializer moves. Otherwise every
        // count is zero and those moves ran under the incoming EXEC.
        // Give the normal EXEC restore and scalar join the same proven
        // values, so neither join invents a conditional VGPR definition.
        if (*stride <= 1) guards.back().before = guards.front().before;
        else guards.front().before = guards.back().before;
        return true;
    }

    void recheck(const auto& state, const Step& prior) const {
        if (step(state,prior.id,prior.iteration) != prior)
            throw ps5::gpu::Error{"stale_counter_step",prior.id};
    }

    void recheck(const auto& state, const Draw& prior) const {
        (void)checked_draw(state,prior,prior.join.has_value());
    }

    // The local and joined oracles both return a delta relative to the
    // outer branch. Unwritten VGPRs retain their incoming values.
    struct Lane {
        // At the join, known also includes unchanged count and bases,
        // plus earlier XYZ/XY values (usable only when !wave.pending[r]).
        std::bitset<256> written, known;
        std::array<uint32_t,256> vgpr{};
        unsigned count{};
        void set(unsigned reg, uint32_t bits) {
            written.set(reg);
            known.set(reg);
            vgpr[reg] = bits;
        }
    };
    struct Wave {
        std::array<Lane,64> lanes{};
        uint64_t exec{};
        unsigned saved_exec{}, counter{}; // saved SGPR pair and final VCC_HI
        std::optional<uint32_t> vcc_lo; // unset means unchanged
        std::optional<bool> scc;
        std::bitset<256> pending;
    };

    // Numeric modes are arithmetic controls for anonymous fixtures only.
    // Linked nonempty evidence is consumed through VertexCounterLink.
    Wave evaluate_wave(const auto& state, const Draw& prior, unsigned first,
                       unsigned width, std::optional<unsigned> float_mode) const {
        if ((state.base || prior.allocation) && prior.iterations)
            throw ps5::gpu::Error{"missing_counter_program",first};
        return evaluate(state,prior,first,width,float_mode,false);
    }

    Wave evaluate_join(const auto& state, const Draw& prior, unsigned first,
                       unsigned width, std::optional<unsigned> float_mode) const {
        if ((state.base || prior.allocation) && prior.iterations)
            throw ps5::gpu::Error{"missing_counter_program",first};
        return evaluate(state,prior,first,width,float_mode,true);
    }

private:
    friend class VertexCounterLink;
    Wave evaluate(const auto& state, const Draw& prior, unsigned first,
                  unsigned width, std::optional<unsigned> float_mode, bool joined) const {
        const auto draw = checked_evaluation(state,prior,first,width,float_mode,joined);
        size_t start = 0;
        return run_wave(draw,first,width,start,first);
    }

    Draw checked_evaluation(const auto& state, const Draw& prior, unsigned first,
                            unsigned width, std::optional<unsigned> float_mode, bool joined) const {
        using ps5::gpu::Error;
        if (!recurrence || (!joined && prior.stride <= 1) || (width != 32 && width != 64) ||
            first % width || first >= prior.vertices)
            throw Error{"unproven_counter_wave",first};
        if (!ScalarFloatSource::supported(float_mode) || std::fegetround() != FE_TONEAREST)
            throw Error{"invalid_loop_float_mode",first};
        // Bind once and compare the entire draw before consuming the
        // immutable, lane-major transcript. Never trust caller offsets.
        return checked_draw(state,prior,joined,first);
    }

    // start points at the next unread lane. Only a random-access single
    // wave needs to skip a prefix. Sequential evaluation carries start
    // forward, even across waves with no active loop iterations.
    Wave run_wave(const Draw& draw, unsigned first, unsigned width, size_t& start, unsigned skip = 0) const {
        using ps5::gpu::Error;
        const bool narrow = draw.stride <= 1;
        const auto& loop = narrow ? join->alternate : *recurrence;
        const unsigned x_words = narrow ? 2 : 3;
        const unsigned words = x_words + 12;
        const float scale = operand(loop.scale_bits,first);
        if (!(scale > 0)) throw Error{"invalid_counter_float",first};
        Wave wave;
        wave.saved_exec = loop.saved_exec;
        wave.pending = loop.pending;
        const unsigned size = std::min(width,draw.vertices-first);
        const uint64_t saved = UINT64_MAX >> (64-size);
        unsigned prefix = 0;
        for (const auto& v : views) prefix += v.formatted_words;
        std::array<size_t,64> cursor{};
        for (unsigned i = 0; i < skip; ++i)
            start += prefix + words*(draw.selected.at(start) & 255u);
        for (unsigned n = 0; n < size; ++n) {
            const auto count = draw.selected.at(start) & 255u;
            auto& lane = wave.lanes[n];
            lane.count = count;
            if (draw.join) {
                const auto base = draw.selected[start] >> 8;
                size_t word = start+1;
                for (unsigned j = 1; j < views.size(); ++j)
                    for (unsigned k = 0; k < views[j].formatted_words; ++k)
                        lane.set(join->extra[j-1]+k,draw.selected[word++]);
                lane.set(join->bound,count);
                lane.set(join->element_base,base);
                lane.set(join->weight_base,base + draw.stride*count);
                if (draw.first_xy) lane.set(join->high_word,draw.selected[word-1] >> 16);
                lane.written.reset();
            }
            cursor[n] = start+prefix;
            for (auto u : loop.updates) lane.set(u.destination,0);
            start += prefix + words*count;
        }

        wave.exec = saved;
        for (;;) {
            for (unsigned n = 0; n < size; ++n)
                if (wave.counter >= wave.lanes[n].count) wave.exec &= ~(uint64_t{1} << n);
            if (!wave.exec) break;
            // The first executed VM(0) drains earlier work. The back
            // edge always has a drained queue, even as EXEC shrinks.
            wave.pending.reset();
            wave.vcc_lo = wave.counter * draw.stride;
            wave.scc = false; // signed increment of a byte cannot overflow
            for (auto mask = wave.exec; mask; mask &= mask-1) {
                const unsigned n = std::countr_zero(mask);
                auto& lane = wave.lanes[n];
                const auto data = std::span(draw.selected).subspan(cursor[n],words);
                cursor[n] += words;
                // Preserve the order of final writes: the factor can reuse
                // an X destination and the records can overwrite all three.
                for (unsigned j = 0; j < x_words; ++j) lane.set(loop.indices[j],data[j]);
                const float weight = rounded(double(data[1]),first+n);
                lane.set(loop.indices[1],std::bit_cast<uint32_t>(weight));
                const float factor = rounded(double(weight)*scale,first+n);
                lane.set(loop.factor,std::bit_cast<uint32_t>(factor));
                for (unsigned j = 0; j < 12; ++j)
                    lane.set(loop.indices[3+j/4]+j%4,data[x_words+j]);
                for (const auto& u : loop.updates) {
                    const float x = operand(lane.vgpr[u.source],first+n);
                    const float acc = operand(lane.vgpr[u.destination],first+n);
                    const float product = rounded(u.factor_first ? double(factor)*x : double(x)*factor,first+n);
                    lane.set(u.destination,std::bit_cast<uint32_t>(rounded(double(product)+acc,first+n)));
                }
            }
            ++wave.counter;
        }
        wave.exec = saved;
        return wave;
    }

    // Restrict the oracle to mode-independent finite normals and zeros.
    // Check the bits before the host can flush a denormal input.
    static float operand(uint32_t bits, unsigned id) {
        const auto mag = bits & 0x7fffffffu;
        if (mag >= 0x7f800000u || (mag && mag < 0x00800000u))
            throw ps5::gpu::Error{"invalid_counter_float",id};
        return std::bit_cast<float>(bits);
    }

    static float rounded(double value, unsigned id) {
        static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::digits == 24 &&
                      std::numeric_limits<double>::digits >= 53);
        // Binary64 holds every u32 and exact binary32 product. Force a
        // distinct binary32 rounding boundary before any subsequent add.
        if (value > std::numeric_limits<float>::max() || value < -std::numeric_limits<float>::max())
            throw ps5::gpu::Error{"invalid_counter_float",id};
        volatile float result = static_cast<float>(value);
        const float f = result;
        if (value != 0 && f == 0) throw ps5::gpu::Error{"invalid_counter_float",id};
        return operand(std::bit_cast<uint32_t>(f),id);
    }

    enum class Scope { all, join, prove_empty, recheck_empty };
    std::optional<uint32_t> empty_draw(const auto& state, const Draw* prior) const {
        if (prior && prior->join != join) throw ps5::gpu::Error{"stale_counter_draw",0};
        if (prior && (prior->active_vertices || prior->iterations)) return {};
        // Replay passes an exact program base and invocation range on each
        // translation. Verify that snapshot here, without requiring a cached
        // Draw or binding the loop views when a nonempty lane is encountered.
        if (!prior && (!state.base || !state.vertex_count || state.memory.empty() || !state.fixture.empty()))
            return {};
        const auto current = validate_draw(state,prior ? Scope::recheck_empty : Scope::prove_empty);
        if (prior && current != *prior)
            throw ps5::gpu::Error{"stale_counter_draw",0};

        return current.stride;
    }

    Draw checked_draw(const auto& state, const Draw& prior, bool joined, unsigned first = 0) const {
        if (joined != prior.join.has_value() || (joined && !join))
            throw ps5::gpu::Error{"stale_counter_draw",first};
        // A late active lane invalidates an empty join before either
        // conditional descriptor is even looked up.
        const auto scope = joined ? (prior.iterations ? Scope::join : Scope::recheck_empty) : Scope::all;
        auto draw = validate_draw(state,scope);
        if (draw != prior) throw ps5::gpu::Error{"stale_counter_draw",first};
        return draw;
    }

    Draw validate_draw(const auto& state, Scope scope) const {
        Draw draw{};
        draw.recurrence = recurrence;
        if (scope != Scope::all) draw.join = join;
        static_cast<Inputs&>(draw) = resolve(state,0,0,&draw,scope);
        return draw;
    }

    // Borrowed views and scratch values never survive a validation attempt.
    // A failed rebind cannot publish partial evidence or reuse an old view.
    Step resolve(const auto& state, unsigned id, unsigned iteration, Draw* draw, Scope scope = Scope::all) const {
        using namespace ps5::gpu;
        if (!state.fixture.empty() || id >= state.vertex_count || state.memory.empty())
            throw Error{"invalid_counter_draw",id};
        Step out{{state.vertex_count,state.base},id,iteration};
        const auto& packed = views.front();
        const auto& scalar = reads[multiplier.terms.front().value];
        out.inputs = {scalar.sgpr,scalar.offset,scalar.bytes,multiplier.terms.front().word,
                      packed.descriptor.word,indices.descriptor.word,records.descriptor.word};
        const auto bound = archive_graphics::bind(reads,state.users,state.memory);
        out.stride = resolve_word(multiplier,reads,bound,state.users);
        out.descriptors[0] = descriptor<4>({-1,scalar.sgpr},reads,bound,state.users);
        // Track the whole borrowed ranges, including any prefix before
        // the packed view's offset. Separate requests cannot alias here.
        std::vector<std::pair<Address,size_t>> ranges;
        auto claim = [&](Address address, size_t size) {
            for (auto [start,length] : ranges)
                if (address < start+length && start < address+size) throw Error{"counter_view_alias",id};
            ranges.emplace_back(address,size);
        };
        auto address = [](const Words& d) {
            return d[0] | (Address(d[1]&65535) << 32);
        };
        // Reused prefix slots have a single borrowed range. Preserve
        // the actual requested words, not unused bytes in the prefix.
        std::bitset<32> claimed;
        auto pointer = [&](const Read& r) {
            return state.users[r.sgpr] | (Address(state.users[r.sgpr+1]) << 32);
        };
        for (const auto& r : reads) {
            if (r.raw) {
                if (!r.soffset) claim(pointer(r)+r.offset,r.bytes);
                continue;
            }
            const auto desc = descriptor<4>({-1,r.sgpr},reads,bound,state.users);
            const auto b = std::ranges::find(bound,r.slot,&Bound::slot);
            if (b == bound.end() || size_t(r.offset)+r.bytes > b->data.size())
                throw Error{"invalid_scalar_offset_source",r.slot};
            if (!claimed.test(r.slot)) claim(address(desc),b->data.size());
            claimed.set(r.slot);
            out.prefix_descriptors.push_back(desc);
            const auto start = out.prefix_words.size();
            out.prefix_words.resize(start+r.bytes/4);
            std::memcpy(out.prefix_words.data()+start,b->data.data()+r.offset,r.bytes);
        }
        if (reads.size() > 1) {
            const unsigned selectors = views.back().formatted_words == 2 ? 2 : views.size();
            for (unsigned t = reads.size()-selectors; t < reads.size(); ++t) {
                const auto& table = reads[t];
                const auto source = table.soffset.terms.front();
                const auto& key = reads[source.value];
                const auto value = resolve_word({{source}},reads,bound,state.users);
                const auto displacement = resolve_word(table.soffset,reads,bound,state.users);
                const auto offset = unsigned(int64_t(displacement)+int32_t(table.offset));
                claim(pointer(table)+offset,table.bytes);
                Selection selected{key.sgpr,table.sgpr,key.offset+4*source.word,offset,
                    pointer(key),pointer(table),value,descriptor<4>({int(t),0},reads,bound,state.users)};
                if (!out.selection) out.selection = selected;
                else out.later.push_back(selected);
                if (value & (1u << 26)) throw Error{"unproven_counter_instance",id};
            }
        }
        auto view = [&](Words& words, const IndexedBuffer& request) {
            words = descriptor<4>(request.descriptor,reads,bound,state.users);
            const auto v = indexed_view(request,words,state.memory,reads,bound,state.users,state.vertex_count);
            claim(address(words),size_t(v.records)*v.stride);
            return v;
        };
        auto fetch = [&](const BufferView& v, uint64_t index, unsigned words, uint32_t* data) {
            if (index >= v.records) throw Error{"counter_index_bounds",id};
            std::memcpy(data,v.bytes.data()+index*v.stride,4*words);
        };
        const auto input = view(out.descriptors[1],packed);
        if (state.vertex_count > input.records) throw Error{"counter_index_bounds",id};
        // overlapping_inputs admits at most two additional pre-branch views.
        std::array<BufferView,2> pending{};
        uint32_t origin = 0, bias = 0;
        out.pending_data.resize(views.size()-1);
        unsigned lane_words = 1;
        for (unsigned n = 1; n < views.size(); ++n) {
            pending[n-1] = view(out.pending_descriptors.emplace_back(),views[n]);
            lane_words += views[n].formatted_words;
            if (views[n].formatted_words == 2) {
                const unsigned pair = multiplier.terms.front().value;
                origin = resolve_word({{{ScalarOffset::loaded,pair,1}}},reads,bound,state.users);
                bias = resolve_word({{{ScalarOffset::loaded,pair+1,0}}},reads,bound,state.users);
                out.xy = XY{views[n].descriptor.word,reads[pair+1].offset,0};
            } else if (state.vertex_count > pending[n-1].records) throw Error{"counter_index_bounds",id};
        }
        // Empty-only scopes also carry the join. Stride zero or one
        // skips only the first arm, so still inspect every packed count.
        const bool narrow = draw && draw->join && out.stride <= 1;
        auto trips = [&] { return (narrow || out.stride > 1) ? out.packed & 255u : 0u; };
        if (draw) {
            // Limit owned evidence to 16 MiB before allocating. Each trip
            // selects two or three X words and three XYZW records. Count from the
            // already bound packed view, never from an unchecked draw size.
            constexpr uint64_t max_words = 1u << 22;
            uint64_t words = uint64_t(state.vertex_count)*lane_words;
            if (words > max_words) throw Error{"counter_evidence_limit",0};
            for (id = 0; id < state.vertex_count; ++id) {
                fetch(input,id,1,&out.packed);
                if (trips() && scope != Scope::all && scope != Scope::join) {
                    if (scope == Scope::prove_empty) throw *this;
                    throw Error{"stale_counter_draw",id};
                }
                words += (trip_words-unsigned(narrow))*trips();
                if (words > max_words) throw Error{"counter_evidence_limit",id};
            }
            draw->selected.resize(words);
            id = 0;
        }
        size_t cursor = 0;
        auto capture = [&](const BufferView& v, uint64_t index, unsigned width, uint32_t* dst) {
            fetch(v,index,width,dst);
            if (draw) {
                if (cursor+width > draw->selected.size()) throw Error{"stale_counter_draw",id};
                std::memcpy(draw->selected.data()+cursor,dst,4*width);
                cursor += width;
            }
        };
        std::optional<BufferView> x, xyzw;
        auto visit = [&](unsigned k, unsigned count) {
            // Lazily bind conditional views once, only on an active lane.
            if (!x) x = view(out.descriptors[2],indices);
            // Keep products, shifts and sums wide through the record checks.
            const uint64_t base = out.packed >> 8;
            const uint64_t element = base + uint64_t(out.stride)*k;
            auto read = [&](unsigned n, uint64_t index, const BufferView& v, unsigned width) {
                capture(v,index,width,out.data[n].data());
                out.indices[n] = unsigned(index);
            };
            read(0,element,*x,1);
            read(1,base + uint64_t(out.stride)*count + k,*x,1);
            uint64_t record = out.data[0][0];
            if (!narrow) {
                read(2,element+1,*x,1);
                record |= uint64_t(out.data[2][0]) << 8;
            }
            const uint64_t first = 3*record;
            if (!xyzw) xyzw = view(out.descriptors[3],records);
            for (unsigned j = 0; j < 3; ++j) read(j+3,first+j,*xyzw,4);
            out.active = true;
        };
        const unsigned end = draw ? state.vertex_count : id+1;
        for (; id < end; ++id) {
            // Earlier reads are required even when the guard skips the loop.
            capture(input,id,1,&out.packed);
            for (unsigned n = 1; n < views.size(); ++n) {
                uint64_t index = id;
                if (views[n].formatted_words == 2) {
                    const uint64_t sum = uint64_t(id)+bias;
                    if (origin == 0x80000000u || sum > UINT32_MAX || sum < origin ||
                        sum-origin > (UINT32_MAX >> 2)) throw Error{"counter_index_bounds",id};
                    index = 4*(sum-origin)+3;
                    out.xy->index = unsigned(index);
                    if (draw && !id) draw->first_xy = out.xy;
                }
                capture(pending[n-1],index,views[n].formatted_words,out.pending_data[n-1].data());
            }
            const unsigned count = trips();
            if (!draw) {
                if (iteration < count) visit(iteration,count);
                return out;
            }
            if (count) ++draw->active_vertices;
            draw->iterations += count;
            for (unsigned k = 0; k < count; ++k) visit(k,count);
        }
        if (draw && cursor != draw->selected.size()) throw Error{"stale_counter_draw",id};
        return out;
    }

    std::optional<VertexCounterLoop::Recurrence> recurrence;
    std::optional<VertexCounterLoop::Join> join;
    std::vector<Read> reads;
    ScalarOffset multiplier;
    std::vector<IndexedBuffer> views;
    IndexedBuffer indices, records;
    VertexCounterRequest(unsigned pc, std::vector<Read> source, ScalarOffset factor, std::vector<IndexedBuffer> input,
                         const VertexCounterLoop& loop)
        : std::runtime_error((input.size() > 1 ? "overlapping counter request requires linked draw at byte " :
                              source.size() == 3 ? "computed counter request requires linked draw at byte " :
                             "guarded counter loop requires conditional buffer binding at byte ") +
                             std::to_string(pc)), reads(std::move(source)), multiplier(factor), views(std::move(input)),
          indices{{-1,loop.descriptors[0]-8},4,1}, records{{-1,loop.descriptors[1]-8},16,4} {}
};
}
