#pragma once
#include "archive_vertex_counter.hpp"

namespace archive_graphics {
// Catch this translation stop to resolve one lane and one iteration
// against the linked draw. It owns no guest spans and authorizes no
// dispatch. A step says nothing about other lanes in the same wave.
struct VertexCounterRequest final : std::runtime_error {
    using Words = std::array<uint32_t,4>;
    struct Selection {
        unsigned key_root, table_root, key_offset, table_offset;
        uint64_t key_pointer, table_pointer;
        uint32_t key;
        Words raw_descriptor;
        bool operator==(const Selection&) const = default;
    };
    struct Step {
        unsigned vertices, id, iteration;
        uint64_t allocation;
        std::array<unsigned,7> inputs{}; // SGPR roots and exact scalar word
        std::optional<Selection> selection;
        uint32_t packed{}, stride{};
        std::array<Words,4> descriptors{}; // scalar, packed, indices, records
        std::array<unsigned,6> indices{};
        std::array<Words,6> data{};
        bool active{};
        bool operator==(const Step&) const = default;
    };

    // Follow an EXEC/zero select through CNDMASK before the descriptor
    // load reuses the saved predicate pair. The metadata DWORD drives
    // both the index choice and two independently checked displacements.
    static bool computed_input(std::span<const ShaderRecompiler::RdnaInstruction> before,
                               unsigned stride, const MetalStage& stage) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using E = ScalarOffset;
        const auto& meta = stage.reads[0];
        const auto& table = stage.reads[2];
        const auto& input = stage.buffers.front();
        const auto raw = [](const Read& r, unsigned bytes) {
            return r.raw && r.parent == -1 && !r.program && r.bytes == bytes;
        };
        if (!raw(meta,4) || meta.soffset || !raw(table,16) ||
            input.descriptor.computed.size() != 4) return false;
        const auto& words = input.descriptor.computed;
        for (unsigned j = 0; j < 3; ++j)
            if (words[j] != E{{{E::loaded,2,j}}}) return false;
        const E key{{{E::loaded,0}}};
        const auto literal = [](unsigned n) { return E{{{E::literal,n}}}; };
        const auto offset = E::combine(E::shr,key,literal(14));
        const auto index = E::combine(E::bit_and,key,literal(31));
        if (input.base_offset != E::combine(E::bit_and,offset,literal(4095)) ||
            table.soffset != E::combine(E::shl,index,literal(4))) return false;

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
        const bool computed = stage.reads.size() == 3;
        if (before.size() < VertexCounterLoop::prefix_size || (!computed && stage.reads.size() != 1) ||
            !stage.reads[computed].prefix() || stage.buffers.size() != 1 || incoming[5] != "id" ||
            (computed && incoming[8] != "inst")) return {};
        const auto prefix = before.last(VertexCounterLoop::prefix_size);
        before = before.first(before.size()-prefix.size());
        while (!before.empty() && before.back().op == VMovB32) {
            const auto& move = before.back();
            if (move.destination.reg == loop.element_base || move.destination.reg == loop.weight_base ||
                move.destination.reg == loop.bound) return {};
            before = before.first(before.size()-1);
        }
        if (before.size() < 8) return {};
        // No earlier branch may bypass the compare or enter the middle
        // of the index calculation. Do not infer execution from layout.
        for (const auto& op : before.first(before.size()-8))
            if (op.op == SAndSaveexecB64 || op.op == SBranch ||
                (op.family == RdnaInstructionFamily::SOPP && op.op != SWaitcnt &&
                 op.op != SInstPrefetch && op.op != SSendmsg && op.op != SNop)) return {};
        const auto ops = before.last(8);
        const unsigned stride = prefix[5].source0.reg, packed = ops[1].destination.reg;
        const unsigned element = loop.element_base, weight = loop.weight_base;
        const auto& input = stage.buffers.front();
        // stride > 1, packed[id], wait, count = packed & 255,
        // element = packed >> 8, weight = element + stride * count.
        if (computed) {
            if (!computed_input(before,stride,stage)) return {};
        } else if (ops[0].rawWords[0] != (0xbf088100u | stride) || ops[7].op != SCbranchScc0 ||
                   ops[1].source0.reg != 5 || input.base_offset || !sm.direct(ops[1].source1.reg,4) ||
                   input.descriptor != DescriptorRef{-1,ops[1].source1.reg-8u}) return {};
        if (ops[1].op != BufferLoadFormatX || ops[1].rawWords[0] != 0xe0002000u ||
            input.typed != TypedFormat::none || input.formatted_words != 1 ||
            input.extent != 4 || input.formatted_offset ||
            ops[2].rawWords[0] != 0xbf8c3f70u ||
            ops[3].rawWords[0] != (0x360000ffu | (loop.bound << 17) | (packed << 9)) ||
            ops[3].rawWords[1] != 255 || packed == loop.bound || packed == element ||
            ops[4].rawWords[0] != (0x2c000088u | (element << 17) | (packed << 9)) ||
            ops[5].rawWords[0] != (0xd5690000u | packed) ||
            ops[5].rawWords[1] != (stride | ((256u+loop.bound) << 9)) ||
            ops[6].rawWords[0] != (0x4a000100u | (weight << 17) | (packed << 9) | element) ||
            weight == element) return {};
        const auto src = sm.value(stride);
        if (src.terms.size() != 1 || src.terms[0].op != ScalarOffset::loaded ||
            src.terms[0].value != unsigned(computed)) return {};
        return VertexCounterRequest(pc,stage.reads,src,input,loop);
    }

    Step step(const auto& state, unsigned id, unsigned iteration) const {
        using namespace ps5::gpu;
        if (!state.fixture.empty() || id >= state.vertex_count || state.memory.empty())
            throw Error{"invalid_counter_draw",id};
        Step out{state.vertex_count,id,iteration,state.base};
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
        claim(address(out.descriptors[0]),size_t(scalar.offset)+scalar.bytes);
        if (reads.size() == 3) {
            auto pointer = [&](const Read& r) {
                return state.users[r.sgpr] | (Address(state.users[r.sgpr+1]) << 32);
            };
            const auto& key = reads[0];
            const auto& table = reads[2];
            const auto value = resolve_word({{{ScalarOffset::loaded,0}}},reads,bound,state.users);
            const auto displacement = resolve_word(table.soffset,reads,bound,state.users);
            // bind already checked the signed immediate plus register offset.
            const auto offset = unsigned(int64_t(displacement)+int32_t(table.offset));
            claim(pointer(key)+key.offset,key.bytes);
            claim(pointer(table)+offset,table.bytes);
            out.selection = Selection{key.sgpr,table.sgpr,key.offset,offset,
                pointer(key),pointer(table),value,descriptor<4>({2,0},reads,bound,state.users)};
            // V_CNDMASK chooses v5 only for bit 26 clear. This draw
            // contract supplies no independently validated instance ID.
            if (value & (1u << 26)) throw Error{"unproven_counter_instance",id};
        }
        auto view = [&](unsigned slot, const IndexedBuffer& request) {
            auto& words = out.descriptors[slot];
            words = descriptor<4>(request.descriptor,reads,bound,state.users);
            const auto v = indexed_view(request,words,state.memory,reads,bound,state.users,state.vertex_count);
            claim(address(words),size_t(v.records)*v.stride);
            return v;
        };
        auto fetch = [&](const BufferView& v, uint64_t index, unsigned words, uint32_t* data) {
            if (index >= v.records) throw Error{"counter_index_bounds",id};
            std::memcpy(data,v.bytes.data()+index*v.stride,4*words);
        };
        const auto input = view(1,packed);
        if (state.vertex_count > input.records) throw Error{"counter_index_bounds",id};
        fetch(input,id,1,&out.packed);
        const unsigned count = out.packed & 255;
        if (out.stride <= 1 || iteration >= count) return out;
        // Keep the widened address calculations through the record checks.
        // A wrapped product or shift must never select a smaller valid index.
        const auto x = view(2,indices);
        const uint64_t base = out.packed >> 8;
        const uint64_t element = base + uint64_t(out.stride)*iteration;
        auto read = [&](unsigned n, uint64_t index, const BufferView& v, unsigned width) {
            fetch(v,index,width,out.data[n].data());
            out.indices[n] = unsigned(index);
        };
        read(0,element,x,1);
        read(1,base + uint64_t(out.stride)*count + iteration,x,1);
        read(2,element+1,x,1);
        const uint64_t first = 3ull * ((uint64_t(out.data[2][0]) << 8) | out.data[0][0]);
        const auto xyzw = view(3,records);
        for (unsigned j = 0; j < 3; ++j) read(j+3,first+j,xyzw,4);
        out.active = true;
        return out;
    }

    void recheck(const auto& state, const Step& prior) const {
        if (step(state,prior.id,prior.iteration) != prior)
            throw ps5::gpu::Error{"stale_counter_step",prior.id};
    }

private:
    std::vector<Read> reads;
    ScalarOffset multiplier;
    IndexedBuffer packed, indices, records;
    VertexCounterRequest(unsigned pc, std::vector<Read> source, ScalarOffset factor, IndexedBuffer input,
                         const VertexCounterLoop& loop)
        : std::runtime_error((source.size() == 3 ? "computed counter request requires linked draw at byte " :
                             "guarded counter loop requires conditional buffer binding at byte ") +
                             std::to_string(pc)), reads(std::move(source)), multiplier(factor), packed(input),
          indices{{-1,loop.descriptors[0]-8},4,1}, records{{-1,loop.descriptors[1]-8},16,4} {}
};
}
