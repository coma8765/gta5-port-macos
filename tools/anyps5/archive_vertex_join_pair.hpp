#pragma once
#include "archive_vertex_join_descriptor.hpp"

namespace archive_graphics {
// One direct prefix for the same pair in either VCC alternative. Collect
// only an offset during lowering. The draw must prove the actual slot
// after the mandatory descriptor has issued and retired at reconvergence.
struct VertexJoinPair {
    std::optional<unsigned> offset;

    void issue(const ShaderRecompiler::RdnaInstruction& i, VertexVccReload& reload,
               const auto& guards, const VertexJoinDescriptor& table, auto check) {
        using K = ShaderRecompiler::RdnaOperandKind;
        check(guards.size() == 2 && reload.linked_scope(guards) &&
              guards.front().paired->join == table.join && !table.read &&
              !reload.waiting && !reload.payload && i.programCounter == reload.pair_pc &&
              i.wordCount == 2 && i.dataDwordCount == 2 && i.destination.kind == K::VccLo &&
              i.source0.kind == K::ScalarRegister && i.source0.reg == reload.dst &&
              i.rawWords[0] == (0xf4241a80u | (reload.dst >> 1)) &&
              (i.rawWords[1] & 0xfff00003u) == 0xfa000000u &&
              (!offset || *offset == i.memoryOffset));
        offset = i.memoryOffset;
        reload.payload = VertexJoinDescriptor::deferred;
        reload.payload_word = *offset/4;
        reload.waiting = true;
    }

    std::string buffer(const VertexVccReload& reload, std::span<const Read> reads, auto check) const {
        if (reload.payload != VertexJoinDescriptor::deferred)
            return VertexJoinDescriptor::buffer(reload,reads,check);
        check(reload.descriptor == VertexJoinDescriptor::deferred && offset &&
              reload.payload_word == *offset/4);
        return "joined_pair";
    }

    void resolve(const auto& state, const VertexJoinDescriptor& table, std::span<const Read> reads,
                 std::span<const unsigned> mandatory, std::string& msl, auto check) const {
        if (!offset) return;
        check(state.linked_pairs() && table.retired && table.read && *table.read < reads.size());
        state.check_pair_program();
        // Preserve original read indices. An indirect subspan cannot back
        // the zero-based indexing emitted at the private LGKM waits.
        std::vector<unsigned> direct;
        for (unsigned n : mandatory) {
            check(n < reads.size());
            if (n == *table.read || reads[n].prefix()) direct.push_back(n);
        }
        const auto pair = bind_guarded_pair(state,reads,direct,*table.read,*offset);
        check(pair.word == *offset/4 && reads[pair.read].prefix());
        msl.insert(0,"    const device uint* joined_pair = b" + std::to_string(pair.slot) + ";\n");
    }
};
}
