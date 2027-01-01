#pragma once
#include "archive_vertex_counter.hpp"

namespace archive_graphics {
// Catch this translation stop to resolve one lane and one iteration
// against the linked draw. It owns no guest spans and authorizes no
// dispatch. A step says nothing about other lanes in the same wave.
struct VertexCounterRequest final : std::runtime_error {
    using Words = std::array<uint32_t,4>;
    struct Step {
        unsigned vertices, id, iteration;
        uint64_t allocation;
        std::array<unsigned,7> inputs{}; // SGPR roots and exact scalar word
        uint32_t packed{}, stride{};
        std::array<Words,4> descriptors{}; // scalar, packed, indices, records
        std::array<unsigned,6> indices{};
        std::array<Words,6> data{};
        bool active{};
        bool operator==(const Step&) const = default;
    };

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
        if (before.size() < VertexCounterLoop::prefix_size || stage.reads.size() != 1 ||
            !stage.reads.front().prefix() || stage.buffers.size() != 1 || incoming[5] != "id") return {};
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
        if (ops[0].rawWords[0] != (0xbf088100u | stride) ||
            ops[1].op != BufferLoadFormatX || ops[1].rawWords[0] != 0xe0002000u ||
            ops[1].source0.reg != 5 || input.base_offset || input.typed != TypedFormat::none ||
            input.formatted_words != 1 || input.extent != 4 || input.formatted_offset ||
            !sm.direct(ops[1].source1.reg,4) ||
            input.descriptor != DescriptorRef{-1,ops[1].source1.reg-8u} ||
            ops[2].rawWords[0] != 0xbf8c3f70u ||
            ops[3].rawWords[0] != (0x360000ffu | (loop.bound << 17) | (packed << 9)) ||
            ops[3].rawWords[1] != 255 || packed == loop.bound || packed == element ||
            ops[4].rawWords[0] != (0x2c000088u | (element << 17) | (packed << 9)) ||
            ops[5].rawWords[0] != (0xd5690000u | packed) ||
            ops[5].rawWords[1] != (stride | ((256u+loop.bound) << 9)) ||
            ops[6].rawWords[0] != (0x4a000100u | (weight << 17) | (packed << 9) | element) ||
            weight == element || ops[7].op != SCbranchScc0) return {};
        const auto src = sm.value(stride);
        if (src.terms.size() != 1 || src.terms[0].op != ScalarOffset::loaded) return {};
        return VertexCounterRequest(pc,stage.reads.front(),src,input,loop);
    }

    Step step(const auto& state, unsigned id, unsigned iteration) const {
        using namespace ps5::gpu;
        if (!state.fixture.empty() || id >= state.vertex_count || state.memory.empty())
            throw Error{"invalid_counter_draw",id};
        Step out{state.vertex_count,id,iteration,state.base};
        out.inputs = {scalar.sgpr,scalar.offset,scalar.bytes,multiplier.terms.front().word,
                      packed.descriptor.word,indices.descriptor.word,records.descriptor.word};
        const std::span<const Read> reads{&scalar,1};
        const auto bound = archive_graphics::bind(reads,state.users,state.memory);
        out.stride = resolve_word(multiplier,reads,bound,state.users);
        out.descriptors[0] = descriptor<4>({-1,scalar.sgpr},reads,bound,state.users);
        std::array<BufferView,4> views{};
        auto view = [&](unsigned slot, const IndexedBuffer& request) {
            auto& words = out.descriptors[slot];
            words = descriptor<4>(request.descriptor,reads,bound,state.users);
            const auto v = indexed_view(request,words,state.memory,reads,bound,state.users,state.vertex_count);
            for (unsigned i = 0; i < slot; ++i)
                if (v.address < views[i].address+views[i].bytes.size() &&
                    views[i].address < v.address+v.bytes.size()) throw Error{"counter_view_alias",slot};
            return views[slot] = v;
        };
        auto fetch = [&](const BufferView& v, uint64_t index, unsigned words, uint32_t* data) {
            if (index >= v.records) throw Error{"counter_index_bounds",id};
            std::memcpy(data,v.bytes.data()+index*v.stride,4*words);
        };
        views[0] = {out.descriptors[0][0] | (Address(out.descriptors[0][1]&65535) << 32),
                    0,0,bound.front().data};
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
    Read scalar;
    ScalarOffset multiplier;
    IndexedBuffer packed, indices, records;
    VertexCounterRequest(unsigned pc, Read source, ScalarOffset factor, IndexedBuffer input,
                         const VertexCounterLoop& loop)
        : std::runtime_error("guarded counter loop requires conditional buffer binding at byte " +
                             std::to_string(pc)), scalar(source), multiplier(factor), packed(input),
          indices{{-1,loop.descriptors[0]-8},4,1}, records{{-1,loop.descriptors[1]-8},16,4} {}
};
}
