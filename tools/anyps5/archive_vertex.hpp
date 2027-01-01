#pragma once
#include "archive_vector_memory.hpp"
#include "archive_sdwa.hpp"
#include "archive_exec_compare.hpp"
#include "archive_exec_suffix.hpp"
#include "archive_vertex_exec_wide.hpp"
#include "archive_vertex_scc_wide.hpp"
#include "archive_vertex_scc_direct_quad.hpp"
#include "archive_vertex_count_arm.hpp"
#include "archive_vertex_count_xy.hpp"
#include "archive_vertex_exec.hpp"
#include "archive_vertex_exec_literal_pair.hpp"
#include "archive_vertex_scc_pair.hpp"
#include "archive_vertex_scc_word.hpp"
#include "archive_vertex_scc_word_shape.hpp"
#include "archive_vertex_exponent.hpp"
#include "archive_vertex_vcc_exponent.hpp"
#include "archive_vertex_vcc_indirect.hpp"
#include "archive_vertex_vcc_arms.hpp"
#include "archive_vertex_join_descriptor.hpp"
#include "archive_vertex_join_pair.hpp"
#include "archive_vertex_entry_vote_pair.hpp"
#include "archive_vertex_vcc_fields.hpp"
#include "archive_vertex_counter_request.hpp"
#include "archive_alu.hpp"
#include "archive_vertex_xy_select.hpp"
#include "archive_vertex_scaled_mac.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include "archive_relative.hpp"
#include "archive_program.hpp"
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include "RdnaDecoder/RdnaProgram.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "gpu/submission.hpp"

namespace archive_graphics {
struct VertexState;
inline MetalStage vertex_msl(const ShaderRecompiler::RdnaProgram&, VertexState);

// Optional per-allocation evidence. Values are specialized into the source
// and must not be reused across relocations or user data changes.
struct VertexState {
    uint64_t base = 0;
    std::span<const uint32_t> users{};
    // Only a draw can authorize specialization. Rebind its reads on every use.
    std::span<const ps5::gpu::Snapshot> memory{};
    std::span<const ps5::gpu::Snapshot> fixture{}; // arithmetic-only --vertex-inspect
    // Opt in only for a linked, zero-based contiguous draw. Retranslate
    // whenever its invocation bounds, user bank or immutable bytes change.
    unsigned vertex_count{};
    // Optional prior whole-draw evidence. Rechecked against this invocation.
    const VertexCounterRequest::Draw* counter_draw{};

    // Ordinary vertex_msl returns a reusable stage with no rebind hook.
    // Only a synchronous consumer may opt into draw-dependent pair slots.
    class PairAccess {
        friend struct VertexState;
        const ps5::gpu::WordBuffer* allocation{};
    } pairs{};
    bool linked_pairs() const { return pairs.allocation != nullptr; }

    // Only the fallback needs a linked allocation. PS5S stores the
    // entry-checked program separately from its disjoint resources.
    // Never add its bytes to the memory visible to scalar requests.
    void check_pair_program() const {
        using namespace ps5::gpu;
        const auto* vertex = pairs.allocation;
        if (!vertex || !base || (base & 255) || vertex->address != base ||
            !vertex_count || !fixture.empty() || memory.empty())
            throw Error{"invalid_pair_draw",0};
        const auto size = std::span(vertex->words).size_bytes();
        check_resource_range(base,size);
        for (const auto& [address,data] : memory) {
            if (!data.empty() && (address <= base ? base-address < data.size() : address-base < size))
                throw Error{"ambiguous_pair_program",0};
        }
    }

    // The draw owns the immutable allocation, users and snapshots through
    // consumption. Never publish or cache a specialized stage for reuse.
    void with_linked_pairs(const ps5::gpu::WordBuffer& vertex, auto consume) const {
        auto linked = *this;
        linked.pairs.allocation = &vertex;
        const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(vertex.words);
        const auto stage = vertex_msl(program,linked);
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        consume(stage,std::span<const Bound>(bound));
    }
};

// Match a single straight-line producer and consumer. Normal lowering
// still checks readiness, operand modifiers and every relative target.
inline std::optional<uint32_t> formatted_lane_index(
        std::span<const ShaderRecompiler::RdnaInstruction> ops, VertexState state,
        ScalarMemory& sm, const MetalStage& stage, const ScalarOffset& selects_id) {
    using namespace ShaderRecompiler;
    using enum RdnaOpcode;
    using K = RdnaOperandKind;
    if (ops.size() < 6 || !state.vertex_count || state.memory.empty() || !state.fixture.empty())
        return {};
    const auto& load = ops[0];
    const auto& shift = ops[2];
    const auto& lane = ops[3];
    const bool loop = ops[4].op == VCmpxEqU32;
    if (loop && (ops.size() < 12 || ops[4].wordCount != 1 ||
                 ops[4].family != RdnaInstructionFamily::VOPC ||
                 ops[4].source0.kind != K::ScalarRegister || ops[4].source0.reg != lane.destination.reg ||
                 ops[4].source1.kind != K::VectorRegister || ops[4].source1.reg != lane.source0.reg))
        return {};
    const auto& move = ops[loop ? 5 : 4];
    const unsigned base = load.source1.reg;
    const unsigned scalar = load.rawWords[1] >> 24;
    if (load.op != BufferLoadFormatX || load.dataDwordCount != 1 ||
        (load.rawWords[0] & 0xfffff003u) != 0xe0002000u ||
        ops[1].op != SWaitcnt ||
        shift.op != VLshlrevB32 || shift.family != RdnaInstructionFamily::VOP2 ||
        shift.wordCount != 1 || shift.source0.kind != K::IntegerInlineConstant ||
        shift.source0.value >= 32 || shift.source1.kind != K::VectorRegister ||
        shift.source1.reg != load.destination.reg || shift.destination.reg == load.source0.reg ||
        shift.destination.reg == load.destination.reg ||
        lane.op != VReadfirstlaneB32 || lane.source0.reg != shift.destination.reg ||
        move.op != SMovB32 || move.destination.kind != K::M0 ||
        move.source0.kind != K::ScalarRegister || move.source0.reg != lane.destination.reg ||
        ops[loop ? 6 : 5].op != VMovrelsB32) return {};

    // Keep the original direct-ID form separate. Only the checked
    // selected-ID loop needs an in-place load and a reused descriptor.
    if (selects_id) {
        if (!loop || load.source2.kind != K::ScalarRegister) return {};
    } else if (scalar != 128 || !sm.direct(base,4) || load.destination.reg == load.source0.reg ||
               (lane.destination.reg >= base && lane.destination.reg < base+4)) return {};

    const unsigned offset = load.memoryOffset;
    // Match the emitted binding at issue, before the lane read can
    // overwrite a descriptor word. The view already includes SOFFSET.
    const auto source = sm.composed(base);
    const auto bias = scalar == 128 ? ScalarOffset{} : sm.defined_value(scalar);
    const auto request = std::ranges::find_if(stage.buffers,[&](const IndexedBuffer& b) {
        return b.descriptor == source && b.base_offset == bias && b.typed == TypedFormat::none;
    });
    if (request == stage.buffers.end()) return {};
    const auto bound = archive_graphics::bind(stage.reads,state.users,state.memory);
    if (selects_id && !resolve_word(selects_id,stage.reads,bound,state.users)) return {};
    const auto words = descriptor<4>(request->descriptor,stage.reads,bound,state.users);
    const auto view = indexed_view(*request,words,state.memory,stage.reads,bound,state.users);
    if (state.vertex_count > view.records) return {};
    // Equality is required after unsigned DWORD truncation. No particular
    // invocation is guaranteed to be the first active lane.
    std::optional<uint32_t> common;
    for (unsigned id = 0; id < state.vertex_count; ++id) {
        uint32_t bits;
        std::memcpy(&bits,view.bytes.data()+size_t(id)*view.stride+offset,sizeof(bits));
        const uint32_t index = bits << shift.source0.value;
        if (common && *common != index) return {};
        common = index;
    }
    return common;
}

// Preserve a scalar equality through independent lane restores up to the
// descriptor select. The first restored word feeds a vector multiply. Neither
// the restores nor the explicit predicate may replace that word, the compared
// input or any descriptor component. Normal lowering still validates each op.
inline unsigned spill_descriptor_select(std::span<const ShaderRecompiler::RdnaInstruction> ops) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using F = RdnaInstructionFamily;
    using enum RdnaOpcode;
    if (ops.size() < 9) return 0;
    const auto& eq = ops[0];
    const auto& cmp = ops[3];
    const auto& move = ops[5];
    const auto& mul = ops[6];
    const auto& pick = ops[7];
    const auto& load = ops[8];
    if (eq.op != SCmpEqU32 || eq.source0.kind != K::ScalarRegister ||
        eq.source1.kind != K::IntegerInlineConstant || eq.source1.value ||
        load.op != BufferLoadFormatXyzw || load.source2.kind != K::VccHi) return 0;
    const unsigned base = load.source1.reg, factor = ops[1].destination.reg;
    auto independent = [&](const auto& op, unsigned count) {
        const unsigned r = op.destination.reg;
        return op.destination.kind == K::ScalarRegister &&
               (eq.source0.reg < r || eq.source0.reg >= r+count) &&
               (r+count <= base || r >= base+4) &&
               (&op == &ops[1] || factor < r || factor >= r+count);
    };
    for (unsigned n : {1u,2u,4u})
        if (ops[n].op != VReadlaneB32 || !independent(ops[n],1)) return 0;
    if (cmp.op != VCmpGtF32 || !independent(cmp,2) ||
        move.op != VMovB32 || move.family != F::VOP1 ||
        mul.op != VMulLoU32 || mul.family != F::VOP3 ||
        mul.source0.kind != K::ScalarRegister || mul.source0.reg != factor ||
        mul.source1.kind != K::VectorRegister ||
        pick.op != SCselectB32 || pick.destination.kind != K::ScalarRegister ||
        pick.destination.reg != base+3 || pick.source0.kind != K::ScalarRegister ||
        pick.source0.reg != base+3 || pick.source1.kind != K::VccLo) return 0;
    return pick.programCounter;
}

// The comparison and both arms must already be independent of the
// intervening write. Keep the normal pending-word and VM retirement checks
// at each instruction. No wait here can make a scalar operand available.
inline unsigned scheduled_descriptor_select(std::span<const ShaderRecompiler::RdnaInstruction> ops,
                                            bool pending) {
    using K = ShaderRecompiler::RdnaOperandKind;
    using enum ShaderRecompiler::RdnaOpcode;
    if (ops.size() < 3) return 0;
    const auto& eq = ops[0];
    const auto& gap = ops[1];
    if (eq.op != SCmpEqU32 || eq.source0.kind != K::ScalarRegister ||
        eq.source1.kind != K::IntegerInlineConstant) return 0;

    unsigned next = 2;
    if (gap.op == SWaitcnt) {
        // VM-only partial wait before vector shift-adds. Do not extend
        // comparison evidence across mixed drains or other memory work.
        const unsigned wait = gap.rawWords[0] & 0xffffu;
        if (pending || (wait & 0x3ff0u) != 0x3f70u || !(wait & 0xc00fu)) return 0;
        while (next < ops.size() && ops[next].op == VLshlAddU32) ++next;
        if (next == 2 || next == ops.size()) return 0;
    }
    const auto& pick = ops[next];
    if (pick.op != SCselectB32 || pick.destination.kind != K::ScalarRegister ||
        pick.destination.reg % 4 != 3 || pick.source0.kind != K::ScalarRegister ||
        pick.source0.reg != pick.destination.reg) return 0;
    if (gap.op == SWaitcnt)
        return pick.source1.kind == K::VccLo ? pick.programCounter : 0;

    if (pick.source1.kind != K::ScalarRegister) return 0;
    if (gap.op == SMovB64 && gap.destination.kind == K::VccLo &&
        gap.source0.kind == K::ScalarRegister) return pick.programCounter;
    if (gap.op != SLoadDwordx4 || gap.destination.kind != K::ScalarRegister ||
        gap.dataDwordCount != 4) return 0;
    const unsigned dst = gap.destination.reg;
    auto overlaps = [dst](unsigned r) { return r >= dst && r < dst+4; };
    // Both the descriptor and the load are four-word aligned.
    if (overlaps(eq.source0.reg) || overlaps(pick.source1.reg) || overlaps(pick.destination.reg)) return 0;
    return pick.programCounter;
}

// Nonlegacy NGG Vertex ABI, no embedded fetch offsets. The pixel stage
// must consume only components supplied in the varying masks.
// The draw must provide the original topology and vertex indices.
inline std::optional<MetalStage> lower_vertex_msl(const ShaderRecompiler::RdnaProgram& program,
                                                  VertexState state, bool pair_tables) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using F = RdnaInstructionFamily;
    using enum RdnaOpcode;
    using Arg = RdnaOperand;
    enum Value { unknown, counts, vertices, primitives, shifted, allocation, prim_shift, vertex_shift };
    std::array<Value, 108> scalar{};
    scalar[3] = counts;
    Value m0 = unknown;
    RelativeSource relative;
    unsigned lane_pc = 0;
    const RdnaInstruction* exhaust = nullptr;
    std::optional<uint32_t> lane_index;
    enum Phase { setup, allocated, prim_mask, exported, waited, body, position, finished };
    Phase phase = setup;
    bool uses_extract64 = false, compare_float = false, turns = false, median = false;
    bool cube = false, floor_convert = false;
    bool primitive_done = false;
    std::array<std::string, 256> vgpr;
    // SSA names, never register numbers. A write automatically supersedes
    // the proof even if a VGPR is reused for a varying value.
    std::unordered_set<std::string> broadcasts;
    std::unordered_map<std::string,ScalarOffset> selected_ids;
    std::unordered_map<std::string,unsigned> byte_counts;
    // One scratch VGPR, with a single consumer per saved lane. Leave the
    // ordinary VGPR undefined until a later whole-register definition.
    struct Spill { std::string word; ScalarOffset offset; };
    std::unordered_map<unsigned,Spill> spills;
    unsigned scratch = 0;
    vgpr[5] = "id";
    vgpr[8] = "inst";
    std::string params_msl = "uint id [[vertex_id]], uint inst [[instance_id]]";
    std::string msl;
    bool separate_mac = false;
    std::string result;
    MetalStage stage;
    VectorMemory vm;
    bool pending = false;
    ScalarMemory sm(8);
    const RdnaInstruction* wide_compare = nullptr;
    VertexJoinDescriptor joined_descriptor;
    VertexJoinPair joined_pair;
    VertexExecWide::Views mandatory_views;
    std::bitset<32> mandatory_xy;
    std::vector<unsigned> unconditional_reads, unconditional_xyz;
    enum class Extent { unknown, full, empty };
    struct LaneMask {
        std::string condition;
        bool uniform = false;
        Extent extent = Extent::unknown;
        bool saved_exec = false;
        ScalarOffset exec_if{}; // captured comparison for SCC ? EXEC : 0
        int gt_word = -1, neq_read = -1;
    };
    const LaneMask vertex_exec{"true", true, Extent::full};
    const LaneMask empty_exec{"false", true, Extent::empty};
    std::array<LaneMask, 108> masks{};
    std::array<std::string, 108> words{};
    std::string scc;
    ScalarOffset comparison;
    unsigned descriptor_select_pc = 0;
    VertexCountArm count_arm;
    VertexCountXy count_xy;
    std::optional<VertexSccWordShape> selected_word;
    std::optional<unsigned> count_compare_pc;
    std::optional<unsigned> word_select_start;
    ProgramAdd relocation;
    // A conditional VCC pair may borrow an existing direct buffer slot
    // only if an unconditional read also binds the entire required prefix.
    struct Prefix { unsigned slot, end, load_pc; };
    std::optional<Prefix> required_prefix;
    struct GuardedQuad {
        unsigned dst, slot, first_word, base, descriptor_read;
        std::optional<unsigned> payload_dst{};
        std::optional<unsigned> literal_dst{}, inline_dst{}, movk_dst{}, bfm_dst{};
        unsigned literal_end{};
        bool waiting = true;
    };
    struct Guard {
        LaneMask mask;
        unsigned target, restore;
        decltype(vgpr) before;
        unsigned restore_pc{};
        bool clobbers_vcc{};
        unsigned alternate_end{}, alternate_start{};
        bool waiting_pair{};
        std::optional<VertexExecLiteralPair> literal_pair{};
        std::optional<VertexSccPair> scc_pair{};
        std::optional<VertexExponent> exponent{};
        bool clobbers_scc{};
        bool local_exec{};
        bool inverted_save{};
        VertexVccRead target_read{};
        std::optional<LaneMask> nested_pair{};
        VertexVccRead::FieldStep field_step{};
        unsigned table_ops{};
        VertexVccRead::Transform transform{};
        std::optional<LaneMask> upper_vote{};
        std::optional<VertexVccArms> paired{};
        std::optional<VertexVccReload> reload{};
        std::optional<VertexExecWide> wide{};
        std::optional<VertexSccDirectQuad> direct_quad{};
        std::optional<VertexSccWide> scc_wide{};
        std::optional<GuardedQuad> quad{};
        std::optional<VertexVccFields> fields{};
        std::optional<VertexSccWord> word{};
    };
    constexpr unsigned no_restore = 108;
    std::vector<Guard> guards;
    std::optional<bool> vcc_zero;
    std::optional<unsigned> direct_neq;
    unsigned vcc_index_max = ~0u;
    bool vcc_field_valid = false;
    auto overwrite = [&](unsigned dst) {
        if (dst >= 106) {
            vcc_zero.reset();
            direct_neq.reset();
        }
        if (dst == 106) {
            vcc_index_max = ~0u;
            vcc_field_valid = false;
        }
        scalar.at(dst) = unknown;
        words.at(dst).clear();
        masks.at(dst & ~1u) = {};
    };
    std::array<unsigned, 32> varying_masks{};
    std::string fields, attributes;
    unsigned serial = 0, pc = 0;
    unsigned opcode = 0;
    unsigned joined_restore = 0, skip_until = 0;
    std::string counter_lo;
    ScalarOffset counter_offset;
    auto check = [&](bool ok, std::source_location at = std::source_location::current()) {
        if (!ok) throw LoweringError("unsupported vertex dataflow at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")", at);
    };
    auto unsupported = [&](std::string reason) {
        throw std::runtime_error(reason + " at byte " + std::to_string(pc));
    };
    auto physical = [&](Arg a) -> unsigned {
        if (a.kind == K::VccLo) return 106;
        if (a.kind == K::VccHi) return 107;
        check(a.kind == K::ScalarRegister && a.reg < 106);
        return a.reg;
    };
    auto sgpr = [&](Arg a) -> Value& {
        return scalar[physical(a)];
    };
    auto save = [&](unsigned dst, std::string value, ScalarOffset offset = {}) {
        sm.define(dst,std::move(offset));
        overwrite(dst);
        words[dst] = std::move(value);
    };
    auto assign = [&](Arg a, Value value) {
        const auto dst = physical(a);
        save(dst, {});
        scalar[dst] = value;
    };
    auto immediate = [](Arg a, unsigned n) {
        return (a.kind == K::IntegerInlineConstant || a.kind == K::LiteralConstant) && a.value == n;
    };
    auto reg = [&](Arg a) -> std::string& {
        check(a.kind == K::VectorRegister && a.reg < vgpr.size() && !vm.pending[a.reg]);
        return vgpr[a.reg];
    };
    auto word = [&](unsigned n) {
        // Only untouched words can be specialized from a captured user bank.
        if (sm.direct(n, 1)) {
            if (n - 8 >= state.users.size()) unsupported("missing vertex user register s" + std::to_string(n));
            return std::to_string(state.users[n - 8]) + "u";
        }
        return words[n].empty() ? sm.read(n) : words[n];
    };
    auto read = [&](Arg a) {
        if (a.kind == K::IntegerInlineConstant || a.kind == K::FloatInlineConstant ||
            a.kind == K::LiteralConstant) return std::to_string(a.value) + "u";
        if (a.kind == K::VccLo || a.kind == K::VccHi || a.kind == K::ScalarRegister)
            return word(physical(a));
        check(!reg(a).empty());
        return reg(a);
    };
    auto as_float = [&](Arg a, const std::string& source = {}) {
        auto x = "as_type<float>(" + (source.empty() ? read(a) : source) + ")";
        if (a.absolute) x = "abs(" + x + ")";
        return a.negate ? "-" + x : x;
    };
    auto emit = [&](const std::string& expr) {
        auto name = "r" + std::to_string(serial++);
        msl += "    uint " + name + " = " + expr + ";\n";
        return name;
    };
    auto pair = [&](Arg a) {
        const auto n = physical(a);
        check(!(n & 1) && (n <= 100 || n == 106));
        return n;
    };
    // Predicate pairs are meaningful only at the current vertex lane.
    // Invalidate the previous definition of both words before publishing one.
    auto predicate = [&](Arg dst, LaneMask value) {
        const auto n = pair(dst);
        save(n, {});
        save(n+1, {});
        masks[n] = std::move(value);
    };
    auto mask = [&](Arg a) {
        const auto n = pair(a);
        check(!masks[n].condition.empty());
        return masks[n];
    };
    std::optional<VertexExecPair> partition;
    auto end_arm = [&] {
        check(!pending && partition->loading.none());
        // Scalar instructions run once per nonempty wave subset. If the
        // first subset ran, the second may see its writes. Never guess.
        for (unsigned n = 0; n < words.size(); ++n)
            if (partition->modified[n]) save(n,{});
        partition->modified.reset();
        scc.clear();
    };
    auto join = [&] {
        auto& g = guards.back();
        check(!g.word && !g.waiting_pair && (!g.target || g.target == pc));
        for (unsigned n = 0; n < vgpr.size(); ++n) {
            auto& value = vgpr[n];
            const auto& old = g.before[n];
            if (value == old) continue;
            // A temporary may exist only within the active arm. Do not
            // let such a definition reach any unguarded consumer.
            if (old.empty() || value.empty()) {
                value.clear();
                continue;
            }
            value = emit("(" + g.mask.condition + ") ? " + value + " : " + old);
        }
        // A scalar definition from a skipped arm cannot replace an
        // earlier flag or either half of the VCC pair after the join.
        if (g.direct_quad) {
            check(g.direct_quad->retired);
            g.direct_quad->discard(save);
        }
        if (g.scc_wide) {
            check(!g.scc_wide->waiting);
            g.scc_wide->discard(save);
        }
        if (g.wide) {
            check(!g.wide->waiting);
            g.wide->discard(save);
        }
        if (g.quad) {
            check(!g.quad->waiting);
            // A known skip never entered this arm. Otherwise the wave
            // may have written private scalars even for inactive lanes.
            if (g.quad->literal_dst) save(*g.quad->literal_dst,{});
            if (g.quad->inline_dst) save(*g.quad->inline_dst,{});
            if (g.quad->movk_dst) save(*g.quad->movk_dst,{});
            if (g.quad->bfm_dst) save(*g.quad->bfm_dst,{});
            for (unsigned j = 0; j < 4; ++j) {
                save(g.quad->dst+j,{});
                if (g.quad->payload_dst) save(*g.quad->payload_dst+j,{});
            }
        }
        if (g.reload) {
            check(!g.reload->waiting);
            for (unsigned j = 0; j < 4; ++j) save(g.reload->dst+j,{});
        }
        if (g.literal_pair)
            for (unsigned r : g.literal_pair->literals) save(r,{});
        if (g.clobbers_vcc) {
            save(106, {});
            save(107, {});
        }
        if (g.fields) {
            check(!pending);
            g.fields->discard(save);
        }
        if (g.paired) {
            check(!pending);
            g.paired->discard(save);
        }
        if (g.target_read.test >= 0) {
            check(!pending);
            for (unsigned base : {g.target_read.descriptor,g.target_read.data})
                for (unsigned n = base; n < base+4; ++n) save(n,{});
        }
        // The short arm only writes s0. The long arm replaces both
        // descriptor pairs with predicates. Neither definition survives.
        if (g.exponent) {
            for (unsigned n = 0; n < (g.scc_pair ? 4u : 1u); ++n) save(n,{});
        } else if (g.scc_pair)
            for (unsigned n = 0; n < 2*g.scc_pair->comparisons; ++n) save(n,{});
        if (g.clobbers_scc) scc.clear();
        guards.pop_back();
    };
    auto forward = [&](unsigned target) {
        check(target > pc && FindInstructionAtProgramCounter(program,target));
        for (const auto& g : guards) check(!g.target || target <= g.target);
    };
    for (const auto& i : program.instructions) try {
        opcode = static_cast<unsigned>(i.op);
        check(i.programCounter == pc && phase != finished && !i.clampResult && i.unsupportedReason.empty());
        if (pc < skip_until) {
            pc += 4*i.wordCount;
            continue;
        }
        const auto &a = i.source0, &b = i.source1, &c = i.source2, &d = i.destination;
        const bool mad = i.family == F::VOP3 && (i.op == VMadF32 || i.op == VFmaF32);
        // Native three-VGPR MAD with only the post-add x2 modifier.
        const bool scaled_mad = mad && i.op == VMadF32 && i.wordCount == 2 && i.sourceCount == 3 &&
                                a.kind == K::VectorRegister && b.kind == K::VectorRegister &&
                                c.kind == K::VectorRegister && d.omod == 1 &&
                                (i.rawWords[0] & 0xffffff00u) == 0xd5410000u &&
                                (i.rawWords[1] >> 27) == 1u;
        const bool vop3_mac = i.family == F::VOP3 && i.op == VMacF32;
        const bool scaled_mac = vertex_scaled_mac(i);
        if (vop3_mac && !scaled_mac) {
            // The decoder takes the accumulator from VDST and ignores the SRC2 field.
            const bool separate = i.opcodeId == 0x11f &&
                (a.kind == K::VectorRegister || a.kind == K::ScalarRegister);
            const bool fused = i.opcodeId == 0x12b && a.kind == K::VectorRegister;
            check(i.wordCount == 2 && (separate || fused) && b.kind == K::VectorRegister &&
                  a.negate != b.negate &&
                  (i.rawWords[1] & 0xfffc0000u) == (a.negate ? 1u << 29 : 1u << 30));
        }
        const bool extrema = i.family == F::VOP3 && (i.op == VMin3F32 || i.op == VMax3F32);
        const bool select = i.family == F::VOP3 && i.op == VCndmaskB32;
        const bool move = d.explicitSdwaDst && i.family == F::VOP1 && i.op == VMovB32;
        const bool log = d.explicitSdwaDst && i.family == F::VOP1 && i.op == VLogF32;
        const bool neg_exp = d.explicitSdwaDst && i.family == F::VOP1 && i.op == VExpF32;
        const bool rcp_abs = d.explicitSdwaDst && i.family == F::VOP1 && i.op == VRcpF32;
        const bool clamp_max = d.explicitSdwaDst && i.family == F::VOP2 && i.op == VMaxF32 &&
                               d.clamp && (a.kind == K::IntegerInlineConstant || a.kind == K::FloatInlineConstant) &&
                               b.kind == K::VectorRegister && (i.rawWords[1] & 0xffffff00u) == 0x06862600u;
        const bool neg_add = d.explicitSdwaDst && i.family == F::VOP2 && i.op == VAddF32 &&
                             a.negate && b.negate;
        const bool scaled_add = d.explicitSdwaDst && i.family == F::VOP2 && i.op == VAddF32 &&
                                d.omod == 1 && a.kind == K::VectorRegister && b.kind == K::VectorRegister &&
                                (i.rawWords[1] & 0xffffff00u) == 0x06064600u;
        const bool fp_sdwa = log || (d.explicitSdwaDst && i.family == F::VOP2 &&
                                    (i.op == VMulF32 || i.op == VSubF32));
        const bool abs_gt = i.op == VCmpGtF32 && a.absolute;
        const bool abs_lt = i.op == VCmpLtF32 && a.absolute;
        auto plain = [&](const Arg& x, bool src0 = false, bool dest = false) {
            const bool fp = mad || fp_sdwa || ((extrema || select) && !dest);
            check((!x.absolute || (!dest && (fp || rcp_abs || (src0 && (abs_gt || abs_lt))))) &&
                  (!x.negate || (!dest && (fp || move || neg_add || vop3_mac || (src0 && neg_exp)))) &&
                  !x.negateHi && (!x.clamp || (dest && (fp || clamp_max))) &&
                  (!x.omod || (dest && (scaled_add || scaled_mad || scaled_mac || (fp_sdwa && x.omod <= 3)))) &&
                  !x.opSel && !x.opSelHi && !x.dpp && !x.dpp8 && !x.sdwaSext &&
                  (x.sdwaSel == 6 || (src0 && move && x.sdwaSel < 6)));
        };
        plain(a,true);
        for (const auto& x : {b,c,i.source3}) plain(x);
        plain(d,false,true);
        if (d.explicitSdwaDst) {
            check((i.rawWords[0] & 511) == 249 && i.wordCount == 2);
            if (move) check((i.rawWords[1] & 0xff68ff00u) == 0x00000600u);
            else if (neg_exp) {
                // V_EXP_F32 SDWA, DWORD -VGPR to DWORD with no other modifiers.
                check(i.sourceCount == 1 && a.kind == K::VectorRegister && a.negate &&
                      (i.rawWords[0] & ~0x01fe0000u) == 0x7e004af9u &&
                      (i.rawWords[1] & 0xffffff00u) == 0x00160600u);
            } else if (rcp_abs) {
                // DWORD abs(VGPR) to DWORD, without other modifiers or reserved bits.
                check(a.kind == K::VectorRegister && a.absolute &&
                      (i.rawWords[1] & 0xffffff00u) == 0x00260600u);
            } else if (neg_add) {
                // Full DWORD -VGPR + -VGPR, with no output modifiers.
                check(a.kind == K::VectorRegister && b.kind == K::VectorRegister &&
                      (i.rawWords[1] & 0xffffff00u) == 0x16160600u);
            } else if (i.op == VMulF32) {
                // Full DWORD products. read() requires a defined word even
                // for either VCC half. A lane predicate supplies no scalar bits.
                const auto flags = i.rawWords[1] & 0xffffff00u;
                check((flags & 0x6f6fbf00u) == 0x06060600u ||
                      (b.kind == K::VectorRegister &&
                       ((flags == 0x06862600u && a.kind == K::ScalarRegister && d.clamp &&
                         !a.absolute && !b.absolute && !a.negate && !b.negate) ||
                        (flags == 0x06a60600u && a.kind == K::ScalarRegister && a.absolute) ||
                        (flags == 0x26060600u && a.kind == K::VectorRegister && b.absolute) ||
                        (flags == 0x26862600u && a.kind == K::VccHi && b.absolute && d.clamp) ||
                        ((flags == 0x26860600u || flags == 0x26862600u) && b.absolute &&
                         (a.kind == K::ScalarRegister || a.kind == K::VccLo)))));
            } else if (fp_sdwa) {
                // Full DWORD sources and destination only, no ignored bits.
                check(!d.sdwaDstUnused && !(i.rawWords[1] & (log ? 0xff400000u : 0x40400000u)));
            } else check(scaled_add || clamp_max || (i.family == F::VOP2 && (i.rawWords[1] & 0x7f7fff00u) == 0x06060600u));
        }
        // Reject reserved modifier combinations ignored by the decoder too.
        if (i.family == F::VOP3) {
            const bool pair_out = i.op == VMadU64U32 || i.op == VAddcU32;
            const auto reserved = pair_out ? 0x8000u : mad ? 0x7800u :
                                  extrema ? 0xf800u : select ? 0xfc00u : 0xff00u;
            const auto modifiers = mad ? 0x18000000u : select || vop3_mac ? 0x98000000u : 0xf8000000u;
            check(!(i.rawWords[0] & reserved) && (scaled_mad || scaled_mac || !(i.rawWords[1] & modifiers)));
        }
        if (partition && pc == partition->complement) {
            auto& g = guards.back();
            end_arm();
            vm.alternate(guards.size(),check);
            vgpr.swap(g.before);
            const auto extent = g.mask.extent;
            g.mask = extent == Extent::full ? empty_exec : extent == Extent::empty ? vertex_exec :
                     LaneMask{"!(" + g.mask.condition + ")",g.mask.uniform};
            g.target = partition->restore;
            // Both the ANDN2 and its adjacent EXECZ were checked together.
            skip_until = g.mask.extent == Extent::empty ? g.target : pc+8;
            pc += 4;
            continue;
        }
        if (partition && pc == partition->restore) {
            auto& g = guards.back();
            end_arm();
            // A statically selected side can define fresh temporaries.
            if (g.mask.extent == Extent::empty) vgpr.swap(g.before);
            if (g.mask.extent != Extent::unknown) g.before = vgpr;
            partition.reset();
        }
        if (joined_restore && pc == joined_restore) {
            joined_restore = 0;
            pc += 4;
            continue;
        }
        if (!guards.empty() && guards.back().target == pc && guards.back().restore_pc) {
            joined_restore = guards.back().restore_pc;
            join();
        }
        // Predicated VGPR writes have no effects on inactive lanes. In
        // particular, do not speculate scalar memory across an EXECZ skip.
        while (!guards.empty() && guards.back().restore == no_restore && guards.back().target == pc)
            join();
        vm.guard(guards.size(),check);
        bool guarded_reload = false, guarded_pair = false, target_read = false, paired = false, paired_x = false;
        bool guarded_quad = false, local_save = false;
        bool nested_raw = false, nested_table = false, nested_xyz = false;
        bool local_product = false, local_increment = false;
        if (!guards.empty()) {
            for (const auto& g : guards)
                check(!g.target || pc < g.target || (&g == &guards.back() && pc == g.target &&
                      i.op == SMovB64 && d.kind == K::ExecLo));
            // Only a whole-wave arm may use a private VCC temporary.
            // No scalar memory or saved EXEC pair is involved.
            const bool literal = i.op == SMovB32 && i.wordCount == 2 &&
                i.rawWords[0] == 0xbeea03ffu && a.kind == K::LiteralConstant;
            // The inline clear needs no binding. save() invalidates the
            // predicate immediately and the join discards both scalar words.
            const bool clear_hi = i.op == SMovB32 && i.wordCount == 1 &&
                d.kind == K::VccHi && a.kind == K::IntegerInlineConstant && a.value == 0;
            // A scalar branch selects the entire wave without narrowing EXEC.
            // mask() requires an intact aligned predicate, and predicate()
            // checks both VCC words for pending loads. Never infer a wave
            // vote from a varying lane or use vertex_exec inside SAVEEXEC.
            const bool intersection = i.op == SAndB64 && i.family == F::SOP2 &&
                i.wordCount == 1 && i.sourceCount == 2 && i.dataDwordCount == 2 &&
                ((a.kind == K::ExecLo && b.kind == K::ScalarRegister) ||
                 (b.kind == K::ExecLo && a.kind == K::ScalarRegister));
            const bool local_vcc = guards.size() == 1 && guards.back().restore == no_restore &&
                (clear_hi || (d.kind == K::VccLo && (literal || i.family == F::VOPC || intersection)));
            // Only the VCCZ alternate chain can consume the two private
            // payload pairs here. All arms retain EXEC and rejoin together.
            const auto& read_arm = guards.front().target_read;
            const bool nested_vote = intersection && (guards.size() == 2 || guards.size() == 3) &&
                guards.back().alternate_start == pc && read_arm.payload >= 0 &&
                d.kind == K::VccLo && a.kind == K::ExecLo &&
                b.reg == read_arm.data + 2*(guards.size()-2) && mask(b).uniform &&
                std::ranges::all_of(guards,[&](const Guard& g) {
                    return g.alternate_start && g.restore == no_restore && g.mask.uniform &&
                           g.target == guards.front().target;
                });
            if (nested_vote && guards.size() == 2 && i.rawWords[0] == 0x87ea047eu)
                guards.back().transform.voted = true;
            if (local_vcc || nested_vote) {
                guards.back().clobbers_vcc = true;
                guards.back().clobbers_scc |= intersection;
            }
            // A per-lane predicate cannot establish wave activity. Only
            // publish scalar definitions when every enclosing EXECZ is
            // proven to fall through, and never overwrite a live save.
            const bool load = i.op == SBufferLoadDword || i.op == SBufferLoadDwordx2 ||
                              i.op == SBufferLoadDwordx4 || i.op == SBufferLoadDwordx8 ||
                              i.op == SBufferLoadDwordx16;
            const bool private_scalar = partition && (guards.size() > 1 ||
                guards.back().mask.extent == Extent::unknown);
            const bool private_compare = partition && i.family == F::VOPC;
            if (private_compare || (private_scalar && (load || i.op == SMovB32))) {
                const unsigned dst = physical(d);
                const unsigned count = private_compare ? 2 : load ? i.dataDwordCount : 1;
                check(dst+count <= words.size());
                for (unsigned n = dst; n < dst+count; ++n) {
                    partition->modified.set(n);
                    if (load) partition->loading.set(n);
                }
            }
            const bool scalar_arm = (load || i.op == SMovB32 || i.op == SWaitcnt) &&
                (private_scalar || std::ranges::all_of(guards, [](const Guard& g) {
                    return g.restore != no_restore && g.target && g.mask.extent == Extent::full;
                }));
            if (scalar_arm && i.op != SWaitcnt) {
                const auto dst = physical(d), count = load ? unsigned(i.dataDwordCount) : 1u;
                for (const auto& g : guards)
                    check(dst + count <= g.restore || dst >= g.restore + 2);
            }
            auto& arm = guards.back();
            // EXECZ may bypass the entire arm. Only a retired, mandatory
            // descriptor can supply scalar words without a new request.
            bool quad_write = false;
            if (arm.inverted_save && arm.target && pc != arm.target) {
                guarded_quad = i.op == SLoadDwordx4 && guards.size() == 1 && !arm.quad &&
                    !partition && !required_prefix && !pending && vm.issued == vm.retired;
                if (arm.quad && i.op == SBufferLoadDwordx4) {
                    const auto& q = *arm.quad;
                    check(guards.size() == 1 && !pending && !partition && !required_prefix &&
                          vm.issued == vm.retired && q.bfm_dst && !q.waiting && !q.payload_dst);
                    guarded_quad = true;
                }
                if (arm.quad && (i.op == SMovB32 || i.op == SMovkI32 || i.op == SBfmB32)) {
                    auto& q = *arm.quad;
                    const unsigned dst = d.reg;
                    check(q.waiting && i.sourceCount == (i.op == SBfmB32 ? 2 : 1) &&
                          d.kind == K::ScalarRegister && dst < 106 &&
                          (dst < q.dst || dst >= q.dst+4) && (dst & ~1u) != q.base &&
                          (dst & ~1u) != arm.restore && masks[dst & ~1u].condition.empty());
                    const unsigned mov = 0xbe800300u | dst << 16;
                    if (i.op == SBfmB32) {
                        // Only an adjacent fourth definition with two inline counts.
                        // Validate both before the common BFM lowering masks them.
                        const unsigned word = i.rawWords[0];
                        check(q.movk_dst && !q.bfm_dst && pc == q.literal_end + 8 &&
                              dst != *q.literal_dst && dst != *q.inline_dst && dst != *q.movk_dst &&
                              i.family == F::SOP2 && i.opcodeId == 0x24 && i.wordCount == 1 &&
                              (word >> 16) == (0x9200u | dst));
                        auto count = [](const auto& src, int code) {
                            const int value = code <= 192 ? code - 128 : 192 - code;
                            return code >= 128 && code <= 208 && src.kind == K::IntegerInlineConstant &&
                                   src.signedVal == value && src.value == static_cast<unsigned>(value);
                        };
                        check(count(a,word & 255u) && count(b,(word >> 8) & 255u));
                        q.bfm_dst = dst;
                    } else if (i.op == SMovkI32) {
                        // Only a third, adjacent private definition. Check both
                        // decoded forms of the signed immediate before saving it.
                        const unsigned imm = i.rawWords[0] & 0xffffu;
                        const int value = static_cast<int>(imm ^ 0x8000u) - 0x8000;
                        check(q.inline_dst && !q.movk_dst && pc == q.literal_end + 4 &&
                              dst != *q.literal_dst && dst != *q.inline_dst &&
                              i.family == F::SOPK && i.opcodeId == 0 && i.wordCount == 1 &&
                              i.rawWords[0] == (0xb0000000u | dst << 16 | imm) &&
                              a.kind == K::IntegerInlineConstant && a.signedVal == value &&
                              a.value == static_cast<unsigned>(value));
                        q.movk_dst = dst;
                    } else if (!q.literal_dst) {
                        check(i.family == F::SOP1 && i.wordCount == 2 && a.kind == K::LiteralConstant &&
                              i.rawWords[0] == (mov | 0xffu) && i.rawWords[1] == a.value);
                        q.literal_dst = dst;
                        q.literal_end = pc + 8;
                    } else {
                        // Only the immediately following integer move can
                        // define a second private word before retirement.
                        const unsigned src = i.rawWords[0] & 0xffu;
                        check(!q.inline_dst && pc == q.literal_end && dst != *q.literal_dst &&
                              i.family == F::SOP1 && i.wordCount == 1 && i.rawWords[0] == (mov | src) &&
                              a.kind == K::IntegerInlineConstant && src >= 128 && src <= 208 &&
                              a.value == (src <= 192 ? src - 128u : 192u - src));
                        q.inline_dst = dst;
                    }
                    quad_write = true;
                }
                check(guarded_quad || quad_write || (arm.quad && i.op == SWaitcnt) ||
                      ((i.family == F::VOP1 || i.family == F::VOP2 || i.family == F::VOP3) &&
                       d.kind == K::VectorRegister));
            }
            paired = guards.size() == 1 && arm.paired && arm.paired->accepts(pc);
            if (guards.front().paired && i.family == F::MUBUF) {
                check(guards.size() == 1 && !pending && arm.mask.uniform &&
                      arm.paired->indexed_x(program,i));
                paired_x = true;
            }
            if (paired && d.kind == K::VccLo) arm.clobbers_vcc = true;
            target_read = guards.size() == 1 && arm.target_read.accepts(i,arm.target,check);
            // A scalar branch leaves the incoming EXEC intact. Inside its
            // CMPX region keep the product private to active vector consumers.
            local_save = guards.size() == 1 && arm.restore == no_restore &&
                i.op == SMovB64 && d.kind == K::ScalarRegister && a.kind == K::ExecLo;
            local_product = arm.local_exec && i.op == SMulI32 && i.wordCount == 1 &&
                d.kind == K::VccLo && a.kind == K::ScalarRegister && b.kind == K::VccHi;
            local_increment = arm.local_exec && i.op == SAddI32 && i.wordCount == 1 &&
                d.kind == K::VccHi && a.kind == K::VccHi &&
                b.kind == K::IntegerInlineConstant && b.value == 1;
            if (arm.local_exec && arm.clobbers_scc && i.op == BufferLoadFormatX) {
                const auto ops = std::span(program.instructions);
                const auto pos = &i - ops.data();
                constexpr auto prefix = VertexCounterLoop::prefix_size;
                check(pos >= prefix && !pending && guards.front().clobbers_vcc);
                const auto loop = VertexCounterLoop::prove(ops.subspan(pos-prefix),arm.restore,arm.target,
                                                           sm,vm,arm.before,byte_counts,check);
                const bool empty = byte_counts.at(arm.before[loop.bound]) == 0;
                auto request = empty ? std::nullopt :
                    VertexCounterRequest::match(ops.first(pos),loop,stage,sm,arm.before,pc);
                const auto target = request ? request->bypass_join(state,state.counter_draw,guards) : 0;
                if (target) {
                    // Both verified paths execute the same zero moves
                    // and save full incoming EXEC before CMPX. The
                    // product and increment never execute. Keep SCC
                    // and let vm.guard unwind the untouched VM splits.
                    vgpr = arm.before;
                    masks[arm.restore] = vertex_exec;
                    masks[arm.restore].saved_exec = true;
                    save(106,counter_lo,counter_offset);
                    save(107,"0u",{{{ScalarOffset::literal,0}}});
                    guards.clear();
                    skip_until = target;
                    pc += 4*i.wordCount;
                    continue;
                }
                if (empty || (request && request->bypass(state,state.counter_draw,guards))) {
                    // A zero mask or rechecked draw proves no iteration
                    // runs. Discard the speculative index ALU. The
                    // local increment never published SCC and no VM work
                    // (including waits) has been issued on the real queue.
                    vgpr = arm.before;
                    arm.clobbers_scc = false;
                    skip_until = loop.restore;
                    pc += 4*i.wordCount;
                    continue;
                }
                // A direct SGPR tuple is not evidence that its view exists
                // on a wave which skips every iteration. Never add a binding.
                if (request) throw *request;
                for (auto base : loop.descriptors)
                    if (std::ranges::none_of(stage.buffers,[&](const IndexedBuffer& view) {
                        return view.descriptor == DescriptorRef{-1,base-8} && !view.base_offset &&
                               view.typed == TypedFormat::none && view.formatted_words;
                    })) unsupported("guarded counter loop requires conditional buffer binding");
                unsupported("guarded counter loop requires verified loop-carried values");
            }
            if (arm.local_exec && pc != arm.target && !local_product && !local_increment)
                check((i.family == F::VOP1 || i.family == F::VOP2) && d.kind == K::VectorRegister);
            guarded_pair = !partition && guards.size() == 1 && !arm.alternate_end && arm.target && !arm.restore_pc &&
                arm.restore < 106 && arm.mask.extent == Extent::unknown &&
                i.op == SBufferLoadDwordx2 && d.kind == K::VccLo;
            if (arm.direct_quad) {
                if (arm.direct_quad->advance(i,arm.mask.condition,save,emit,check)) {
                    pc += 4*i.wordCount;
                    continue;
                }
            } else if (i.op == SBufferLoadDwordx4 && phase == body && guards.size() == 1 &&
                       arm.restore == no_restore && !arm.alternate_end && !arm.alternate_start &&
                       !partition && !pending && !required_prefix && vm.issued == vm.retired &&
                       !scc.empty() && arm.mask.condition == scc) {
                arm.direct_quad = VertexSccDirectQuad::prove(wide_compare,i,arm.target,sm,
                                                           stage.reads,unconditional_reads);
                if (arm.direct_quad) {
                    arm.direct_quad->discard(save);
                    pc += 8;
                    continue;
                }
            }
            if (arm.scc_wide) {
                if (arm.scc_wide->advance(i,arm.mask.condition,save,emit,check)) {
                    pc += 4;
                    continue;
                }
            } else if (i.op == SBufferLoadDwordx16 && guards.size() == 1 && arm.restore == no_restore &&
                       !arm.alternate_end && !arm.alternate_start && !partition && !pending &&
                       !required_prefix && vm.issued == vm.retired) {
                arm.scc_wide = VertexSccWide::prove(wide_compare,i,arm.target,sm,stage.reads,unconditional_reads,check);
                arm.scc_wide->discard(save);
                pc += 8;
                continue;
            }
            if (i.op == SBufferLoadDwordx16 && !scalar_arm && guards.size() == 1 &&
                arm.restore != no_restore && arm.target && arm.mask.extent == Extent::unknown &&
                !arm.reload && !arm.local_exec && !partition && !required_prefix && !pending && !arm.quad) {
                if (!arm.wide) {
                    arm.wide = VertexExecWide::prove(program,i,arm.target,arm.restore,sm,stage.reads,
                                                     unconditional_reads,mandatory_views,check);
                    arm.wide->discard(save);
                }
                pc += 4*i.wordCount;
                continue;
            }
            if (arm.quad) {
                if (i.op == SWaitcnt)
                    check(arm.quad->waiting && i.wordCount == 1 &&
                          (i.rawWords[0] == 0xbf8cc07fu || i.rawWords[0] == 0xbf8c0070u));
                else check(guarded_quad || quad_write || pc == arm.target || (d.kind == K::VectorRegister &&
                    (i.op == VMovB32 || i.op == VMulF32 || i.op == VMacF32 || mad)));
            }
            guarded_quad |= i.op == SBufferLoadDwordx4 && !scalar_arm && guards.size() == 1 &&
                arm.restore != no_restore && arm.target && !arm.reload && !arm.local_exec &&
                !partition && !required_prefix && !pending && vm.issued == vm.retired;
            if (arm.reload) {
                // Until the exact restore, only vector consumers can observe
                // the retired words. No further scalar definitions or exits.
                if (arm.reload->waiting) {
                    // The standalone arm schedules independent arithmetic before
                    // LGKM drains. Both the old and pending words are undefined
                    // until the wait, so ordinary read() rejects any alias.
                    if (i.op == SWaitcnt) {
                        check(i.rawWords[0] == 0xbf8cc07fu);
                        guarded_reload = true;
                    } else check(guards.size() == 1 && d.kind == K::VectorRegister &&
                        (i.op == VMulF32 || i.op == VMacF32 || i.op == VMadF32 || i.op == VSubrevF32));
                } else if (i.op == SBufferLoadDwordx2) {
                    guarded_reload = true;
                } else check(pc == arm.target || (d.kind == K::VectorRegister &&
                    (i.family == F::VOP1 || i.family == F::VOP2 || i.family == F::VOP3)));
            } else if (!guarded_quad && i.op == SLoadDwordx4 && (guards.size() == 1 ||
                       (guards.size() == 2 && guards.front().paired)) &&
                       arm.target && !arm.restore_pc && arm.restore < 106 && !arm.mask.uniform &&
                       !pending && vm.issued == vm.retired && !partition && !required_prefix) {
                guarded_reload = true;
            }
            const bool exponent_mask = i.op == SBfmB32 && guards.size() == 1 &&
                arm.restore == no_restore && !arm.alternate_start && !arm.alternate_end &&
                !partition && !pending && !required_prefix && !arm.scc_pair && !arm.exponent;
            if (exponent_mask) {
                check(pc >= 20 && count_compare_pc == pc-20 && arm.mask.condition == scc);
                arm.exponent = VertexExponent::begin(program,i,arm.target,sm,vm,stage.reads,
                                                     unconditional_reads,check);
            } else if (arm.exponent) {
                check(arm.exponent->accepts(i,sm,arm.waiting_pair));
            }
            const bool exponent_body = arm.exponent && pc < arm.exponent->start+180;
            const bool pair_compare = !exponent_body && arm.scc_pair && arm.scc_pair->compare(
                i,arm.waiting_pair,sm,stage.buffers,mandatory_xy,check);
            if (!arm.scc_pair && !partition && guards.size() == 1 && arm.restore == no_restore &&
                !arm.alternate_start && !arm.alternate_end && !arm.paired && !arm.fields &&
                !pending && !required_prefix && vm.issued == vm.retired &&
                i.op == SBufferLoadDwordx2 && d.kind == K::VccLo) {
                if (exponent_body)
                    arm.scc_pair = VertexSccPair{arm.exponent->pair_slot(i,sm,stage.reads,unconditional_reads,check)};
                else arm.scc_pair = VertexSccPair::prove(program,i,arm.target,sm,stage.reads,unconditional_reads,check);
                guarded_pair = true;
            }
            const bool pair_literal = arm.waiting_pair && arm.literal_pair && i.op == SMovB32;
            if (arm.waiting_pair && !pair_compare && !pair_literal)
                check(d.kind == K::VectorRegister || i.rawWords[0] == 0xbf8cc07fu);
            bool nested_field = false;
            bool nested_wait = !pending && !partition && !required_prefix &&
                vm.third_vote_wait(program,i,guards,no_restore,vgpr);
            if (guards.size() == 2 && arm.alternate_end == guards.front().target &&
                arm.mask.uniform && guards.front().mask.uniform && !pending &&
                (i.op == SLoadDword || i.op == SWaitcnt) && read_arm.nested(program,pc)) {
                if (i.op == SWaitcnt) nested_wait = read_arm.nested_vm_wait(i,vm);
                else {
                    check(vm.issued == vm.retired && read_arm.nested_word(i,sm));
                    arm.transform.remember(sm,stage.reads,unconditional_reads,read_arm.test & ~vertex_direct_vcc);
                    arm.nested_pair = mask(d);
                    nested_raw = true;
                }
            } else if (arm.nested_pair) {
                if (pending) {
                    check(i.op == SWaitcnt && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu);
                    nested_wait = true;
                } else if (i.op == BufferLoadFormatXyz) {
                    check(vm.issued == vm.retired && guards.size() == 2 && read_arm.xyz(i,arm.table_ops));
                    arm.transform.issued = nested_xyz = true;
                } else if (i.op == SWaitcnt) {
                    check(arm.transform.issued && read_arm.xyz_wait(i,vm));
                    arm.transform.ready = true;
                    nested_wait = true;
                } else if (i.op == SLoadDwordx4) {
                    check(read_arm.begin_table(i,sm,arm.field_step));
                    nested_table = true;
                } else if (arm.transform.normalize(i,read_arm.start)) {
                    check(guards.size() == 2 && arm.alternate_end == guards.front().target &&
                          arm.mask.uniform && guards.front().mask.uniform && vm.issued == vm.retired);
                    arm.transform.bytes += 4*i.wordCount;
                } else if (arm.transform.issued && (i.op == VMadF32 || i.op == VMacF32)) {
                    check(guards.size() == 2 && arm.alternate_end == guards.front().target &&
                          arm.mask.uniform && guards.front().mask.uniform && vm.issued == vm.retired &&
                          arm.transform.advance(i,read_arm.start,sm,stage.reads,unconditional_reads));
                    separate_mac = true;
                } else if (i.op != SBranch && (i.op != VMovB32 || d.kind != K::VectorRegister)) {
                    if (arm.field_step == VertexVccRead::FieldStep::descriptor_read) {
                        check(read_arm.table_op(i,sm,arm.table_ops));
                        // Save the word-3 vote before s6 takes the seven-bit field.
                        if (d.kind == K::ScalarRegister && d.reg == read_arm.data+2)
                            arm.upper_vote = mask(d);
                        ++arm.table_ops;
                    } else check(read_arm.advance_field(i,sm,arm.field_step));
                    nested_field = true;
                    // save() kills the predicate. Restore the incoming vote
                    // only on bypass and discard both halves at the join.
                    arm.clobbers_vcc |= d.kind == K::VccLo;
                    arm.clobbers_scc = true;
                }
            }
            const bool target_compare = guards.size() == 1 && arm.target_read.compare(i,sm);
            const bool field_group = arm.fields && arm.fields->accepts(pc);
            if (i.op == SBufferLoadDword && guards.size() == 1 && arm.restore == no_restore &&
                !arm.word && !partition && !pending && !required_prefix && vm.issued == vm.retired &&
                phase == body && !scc.empty())
                arm.word = VertexSccWord::prove(program,i,arm.target,sm,stage.reads,unconditional_reads);
            const bool private_word = arm.word &&
                (i.op == SBufferLoadDword || pc == arm.word->wait_pc+4);
            check(private_word || exponent_mask || (exponent_body && i.op == VCmpGtF32) ||
                  field_group || guarded_quad || quad_write || guarded_reload || local_save || local_product || local_increment ||
                  (i.op == SBranch && arm.alternate_end) ||
                  nested_raw || nested_wait || nested_field || nested_table ||
                  pair_literal || pair_compare || private_compare || target_read || target_compare || guarded_pair || paired || scalar_arm || local_vcc || nested_vote ||
                  (i.op == SWaitcnt && (!pending || arm.waiting_pair) && guards.size() == 1) ||
                  i.op == SCbranchExecz || i.op == SCbranchVccz || i.op == SCbranchVccnz ||
                  i.op == SCbranchScc0 || i.op == SCbranchScc1 || i.op == SAndSaveexecB64 ||
                  (i.op == SMovB64 && d.kind == K::ExecLo) || d.kind == K::VectorRegister);
        }
        // Once connectivity and POS0 have been emitted, independent
        // scalar operations can feed parameters without changing exports.
        const bool parameters = phase == position && primitive_done && guards.empty();
        const bool low_exponent = parameters && vertex_vcc_exponent(i);
        const bool parameter_scalar = parameters && i.family == F::SOP2;
        // Only the first slot before the in-place select may hold a move.
        // An inline integer to a VGPR leaves SCC and both scalar arms intact.
        if (word_select_start && i.op != SCselectB32)
            check(pc == *word_select_start && parameters && i.family == F::VOP1 &&
                  i.op == VMovB32 && i.wordCount == 1 && i.sourceCount == 1 &&
                  a.kind == K::IntegerInlineConstant && d.kind == K::VectorRegister);
        // Track the two counts independently, including register reuse.
        // Primitive connectivity must be the unmodified input v0.
        switch (i.op) {
        case SNop:
            check(i.family == F::SOPP && i.wordCount == 1 && (i.rawWords[0] & ~15u) == 0xbf800000u);
            break;
        case VNop:
            check(i.family == F::VOP1 && i.wordCount == 1 && i.rawWords[0] == 0x7e000000u);
            break;
        case SInstPrefetch:
            check(phase == setup && a.value <= 31);
            break;
        case SLshl1AddU32: case SLshl2AddU32: case SLshl3AddU32: case SLshl4AddU32: {
            const bool in_place = i.op == SLshl4AddU32 && d.kind == K::VccLo &&
                                  a.kind == K::VccLo && b.kind == K::LiteralConstant;
            check(i.family == F::SOP2 && (phase == body || (parameters && in_place)));
            const unsigned shift = i.op == SLshl1AddU32 ? 1 : i.op == SLshl2AddU32 ? 2 :
                                   i.op == SLshl3AddU32 ? 3 : 4;
            const auto x = read(a), y = read(b);
            const auto shifted = emit(x + " << " + std::to_string(shift) + "u");
            const auto sum = emit(shifted + " + " + y);
            const auto index_max = vcc_index_max;
            save(physical(d), sum, scalar_result(sm,i));
            // A bounded index supplies the low six offset bits. Prove that
            // no possible shift/add reaches the width or crosses bit 63.
            if (parameters && in_place && index_max <= 3 && !(b.value & ~0x7f003fu)) {
                const unsigned width = b.value >> 16;
                vcc_field_valid = width && width + (b.value & 63u) + 16*index_max <= 64;
            }
            // Both a shift losing bits and an unsigned add carry set SCC.
            scc = "((" + x + " >> " + std::to_string(32-shift) + "u) != 0u || " +
                  sum + " < " + shifted + ")";
            break;
        }
        case SBfeU64: {
            check(i.family == F::SOP2 && (phase == body ||
                  (parameters && vcc_field_valid && i.wordCount == 1 &&
                   (d.kind == K::VccLo || d.kind == K::ScalarRegister) &&
                   a.kind == K::ScalarRegister && b.kind == K::VccLo)));
            const auto src = pair(a);
            const auto dst = physical(d);
            using E = ScalarOffset;
            const auto z = b.kind == K::IntegerInlineConstant || b.kind == K::LiteralConstant ?
                E{{{E::literal,b.value}}} : sm.value(physical(b));
            if (dst == 102) {
                // Only extend the body extraction destination, never mask pairs.
                // A retired DWORD supplies a two-bit index into four 16-bit
                // slots. The 12-bit field ends at most at bit 59.
                check(phase == body && i.wordCount == 1 && a.kind == K::ScalarRegister && b.kind == K::ScalarRegister);
                const auto& t = z.terms;
                check(t.size() == 9 && t[0].op == E::loaded && t[1].op == E::literal &&
                      t[1].value <= 30 && t[2].op == E::shr && t[3] == E::Term{E::literal,3} &&
                      t[4].op == E::bit_and && t[5] == E::Term{E::literal,4} && t[6].op == E::shl &&
                      t[7] == E::Term{E::literal,12u << 16} && t[8].op == E::add);
            } else pair(d);
            // Snapshot all three source words before an overlapping SGPR/VCC write.
            const auto low = word(src), high = word(src+1), field = read(b);
            uses_extract64 = true;
            const auto args = low + ", " + high + ", " + field;
            const auto lo = emit("vertex_extract64(" + args + ", false)");
            const auto hi = emit("vertex_extract64(" + args + ", true)");
            const auto x = sm.value(src), y = sm.value(src+1);
            save(dst, lo, E::three(E::extract_lo,x,y,z));
            save(dst+1, hi, E::three(E::extract_hi,x,y,z));
            scc = "(" + lo + " | " + hi + ") != 0u";
            break;
        }
        case SBfeU32: case SBfeI32: {
            if (phase == setup) {
                check(i.op == SBfeU32 && sgpr(a) == counts);
                if (immediate(b, 8u << 16)) assign(d, vertices);
                else {
                    check(immediate(b, (8u << 16) | 8u));
                    assign(d, primitives);
                }
                break;
            }
            check((phase == body || (parameter_scalar && i.op == SBfeU32)) &&
                  b.kind == K::LiteralConstant && !(b.value & ~0x7f001fu));
            const unsigned offset = b.value & 31, width = b.value >> 16;
            check(width && width <= 32-offset);
            auto bits = "(" + read(a) + " >> " + std::to_string(offset) + "u) & " +
                        std::to_string(~0u >> (32-width)) + "u";
            if (i.op == SBfeI32) {
                const auto sign = std::to_string(1u << (width-1)) + "u";
                bits = "((" + bits + ") ^ " + sign + ") - " + sign;
            }
            auto value = emit(bits);
            save(physical(d), value, scalar_result(sm,i));
            // POS0 preserves VCC. Keep the unsigned bound across the export
            // until overwrite() kills it. Signed fields can be negative.
            if (primitive_done && guards.empty() && i.family == F::SOP2 &&
                i.op == SBfeU32 && d.kind == K::VccLo)
                vcc_index_max = ~0u >> (32-width);
            scc = value + " != 0u";
            break;
        }
        case SAndB32: case SOrB32: case SLshlB32: case SLshrB32: {
            if (phase == setup) {
                if (i.op == SAndB32) {
                    check((immediate(b, 255) && sgpr(a) == counts) ||
                          (immediate(a, 255) && sgpr(b) == counts));
                    assign(d, vertices);
                } else if (i.op == SLshlB32) {
                    check(sgpr(a) == primitives && (b.kind == K::IntegerInlineConstant ||
                          b.kind == K::LiteralConstant) && (b.value & 31) == 12);
                    assign(d, shifted);
                } else {
                    check(i.op == SOrB32 && ((sgpr(a) == vertices && sgpr(b) == shifted) ||
                          (sgpr(b) == vertices && sgpr(a) == shifted)));
                    if (d.kind == K::M0) m0 = allocation;
                    else assign(d, allocation);
                }
                break;
            }
            const bool logic = i.op == SAndB32 || i.op == SOrB32;
            const bool shift = i.op == SLshlB32 && b.kind == K::IntegerInlineConstant &&
                               (d.kind == K::VccLo || d.kind == K::VccHi) &&
                               (a.kind == K::ScalarRegister || a.kind == K::VccLo || a.kind == K::VccHi);
            check(phase == body || (parameter_scalar && (logic || shift)));
            std::string expr;
            if (logic)
                expr = read(a) + (i.op == SAndB32 ? " & " : " | ") + read(b);
            else
                expr = read(a) + (i.op == SLshlB32 ? " << (" : " >> (") + read(b) + " & 31u)";
            auto value = emit(expr);
            save(physical(d), value, scalar_result(sm,i));
            scc = value + " != 0u";
            break;
        }
        case VAddcU32: {
            check(phase == body && guards.empty() && plain_addc(i));
            const auto carry = mask(c);
            const auto bit = add_with_carry(read(a),read(b),carry.condition,emit,
                [&](const std::string& expr) { return reg(d) = emit(expr); });
            const bool uniform = carry.uniform && a.kind != K::VectorRegister && b.kind != K::VectorRegister;
            predicate(i.destination2, {bit,uniform});
            break;
        }
        case VMadU64U32: {
            // Quotient refinement uses an unsigned wide product with a zero
            // addend. It cannot overflow 64 bits, so every active carry is false.
            check(phase == body && guards.empty() && i.family == F::VOP3 &&
                  c.kind == K::IntegerInlineConstant && immediate(c, 0) &&
                  d.kind == K::VectorRegister && d.reg < 255 && !vm.pending[d.reg+1]);
            const auto x = read(a), y = read(b);
            reg(d) = emit(x + " * " + y);
            vgpr[d.reg+1] = emit("mulhi(" + x + ", " + y + ")");
            predicate(i.destination2, {"false"});
            break;
        }
        case SSendmsg:
            check(phase == setup && m0 == allocation && immediate(a, 9));
            phase = allocated;
            break;
        case SBfmB32: {
            check(i.family == F::SOP2 && i.wordCount == 1 && i.sourceCount == 2 &&
                  (phase == body || low_exponent || (parameters && (d.kind == K::ScalarRegister || d.kind == K::VccHi))) &&
                  a.kind == K::IntegerInlineConstant && b.kind == K::IntegerInlineConstant);
            // BFM leaves SCC intact. Use the same literal for parameter data
            // and scalar address provenance, retiring no pending reads.
            // Writing either VCC word kills the predicate and preserves the other scalar word.
            auto mask = scalar_result(sm,i);
            check(mask.terms.size() == 1 && mask.terms.front().op == ScalarOffset::literal);
            const auto value = mask.terms.front().value;
            save(physical(d),std::to_string(value)+"u",std::move(mask));
            break;
        }
        case SMaxI32: case SMinU32: {
            check(phase == body && i.family == F::SOP2);
            // SCC is the strict comparison of the original words, even on aliasing.
            const auto x = read(a), y = read(b);
            scc = i.op == SMaxI32 ? "as_type<int>(" + x + ") > as_type<int>(" + y + ")" :
                                    x + " < " + y;
            save(physical(d), emit("(" + scc + ") ? " + x + " : " + y));
            break;
        }
        case SAddI32: case SMulI32: {
            check(phase == body && i.family == F::SOP2);
            if (local_increment) {
                // Only the first step after the verified product. The CMPX
                // condition and product already snapshot the old high word.
                const auto* prev = FindInstructionAtProgramCounter(program,pc-4);
                const auto high = sm.value(107);
                check(prev && prev->op == SMulI32 && guards.back().clobbers_vcc &&
                      high.terms.size() == 1 && high.terms[0].op == ScalarOffset::literal &&
                      high.terms[0].value == 0);
                // 0 + 1 cannot overflow. Only active vector consumers may
                // see 1. A skipped wave retains its incoming SCC, so discard
                // the flag at reconvergence along with both VCC words.
                save(107,"1u");
                guards.back().clobbers_scc = true;
                break;
            }
            if (local_product) {
                // Require the retired load itself, not a copied expression
                // or a new binding. VCC_HI is the unchanged CMPX operand.
                const auto src = sm.value(physical(a)), high = sm.value(107);
                check(src.terms.size() == 1 && src.terms[0].op == ScalarOffset::loaded &&
                      stage.reads.at(src.terms[0].value).prefix() &&
                      high.terms.size() == 1 && high.terms[0].op == ScalarOffset::literal);
                const auto active = "(" + guards.front().mask.condition + ") && (" +
                                    guards.back().mask.condition + ")";
                // Preserve only the pre-product scalar low word for a
                // proved two-arm empty draw. A predicate alone supplies
                // no numeric word and the high clear killed that predicate.
                counter_lo = words[106];
                counter_offset = sm.value(106);
                if (counter_lo.empty() && counter_offset.terms.size() == 1 &&
                    counter_offset.terms.front().op == ScalarOffset::loaded)
                    counter_lo = sm.read(106);
                save(106,emit("(" + active + ") ? " + sm.read(a.reg) + " * " + read(b) + " : 0u"));
                guards.back().clobbers_vcc = true;
                break;
            }
            // Use unsigned words for the low 32 bits, including signed overflow.
            const auto x = read(a), y = read(b);
            const auto value = emit(x + (i.op == SAddI32 ? " + " : " * ") + y);
            save(physical(d),value,scalar_result(sm,i));
            if (i.op == SAddI32)
                scc = "(~(" + x + " ^ " + y + ") & (" + x + " ^ " + value + ") & 0x80000000u) != 0u";
            break; // SMUL leaves SCC intact.
        }
        case SSubI32:
            if (phase == body) {
                check(i.family == F::SOP2);
                const auto x = read(a), y = read(b);
                const auto diff = emit(x + " - " + y);
                save(physical(d),diff,scalar_result(sm,i));
                scc = "((" + x + " ^ " + y + ") & (" + x + " ^ " + diff + ") & 0x80000000u) != 0u";
                break;
            }
            check(immediate(a, 64) && (phase == allocated || phase == exported ||
                  phase == position || phase == waited));
            if (sgpr(b) == primitives && !primitive_done) assign(d, prim_shift);
            else {
                check(sgpr(b) == vertices && result.empty());
                assign(d, vertex_shift);
            }
            break;
        case SGetpcB64: {
            check(phase == body && i.family == F::SOP1 && i.wordCount == 1 && !i.sourceCount);
            const auto dst = pair(d);
            check(dst < 106 && (i.rawWords[0] & 0xff80ffffu) == 0xbe801f00u);
            const auto next = program_pc(state.base,program,pc,
                                         state.fixture.empty() ? state.memory : state.fixture,"vertex");
            save(dst, std::to_string(uint32_t(next.address)) + "u");
            save(dst+1, std::to_string(next.address >> 32) + "u");
            if (state.fixture.empty()) {
                sm.program_pair(dst,next);
                relocation = {next,dst,pc+4};
            }
            break;
        }
        case SAddU32: case SAddcU32: {
            check(phase == body && i.family == F::SOP2);
            const auto x = read(a), y = read(b);
            const auto sum = emit(x + " + " + y);
            auto carry = "(" + sum + " < " + x + ")";
            auto value = sum;
            if (i.op == SAddcU32) {
                check(!scc.empty());
                value = emit(sum + " + uint(" + scc + ")");
                carry += " || (" + value + " < " + sum + ")";
            }
            save(physical(d), value);
            if (relocation.match(i) && i.op == SAddcU32)
                sm.program_pair(relocation.reg,relocation.pointer);
            scc = carry;
            break;
        }
        case SLshrB64: case SLshlB64: {
            if (i.op == SLshrB64 && d.kind == K::ExecLo) {
                // Whichever stream goes second requires an export wait. Never
                // reuse a shift belonging to the stream that already finished.
                check(a.kind == K::IntegerInlineConstant &&
                      immediate(a, ~0u) && (phase == allocated || phase == waited));
                if (sgpr(b) == prim_shift && !primitive_done) phase = prim_mask;
                else {
                    check(sgpr(b) == vertex_shift && result.empty());
                    phase = body;
                }
                break;
            }
            check(phase == body && i.family == F::SOP2 &&
                  (b.kind == K::IntegerInlineConstant || b.kind == K::LiteralConstant));
            const unsigned src = pair(a), dst = pair(d), shift = b.value & 63;
            // Read both words before an overlapping write. Mirror the word
            // roles for right shifts and never shift a Metal uint by 32.
            auto lo = word(src), hi = word(src+1);
            const bool left = i.op == SLshlB64;
            auto& from = left ? lo : hi;
            auto& to = left ? hi : lo;
            const char* op = left ? " << " : " >> ";
            if (shift >= 32) {
                to = emit(from + op + std::to_string(shift-32) + "u");
                from = "0u";
            } else if (shift) {
                to = emit("(" + to + op + std::to_string(shift) + "u) | (" +
                          from + (left ? " >> " : " << ") + std::to_string(32-shift) + "u)");
                from = emit(from + op + std::to_string(shift) + "u");
            }
            save(dst, lo);
            save(dst+1, hi);
            scc = "(" + lo + " | " + hi + ") != 0u";
            break;
        }
        case SMovB32: case SMovkI32:
            if (phase == setup) {
                check(i.op == SMovB32 && sgpr(a) != unknown);
                if (d.kind == K::M0) {
                    check(sgpr(a) == allocation);
                    m0 = allocation;
                } else assign(d, sgpr(a));
                break;
            }
            check(phase == body && ((i.op == SMovB32 && i.family == F::SOP1) ||
                  (i.op == SMovkI32 && i.family == F::SOPK && a.kind == K::IntegerInlineConstant)));
            if (d.kind == K::M0) {
                check(guards.empty() && i.op == SMovB32);
                relative.set(i,sm,read,check);
                break;
            }
            // SOPK immediates are already sign-extended by the decoder.
            save(physical(d), read(a), scalar_result(sm,i));
            break;
        case SMinI32: {
            check(phase == body && i.family == F::SOP2 && i.wordCount == 1 &&
                  d.kind == K::VccLo && a.kind == K::ScalarRegister &&
                  (b.kind == K::VccLo || b.kind == K::VccHi));
            // Capture both scalar words before replacing VCC_LO. A lane
            // predicate supplies neither word. Ties select src1 and clear SCC.
            const auto x = read(a), y = read(b);
            scc = Compare::integer(SCmpLtI32,x,y);
            save(physical(d),emit("(" + scc + ") ? " + x + " : " + y));
            break;
        }
        case SCmpEqU32: case SCmpLgU32: case SCmpGtU32:
            if (parameters && i.op == SCmpEqU32 && i.wordCount == 1 &&
                a.kind == K::ScalarRegister && b.kind == K::IntegerInlineConstant && !b.value)
                word_select_start = pc + 4;
            check(i.family == F::SOPC && (phase == body || word_select_start ||
                  (parameters && i.op == SCmpEqU32 && a.kind == K::IntegerInlineConstant &&
                   b.kind == K::VccLo)));
            if (guards.empty() && i.op == SCmpGtU32) wide_compare = &i;
            comparison = scalar_result(sm,i);
            descriptor_select_pc = 0;
            if (comparison) {
                const auto ops = std::span(program.instructions).subspan(&i - program.instructions.data());
                if (!spills.empty()) descriptor_select_pc = spill_descriptor_select(ops);
                if (!descriptor_select_pc && guards.empty() && phase == body)
                    descriptor_select_pc = scheduled_descriptor_select(ops,pending);
            }
            check(!word_select_start || comparison);
            scc = Compare::integer(i.op,read(a),read(b));
            if (i.op == SCmpGtU32 && guards.empty() && state.linked_pairs())
                count_arm.capture(i,sm,stage.reads,unconditional_reads,words);
            if (i.op == SCmpGtU32 && guards.empty() && !pending && vm.issued == vm.retired)
                count_compare_pc = pc;
            if (!guards.empty() && guards.back().word && pc == guards.back().word->wait_pc+4) {
                save(106,{});
                guards.back().clobbers_scc = true;
                guards.back().word.reset();
            }
            break;
        case SCselectB32: {
            check(!scc.empty() && (phase == body ||
                  (word_select_start && parameter_scalar && i.wordCount == 1 &&
                   d.kind == K::ScalarRegister && a.kind == K::ScalarRegister &&
                   d.reg == a.reg && b.kind == K::VccLo)));
            auto offset = scalar_result(sm,i,comparison);
            check(!word_select_start || offset);
            save(physical(d), emit("(" + scc + ") ? " + read(a) + " : " + read(b)),std::move(offset));
            word_select_start.reset();
            break;
        }
        case SCselectB64: {
            // EXEC is true for this invocation. Do not expose a lane-local
            // predicate as a scalar word or as a resource descriptor.
            check(!scc.empty() && (phase == body ||
                  (parameter_scalar && i.wordCount == 1 &&
                   (d.kind == K::ScalarRegister || d.kind == K::VccLo) &&
                   a.kind == K::ExecLo && b.kind == K::IntegerInlineConstant && !b.value &&
                   comparison && comparison.terms.back().op == ScalarOffset::equal)));
            // Read the proven lane mask before either destination word is
            // killed. Only inline integer zero supplies the other pair.
            const bool from_pair = a.kind == K::ScalarRegister;
            if (from_pair)
                check(guards.empty() && i.family == F::SOP2 && i.wordCount == 1 &&
                      b.kind == K::IntegerInlineConstant && b.value == 0);
            const auto source = from_pair ? mask(a) : vertex_exec;
            const bool positive = from_pair || (a.kind == K::ExecLo && immediate(b, 0));
            check(positive || (immediate(a, 0) && b.kind == K::ExecLo));
            const auto& terms = comparison.terms;
            if (terms.size() == 3 && terms[0].op == ScalarOffset::literal &&
                terms[1].op == ScalarOffset::literal) {
                const bool active = bool(comparison.resolve({},{})) == positive;
                predicate(d, active ? source : empty_exec);
            } else if (from_pair) {
                predicate(d, {"(" + scc + ") && (" + source.condition + ")",source.uniform});
            } else if (positive)
                predicate(d, {scc,true,Extent::unknown,false,comparison});
            else predicate(d, {"!(" + scc + ")",true});
            break;
        }
        case SOrB64: case SAndB64: case SAndn2B64: {
            check(phase == body && i.family == F::SOP2);
            if (&i == exhaust) {
                // The checked compare retained the whole remaining set.
                // remaining & ~EXEC is empty, so SCC1 cannot branch. No
                // vector instruction runs before the original EXEC restore.
                predicate(d,empty_exec);
                scc = "false";
                skip_until = pc+12;
                break;
            }
            const auto x = a.kind == K::ExecLo ? vertex_exec : mask(a);
            const auto y = b.kind == K::ExecLo ? vertex_exec : mask(b);
            const auto op = i.op == SOrB64 ? ") || (" : i.op == SAndB64 ? ") && (" : ") && !(";
            const auto bit = "mask" + std::to_string(pc);
            msl += "    bool " + bit + " = (" + x.condition + op + y.condition + ");\n";
            predicate(d, {bit,x.uniform && y.uniform});
            scc = x.uniform && y.uniform ? bit : "";
            break;
        }
        case SMovB64:
            check(phase == body && i.family == F::SOP1);
            if (local_save) {
                const auto saved = pair(d);
                const auto* cmp = FindInstructionAtProgramCounter(program,pc+4);
                check(i.wordCount == 1 && i.rawWords[0] == (0xbe80047eu | (saved << 16)) &&
                      cmp && cmp->op == VCmpxLtI32 && cmp->wordCount == 1 &&
                      cmp->unsupportedReason.empty() && !cmp->clampResult);
                const auto target = comparison_arm(program,*cmp,saved,check);
                check(target < guards.back().target);
                // Keep the restore identity only. Kill both incoming words
                // (including descriptor provenance) and reject pending aliases.
                predicate(d,{});
                const auto bit = exec_comparison(*cmp,read,compare_float,check);
                guards.push_back({{bit},target,saved,vgpr});
                guards.back().local_exec = true;
                skip_until = pc+12; // adjacent CMPX and its verified EXECZ
            } else if (d.kind == K::ExecLo) {
                if (guards.empty()) check(mask(a).extent == Extent::full);
                else {
                    check(pair(a) == guards.back().restore);
                    join();
                }
            } else {
                auto source = a.kind == K::ExecLo ? vertex_exec : mask(a);
                if (d.kind != K::VccLo || a.kind != K::ScalarRegister || i.wordCount != 1 ||
                    i.rawWords[0] != (0xbeea0400u | a.reg)) source.neq_read = -1;
                source.saved_exec = guards.empty() && a.kind == K::ExecLo;
                predicate(d,source);
            }
            break;
        case VCmpxLtI32: case VCmpxEqU32: {
            check(phase == body && guards.empty() && pc >= 4 &&
                  (i.op != VCmpxEqU32 || a.kind == K::ScalarRegister));
            if (lane_index && pc == lane_pc+4 && i.op == VCmpxEqU32) {
                // The proven scalar and its unchanged VGPR agree on every
                // live lane. Keep EXEC unchanged only for this exact loop.
                const auto ops = std::span(program.instructions).subspan(&i - program.instructions.data());
                check(ops.size() >= 8 && d.kind == K::ExecLo);
                for (const auto& op : ops.first(8))
                    check(op.wordCount == 1 && op.unsupportedReason.empty());
                const auto& first = ops[2];
                const auto& second = ops[3];
                const auto& remove = ops[4];
                const auto& retry = ops[6];
                const auto& restore = ops[7];
                check(second.op == VMovrelsB32 && *lane_index < 256 &&
                      first.destination.reg != second.source0.reg + *lane_index &&
                      first.destination.reg != second.destination.reg);
                check(remove.op == SAndn2B64 && remove.destination.kind == K::ScalarRegister &&
                      remove.source0.kind == K::ScalarRegister &&
                      remove.source0.reg == remove.destination.reg && remove.source1.kind == K::ExecLo &&
                      mask(remove.source0).saved_exec);
                check(ops[5].op == SMovB64 && ops[5].rawWords[0] == (0xbefe0400u | remove.destination.reg) &&
                      retry.op == SCbranchScc1 && retry.branchTarget == lane_pc &&
                      restore.op == SMovB64 && restore.destination.kind == K::ExecLo &&
                      restore.source0.kind == K::ScalarRegister &&
                      restore.source0.reg != remove.destination.reg && mask(restore.source0).saved_exec);
                exhaust = &remove;
                break;
            }
            // Require a fresh full-entry EXEC copy. An arbitrary predicate
            // or a nested snapshot cannot establish this restore.
            const auto* copy = FindInstructionAtProgramCounter(program,pc-4);
            check(copy && copy->op == SMovB64 && copy->source0.kind == K::ExecLo &&
                  copy->destination.kind == K::ScalarRegister &&
                  mask(copy->destination).extent == Extent::full);
            const auto saved = pair(copy->destination);
            const auto target = comparison_arm(program,i,saved,check);
            const auto bit = exec_comparison(i,read,compare_float,check);
            guards.push_back({{bit},target,saved,vgpr});
            skip_until = pc+8; // checked EXECZ, SCC and VCC unchanged
            break;
        }
        case SAndn1SaveexecB64: case SAndSaveexecB64: {
            check(phase == body && i.family == F::SOP1 && guards.size() < 32);
            const auto saved = pair(d);
            for (const auto& g : guards) check(saved != g.restore);
            auto active = a.kind == K::ExecLo ? vertex_exec :
                a.kind == K::IntegerInlineConstant && !a.value ? empty_exec : mask(a);
            const bool inverted = i.op == SAndn1SaveexecB64;
            if (inverted) {
                const auto* branch = FindInstructionAtProgramCounter(program,pc+4);
                check(guards.empty() && d.kind == K::ScalarRegister && a.kind == K::ScalarRegister &&
                      i.wordCount == 1 && i.sourceCount == 1 && i.dataDwordCount == 2 &&
                      branch && branch->op == SCbranchExecz && branch->wordCount == 1);
                // Snapshot the source before writing old EXEC, even for an
                // in-place save. Negate only the source among incoming lanes.
                active = active.extent == Extent::full ? empty_exec :
                         active.extent == Extent::empty ? vertex_exec :
                         LaneMask{"!(" + active.condition + ")",active.uniform};
            }
            // A nested snapshot cannot be reused as a full-wave predicate.
            predicate(d, guards.empty() ? vertex_exec : LaneMask{});
            guards.push_back({active,0,saved,vgpr});
            guards.back().inverted_save = inverted;
            // SCC is a nonempty-wave vote. Only a uniform predicate
            // determines it for every invocation in this top-level arm.
            scc = inverted && active.uniform ? active.condition : "";
            break;
        }
        case SCbranchExecz: {
            check(!guards.empty() && !guards.back().target);
            forward(i.branchTarget);
            check(guards.back().restore != no_restore);
            const auto* target = FindInstructionAtProgramCounter(program,i.branchTarget);
            if (target->op == SAndn2B64) {
                check(!partition && !pending && vm.issued == vm.retired && !required_prefix &&
                      !joined_restore && (guards.size() == 1 || (guards.size() == 2 &&
                      guards.front().restore == no_restore && guards.front().target)));
                partition = VertexExecPair::prove(program,i,guards.back().restore,check);
                if (guards.size() == 2) check(partition->restore < guards.front().target);
                guards.back().target = i.branchTarget;
                if (guards.back().mask.extent == Extent::empty) skip_until = i.branchTarget;
                break;
            }
            const auto end = exec_restore_pc(program,i.branchTarget,guards.back().restore,check);
            if (end != i.branchTarget) {
                for (const auto& g : guards) check(!g.target || end < g.target);
                guards.back().restore_pc = end;
            }
            guards.back().target = i.branchTarget;
            // Only the branch skips scalar effects. The target and exact
            // restore have already been checked, including common suffixes.
            if (guards.back().mask.extent == Extent::empty) skip_until = i.branchTarget;
            break;
        }
        case SBranch: {
            check(!selected_word);
            if (count_xy.jump) {
                check(guards.empty() && !partition && !pending && !required_prefix &&
                      vm.issued == vm.retired && count_xy.finish(i,skip_until));
                break;
            }
            check(!guards.empty() && i.family == F::SOPP && i.wordCount == 1);
            auto& g = guards.back();
            check(g.alternate_end && pc+4 == g.target && i.branchTarget == g.alternate_end);
            vm.alternate(guards.size(),check);
            if (g.nested_pair) {
                // The skipped load must leave the payload[2] vote intact.
                const unsigned base = guards.front().target_read.data;
                save(base,{});
                save(base+1,{}); // Discard the extracted field before restoring the pair.
                masks[base] = *g.nested_pair;
                g.nested_pair.reset();
                if (g.upper_vote) {
                    save(base+2,{});
                    save(base+3,{});
                    masks[base+2] = *g.upper_vote;
                    g.upper_vote.reset();
                }
                // Discard the private mask or its four-word replacement on bypass.
                if (g.field_step >= VertexVccRead::FieldStep::selected) {
                    const unsigned count = g.field_step == VertexVccRead::FieldStep::descriptor_read ? 4 : 2;
                    for (unsigned n = 0; n < count; ++n) save(n,{});
                }
            }
            // Restart from the incoming definitions. The ordinary join
            // now selects the alternate against the completed first arm.
            vgpr.swap(g.before);
            if (g.fields) {
                check(!pending);
                g.fields->discard(save);
            }
            if (g.paired) {
                check(!pending);
                g.paired->discard(save);
            }
            if (g.clobbers_scc) scc.clear();
            if (g.clobbers_vcc) {
                save(106, {});
                save(107, {});
                masks[106] = g.mask;
            }
            if (guards.size() == 1 && g.mask.gt_word >= 0 && !pending && !required_prefix)
                g.target_read = vertex_vcc_alternate(program,g.target,g.mask.gt_word,stage.reads);
            g.mask = {"!(" + g.mask.condition + ")",true};
            g.alternate_start = g.target;
            g.target = g.alternate_end;
            g.alternate_end = 0;
            break;
        }
        case SCbranchVccz: case SCbranchVccnz: case SCbranchScc0: case SCbranchScc1: {
            check(phase == body && i.family == F::SOPP && guards.size() < 32);
            forward(i.branchTarget);
            const bool vcc = i.op == SCbranchVccz || i.op == SCbranchVccnz;
            check(!vcc || masks[106].uniform);
            auto bit = vcc ? masks[106].condition : scc;
            check(!bit.empty());
            // Resolve an existing arm before considering any new specialization.
            check(!count_xy.jump);
            const bool linked_count = i.op == SCbranchScc0 && guards.empty() && state.linked_pairs() &&
                                      !partition && !pending && !required_prefix;
            if (selected_word) {
                check(linked_count && vm.issued == vm.retired);
                if (!selected_word->decide(pc,sm,stage.reads,state)) skip_until = i.branchTarget;
                selected_word.reset();
                break;
            }
            // Only XY can prove a common outstanding XYZW at this branch.
            if (linked_count && count_xy.select(program,i,count_arm,sm,vm,stage.reads,state,skip_until))
                break;
            if (linked_count && vm.issued == vm.retired) {
                if (auto shape = VertexSccWordShape::match(program,i,count_arm,sm,stage.reads)) {
                    if (count_arm.decide(stage.reads,state)) selected_word = *shape;
                    else skip_until = i.branchTarget;
                    break;
                }
                if (auto active = count_arm.select(program.instructions,i,sm,stage.reads,
                                                   unconditional_reads,state)) {
                    if (!*active) skip_until = i.branchTarget;
                    break;
                }
            }
            if (i.op == SCbranchVccz && guards.empty() && !pending && !partition &&
                !required_prefix) {
                if (auto active = VertexEntryVotePair{program}.vote(i,masks[106].gt_word,sm,
                        stage.reads,unconditional_reads,state)) {
                    if (!*active) skip_until = i.branchTarget;
                    break;
                }
            }
            // With full EXEC the verified comparison sets every active bit
            // or none. Lower just the executed path, including its waits.
            if (i.op == SCbranchVccnz && guards.empty() && vcc_zero) {
                if (!*vcc_zero) skip_until = i.branchTarget;
                break;
            }
            if (i.op == SCbranchVccnz || i.op == SCbranchScc1) bit = "!(" + bit + ")";
            auto end = i.op == SCbranchVccz ? vcc_forward_join(program,i,check) : 0;
            std::optional<VertexVccArms> arms;
            if (i.op == SCbranchVccz && guards.empty() && masks[106].neq_read >= 0 &&
                !pending && !required_prefix && !partition) {
                arms = VertexVccArms::prove(program,i,masks[106].neq_read,sm,check);
                if (arms) end = arms->join;
            }
            if (end) {
                forward(end);
                for (const auto& g : guards)
                    check(g.restore == no_restore && g.target == end && g.mask.uniform);
            }
            guards.push_back({end ? masks[106] : LaneMask{bit},i.branchTarget,no_restore,vgpr});
            guards.back().alternate_end = end;
            if (end && direct_neq && guards.size() == 1 && !pending && !required_prefix &&
                !partition && vm.issued == vm.retired)
                guards.back().fields = VertexVccFields::prove(program,pc+4,i.branchTarget,end,
                    *direct_neq,stage.reads.at(*direct_neq),sm);
            guards.back().paired = std::move(arms);
            break;
        }
        case VCmpEqU32: case VCmpNeU32: case VCmpGtU32: case VCmpGeU32: case VCmpLtU32: case VCmpLeU32:
        case VCmpNltF32: case VCmpNeqF32: case VCmpGeF32: case VCmpLeF32: case VCmpLtF32: case VCmpGtF32: {
            check((phase == body || (phase == position && primitive_done)) && i.family == F::VOPC);
            if (i.op == VCmpNltF32) {
                // SDWA DWORD VGPR versus inline +0, implicit lane VCC.
                // Condition 14 includes unordered as well as equal and greater.
                check(phase == body && i.opcodeId == 14 && i.sourceCount == 2 && i.wordCount == 2 &&
                      i.rawWords[0] == 0x7c1d00f9u && (i.rawWords[1] & 0xffffff00u) == 0x86060000u &&
                      a.kind == K::VectorRegister && b.kind == K::IntegerInlineConstant &&
                      b.value == 0 && d.kind == K::VccLo);
            } else if (i.op == VCmpNeqF32) {
                check(i.wordCount == 2 && (i.rawWords[0] & 511) == 249 && i.opcodeId == 13 &&
                      a.kind == K::IntegerInlineConstant);
                // Both destinations accept the same DWORD sources. Read VCC_LO
                // as a word before predicate() publishes either destination pair.
                check(i.sourceCount == 2 && (b.kind == K::ScalarRegister ||
                      (immediate(a,0) && b.kind == K::VccLo)));
                const auto mod = i.rawWords[1];
                if (mod & 0x8000u) {
                    // Explicit nonzero SGPR pair. Validate both words in predicate().
                    check((mod & 0xffff00ffu) == 0x86860080u && d.kind == K::ScalarRegister &&
                          d.reg != 0);
                } else {
                    check((mod & 0xffffff00u) == 0x86860000u && d.kind == K::VccLo);
                }
            } else if (abs_lt) {
                // Snapshot the scalar DWORD (possibly VCC_LO) with read(b)
                // before predicate() replaces both implicit VCC words.
                check(i.opcodeId == 1 && i.sourceCount == 2 && i.wordCount == 2 &&
                      (i.rawWords[0] & 0xfffe01ffu) == 0x7c0200f9u &&
                      (i.rawWords[1] & 0xffffff00u) == 0x86260000u &&
                      a.kind == K::VectorRegister && d.kind == K::VccLo &&
                      (b.kind == K::ScalarRegister || b.kind == K::VccLo));
            } else if (abs_gt) {
                // Only the explicit pair form accepts a scalar threshold.
                // read(b) snapshots the DWORD before predicate() replaces both words.
                check(i.opcodeId == 4 && i.sourceCount == 2 && i.wordCount == 2 &&
                      (i.rawWords[0] & 511) == 249);
                const bool zero = b.kind == K::IntegerInlineConstant && immediate(b,0);
                const auto mod = i.rawWords[1];
                if (mod & 0x8000u) {
                    check((mod & 0xffff0000u) == 0x86260000u && a.kind == K::VectorRegister &&
                          d.kind == K::ScalarRegister && (zero || b.kind == K::ScalarRegister));
                } else {
                    check(zero && d.kind == K::VccLo &&
                          (((mod & 0xffffff00u) == 0x86260000u && a.kind == K::VectorRegister) ||
                           ((mod & 0xffffff00u) == 0x86a60000u && a.kind == K::ScalarRegister)));
                }
            } else if ((i.rawWords[0] & 511) == 249) {
                const auto mod = i.rawWords[1];
                check((mod & 0x7f7f0000u) == 0x06060000u &&
                      ((mod & 0x8000u) || !(mod & 0x7f00u)));
            }
            const bool uniform = a.kind != K::VectorRegister && b.kind != K::VectorRegister;
            const bool floating = i.opcodeId < 16;
            compare_float |= floating;
            const auto condition = floating ?
                "rdna_compare(" + fp_source_bits(a,read(a)) + ", " + read(b) + ", " +
                    std::to_string(i.opcodeId) + "u)" :
                Compare::integer(i.op,read(a),read(b));
            // Prove a result for every possible vertex, independently of
            // lane grouping. Keep normal operand validation above, even
            // for identities. Exclude floats (NaNs) and extended forms.
            LaneMask result{condition,uniform};
            if (!floating && guards.empty() && i.wordCount == 1 && b.kind == K::VectorRegister) {
                if (a.kind == K::VectorRegister && a.reg == b.reg)
                    result = (i.op == VCmpEqU32 || i.op == VCmpLeU32 || i.op == VCmpGeU32)
                        ? vertex_exec : empty_exec;
                else if ((immediate(a,0) && i.op == VCmpLeU32) ||
                         (immediate(a,~0u) && i.op == VCmpGeU32))
                    result = vertex_exec;
                else if ((immediate(a,0) && i.op == VCmpGtU32) ||
                         (immediate(a,~0u) && i.op == VCmpLtU32))
                    result = empty_exec;
            }
            if (guards.empty() && i.op == VCmpNeqF32 && d.kind == K::ScalarRegister &&
                b.kind == K::ScalarRegister && immediate(a,0)) result.neq_read = vertex_neq_read(sm,stage.reads,b.reg);
            if (guards.empty() && uniform) result.gt_word = vertex_gt_word(i,sm);
            // Capture the retired DWORD before the compare replaces VCC.
            std::optional<unsigned> control;
            if (guards.empty() && i.op == VCmpNeqF32 && d.kind == K::VccLo &&
                b.kind == K::VccLo && immediate(a,0) && words[106].empty()) {
                const auto x = sm.value(106);
                if (x.terms.size() == 1 && x.terms[0].op == ScalarOffset::loaded &&
                    !x.terms[0].word && stage.reads.at(x.terms[0].value).zero_f32_source())
                    control = x.terms[0].value;
            }
            predicate(d, result);
            if (control) direct_neq = control;
            // Snapshot the comparison now. Its SGPR may be reused before
            // the branch. Only a direct, retired buffer DWORD qualifies.
            if (i.op == VCmpNeqF32 && d.kind == K::VccLo && b.kind == K::ScalarRegister &&
                immediate(a,0) && guards.empty() &&
                !state.memory.empty() && words[b.reg].empty() && !sm.direct(b.reg,1)) {
                const auto src = sm.value(b.reg);
                if (src.terms.size() == 1 && src.terms.front().op == ScalarOffset::loaded &&
                    stage.reads.at(src.terms.front().value).zero_f32_source())
                    vcc_zero = sm.specialize_zero_f32(b.reg,stage.reads,state.users,state.memory);
            }
            break;
        }
        case VWritelaneB32: case VReadlaneB32: {
            // Match ReadLaneEliminator::searchChain. These immediate selectors
            // are identical modulo 32 and 64. Forward the stored scalar itself,
            // without reading a physical lane or inferring wave activity.
            check(phase == body && primitive_done && guards.empty() && i.family == F::VOP3 &&
                  i.wordCount == 2 && !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 18) &&
                  b.kind == K::IntegerInlineConstant && b.value < 32);
            const bool write = i.op == VWritelaneB32;
            const auto& slot = write ? d : a;
            const auto& scalar_arg = write ? a : d;
            check(scalar_arg.kind == K::ScalarRegister && scalar_arg.reg < 106 &&
                  (i.rawWords[0] & 255u) == d.reg && reg(slot).empty());
            if (write) {
                check((spills.empty() || scratch == slot.reg) && !spills.contains(b.value));
                scratch = slot.reg;
                // Only completed scalar loads. Snapshot both representations
                // before any reuse of the source SGPR or its descriptor.
                spills.emplace(b.value,Spill{sm.read(a.reg),sm.value(a.reg)});
            } else {
                const auto saved = spills.find(b.value);
                check(slot.reg == scratch && saved != spills.end());
                save(d.reg,saved->second.word,saved->second.offset);
                spills.erase(saved);
            }
            break;
        }
        case VMovrelsB32: {
            check(phase == body);
            const auto value = relative.select(i,[&](unsigned n) {
                check(!vm.pending[n] && !vgpr[n].empty());
                return vgpr[n];
            },check);
            reg(d) = emit(value);
            break;
        }
        case VReadfirstlaneB32: {
            check(phase == body && guards.empty() && i.family == F::VOP1 && i.wordCount == 1 &&
                  a.kind == K::VectorRegister && d.kind == K::ScalarRegister);
            const auto x = read(a);
            if (lane_index && pc == lane_pc) {
                save(physical(d),x,{{{ScalarOffset::literal,*lane_index}}});
                break;
            }
            if (!broadcasts.contains(x)) unsupported("primitive first active lane requires a uniform source");
            save(physical(d),x);
            break;
        }
        case SLoadDword: case SLoadDwordx2: case SLoadDwordx4:
        case SLoadDwordx8: case SLoadDwordx16:
        case SBufferLoadDword: case SBufferLoadDwordx2: case SBufferLoadDwordx4:
        case SBufferLoadDwordx8: case SBufferLoadDwordx16: {
            check(phase == body || (phase == position && primitive_done));
            if (!guards.empty() && guards.back().word && i.op == SBufferLoadDword) {
                // Leave both halves unreadable until the exact drain.
                save(106,{});
                save(107,{});
                guards.back().clobbers_vcc = true;
                break;
            }
            if (guarded_quad) {
                auto& arm = guards.back();
                if (arm.quad) {
                    auto& q = *arm.quad;
                    const unsigned dst = d.reg, offset = i.memoryOffset;
                    check(arm.inverted_save && phase == body && i.family == F::SMEM &&
                          i.opcodeId == 10 && i.wordCount == 2 && i.dataDwordCount == 4 &&
                          a.kind == K::ScalarRegister && a.reg == q.dst && b.kind == K::Null &&
                          d.kind == K::ScalarRegister && !(dst % 4) && dst <= 100 &&
                          i.rawWords[0] == (0xf4280000u | dst << 6 | q.dst >> 1) &&
                          (i.rawWords[1] & 0xfff00003u) == 0xfa000000u &&
                          offset == (i.rawWords[1] & 0xfffffu));
                    for (unsigned reg : {q.dst,q.base,arm.restore,*q.literal_dst,*q.inline_dst,
                                         *q.movk_dst,*q.bfm_dst})
                        check(reg < dst || reg >= dst+4);
                    for (unsigned j = 0; j < 4; j += 2)
                        check(masks[dst+j].condition.empty());
                    // Indirect bindings are exact subspans. The mandatory
                    // descriptor alone supplies no bytes of its child.
                    for (unsigned n : unconditional_reads) {
                        const auto& r = stage.reads[n];
                        if (r.raw || r.parent != int(q.descriptor_read) || r.parent_word || r.soffset ||
                            r.program || r.offset > offset || r.bytes < 16 ||
                            offset-r.offset > r.bytes-16) continue;
                        q.payload_dst = dst;
                        q.slot = r.slot;
                        q.first_word = (offset-r.offset)/4;
                        q.waiting = true;
                        break;
                    }
                    if (!q.payload_dst)
                        unsupported("inverted scalar x4 requires unconditional 16-byte payload coverage");
                    for (unsigned j = 0; j < 4; ++j) save(dst+j,{});
                    break;
                }
                // Raw slots start at the exact requested subspan. Buffer
                // slots start at the beginning of the covered prefix.
                const bool raw = i.op == SLoadDwordx4;
                const unsigned width = raw ? 2 : 4;
                const unsigned dst = d.reg, base = a.reg;
                check(phase == body && (raw || arm.mask.extent == Extent::unknown) &&
                      a.kind == K::ScalarRegister && sm.direct(base,width) && !(base % width) &&
                      d.kind == K::ScalarRegister && !(dst & 3) && dst <= 100 &&
                      (dst+4 <= arm.restore || arm.restore+2 <= dst) &&
                      (dst+4 <= base || base+width <= dst) &&
                      i.wordCount == 2 && i.dataDwordCount == 4 &&
                      i.rawWords[0] == ((raw ? 0xf4080000u : 0xf4280000u) | dst << 6 | base >> 1) &&
                      (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
                const unsigned offset = i.memoryOffset;
                check(offset == (i.rawWords[1] & 0xfffffu) && i.family == F::SMEM &&
                      i.opcodeId == (raw ? 2 : 10) && b.kind == K::Null);
                for (unsigned n : unconditional_reads) {
                    const auto& r = stage.reads[n];
                    if (r.sgpr != base-8) continue;
                    if (raw ? VertexJoinDescriptor::exact(r,base-8,offset)
                            : r.prefix() && r.offset+r.bytes >= offset+16) {
                        arm.quad = GuardedQuad{dst,r.slot,raw ? 0 : offset/4,base,n};
                        break;
                    }
                }
                if (!arm.quad)
                    unsupported(raw ? "inverted save requires an unconditional raw x4 at the same offset"
                                    : "guarded scalar x4 requires a covering unconditional buffer prefix");
                // Invalidate even the old values before any vector consumer.
                for (unsigned j = 0; j < 4; ++j) save(dst+j,{});
                break;
            }
            if (guarded_reload) {
                auto& arm = guards.back();
                if (arm.reload) {
                    if (arm.reload->descriptor == VertexJoinDescriptor::deferred) {
                        if (!state.linked_pairs())
                            unsupported("guarded VCC payload requires unconditional x2 coverage");
                        joined_pair.issue(i,*arm.reload,guards,joined_descriptor,check);
                    } else arm.reload->load_pair(i,stage.reads,unconditional_reads,state,guards,check);
                    arm.clobbers_vcc = true;
                    save(106,{});
                    save(107,{});
                } else {
                    arm.reload = joined_descriptor.begin(program,i,guards,sm,stage.reads,
                                                         unconditional_reads,check);
                    for (unsigned j = 0; j < 4; ++j) save(arm.reload->dst+j,{});
                }
                break;
            }
            if (guarded_pair) {
                if (pending)
                    check(VertexEntryVotePair{program}.exec(
                        i,guards.back().restore,guards.back().target,sm,vm,stage.reads,unconditional_reads));
                check(!required_prefix &&
                      a.kind == K::ScalarRegister && sm.direct(a.reg,4) &&
                      i.wordCount == 2 && i.rawWords[0] == (0xf4241a80u | (a.reg >> 1)) &&
                      (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
                const auto prior = std::ranges::find_if(stage.reads,[&](const Read& r) {
                    return r.prefix() && r.sgpr == a.reg-8;
                });
                unsigned slot;
                if (stage.reads.empty() && !guards.back().scc_pair) {
                    auto& arm = guards.back();
                    check(vm.issued == vm.retired && !arm.literal_pair);
                    arm.literal_pair = VertexExecLiteralPair::prove(program,i,arm.restore,arm.target,check);
                    // The first direct prefix takes its user slot. Keep the
                    // normal obligation until the unconditional issue verifies it.
                    slot = a.reg-8;
                } else {
                    check(prior != stage.reads.end() && (!guards.back().scc_pair ||
                          prior->slot == guards.back().scc_pair->slot));
                    slot = prior->slot;
                }
                required_prefix = Prefix{slot,unsigned(i.memoryOffset)+8,pc};
                // No new request on the EXECZ bypass. Keep both halves
                // undefined until the arm's own LGKM drain, then kill at join.
                save(106,{});
                save(107,{});
                guards.back().waiting_pair = guards.back().clobbers_vcc = true;
                break;
            }
            if (partition && partition->loading.any()) {
                // A bypass must add neither a binding nor a byte to its
                // required span. Validate using SMEM's ordinary scoreboard.
                check(a.kind == K::ScalarRegister && sm.direct(a.reg,4) &&
                      (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
                auto reads = stage.reads;
                std::string args;
                scalar_load(sm,reads,args,i,physical(d));
                const auto& request = reads.back();
                check(request.prefix() && std::ranges::any_of(stage.reads,[&](const Read& prior) {
                    return prior.prefix() && prior.slot == request.slot && prior.sgpr == request.sgpr &&
                           prior.offset+prior.bytes >= request.offset+request.bytes;
                }));
                for (unsigned j = 0; j < i.dataDwordCount; ++j) overwrite(physical(d)+j);
                pending = true;
                break;
            }
            if (!guards.empty() && guards.back().fields) {
                auto& arm = guards.back();
                check(arm.fields->accepts(pc));
                arm.fields->issue(sm,stage.reads,params_msl,i,physical(d));
                arm.clobbers_vcc |= d.kind == K::VccLo;
                for (unsigned j = 0; j < i.dataDwordCount; ++j) overwrite(physical(d)+j);
                pending = true;
                break;
            }
            try {
                scalar_load(sm,stage.reads,params_msl,i,physical(d),pair_tables && guards.empty());
            } catch (const ScalarMemory::SlotLimit&) {
                // Retry only an unconditional, immediate x4 through a retired
                // four-word descriptor loaded from a direct pointer.
                if (pair_tables || !guards.empty() || i.op != SBufferLoadDwordx4 ||
                    a.kind != K::ScalarRegister || (i.rawWords[1] & 0xfff00003u) != 0xfa000000u)
                    throw;
                const auto ref = sm.reference(a.reg,4);
                if (ref.load < 0 || ref.word) throw;
                const auto& parent = stage.reads.at(ref.load);
                if (!parent.raw || parent.parent != -1 || parent.soffset || parent.program || parent.bytes != 16)
                    throw;
                return std::nullopt;
            }
            if (guards.empty()) {
                joined_descriptor.observe(pc,sm,stage.reads,check);
                unconditional_reads.push_back(stage.reads.size()-1);
            }
            if (paired) guards.back().paired->record(stage.reads.back(),physical(d),i.dataDwordCount);
            if (nested_raw) guards.front().target_read.select_word(stage.reads,unconditional_reads,check);
            if (nested_table) guards.front().target_read.validate_table(stage.reads,unconditional_reads,check);
            if (target_read) guards.back().target_read.validate(stage.reads,check);
            const auto& r = stage.reads.back();
            if (required_prefix && guards.empty() && r.prefix() &&
                r.slot == required_prefix->slot && r.offset+r.bytes >= required_prefix->end)
                required_prefix.reset();
            for (unsigned j = 0; j < i.dataDwordCount; ++j) overwrite(physical(d)+j);
            pending = true;
            break;
        }
        case ImageSample: case ImageLoad:
        case TbufferLoadFormatXy:
        case BufferLoadDword: case BufferLoadDwordx2: case BufferLoadDwordx3:
        case BufferLoadDwordx4: case BufferLoadFormatX: case BufferLoadFormatXy:
        case BufferLoadFormatXyz: case BufferLoadFormatXyzw: {
            const bool formatted = i.op == BufferLoadFormatXy || i.op == BufferLoadFormatXyz ||
                                   i.op == BufferLoadFormatXyzw;
            // POS0 and earlier parameters snapshot their sources. After
            // connectivity, buffer_load can reuse them and checks IDXEN,
            // the reaching scalar offset and descriptor at issue.
            if (phase == position) {
                const bool xy = i.op == BufferLoadFormatXy && i.dataDwordCount == 2;
                const bool xyz = i.op == BufferLoadFormatXyz && i.dataDwordCount == 3;
                const bool xyzw = i.op == BufferLoadFormatXyzw && i.dataDwordCount == 4;
                check(parameters && ((xy && (i.rawWords[1] >> 24) == 128) ||
                      ((xy || xyz || xyzw) && i.source2.kind == K::ScalarRegister) ||
                      ((xyz || xyzw) && i.source2.kind == K::VccHi)));
            } else
                check(phase == body && (guards.empty() || nested_xyz || (guards.size() == 1 && (formatted || paired_x))));
            auto active = guards.empty() ? std::string{} : guards.front().mask.condition;
            if (nested_xyz) active = "(" + active + ") && (" + guards.back().mask.condition + ")";
            auto get = [&](unsigned r) {
                check(r < vgpr.size() && !vm.pending[r] && !vgpr[r].empty());
                return vgpr[r];
            };
            auto put = [&](unsigned r, auto x) {
                check(r < vgpr.size() && !vm.pending[r]);
                // The load itself is guarded. Select old values once at join.
                vgpr[r] = std::move(x);
            };
            if (i.op == ImageLoad) vm.image_load(i,stage,msl,sm,get,put,check);
            else if (i.op == ImageSample) vm.vertex_sample(i,stage,msl,sm,get,put,check);
            else {
                // VDATA can replace VADDR. Keep the same pre-write SSA
                // operand that buffer_load uses for its bounds check.
                const auto address = state.vertex_count && i.op == BufferLoadFormatX && guards.empty()
                    ? get(a.reg) : std::string{};
                const auto before = stage.buffers.size();
                vm.buffer_load(i,stage,msl,sm,get,put,check,active,paired_x);
                if (nested_xyz)
                    check(stage.buffers.size() == before+1 &&
                          guards.front().target_read.covered_xyz(stage,unconditional_xyz));
                if (guards.empty() && i.op == BufferLoadFormatXyz && stage.buffers.size() > before)
                    unconditional_xyz.push_back(before);
                if (guards.empty()) {
                    mandatory_views.record(i,sm);
                    if (VertexSccPair::direct_xy(i,sm)) mandatory_xy.set(i.source1.reg-8);
                }
                if (address == "id" || selected_ids.contains(address)) {
                    const auto ops = std::span(program.instructions).subspan(&i - program.instructions.data());
                    lane_index = formatted_lane_index(ops,state,sm,stage,
                        address == "id" ? ScalarOffset{} : selected_ids.at(address));
                    if (lane_index) lane_pc = ops[3].programCounter;
                }
            }
            break;
        }
        case SWaitcnt:
            if (!guards.empty() && guards.back().word && guards.back().word->wait_pc == pc) {
                const auto& arm = guards.back();
                save(106,emit("(" + arm.mask.condition + ") ? b" + std::to_string(arm.word->slot) +
                              "[" + std::to_string(arm.word->index) + "] : 0u"));
                break;
            }
            if (!guards.empty() && guards.back().wide && guards.back().wide->wait_pc == pc) {
                auto& arm = guards.back();
                arm.wide->retire(arm.mask.condition,save,emit);
                vm.wait((i.rawWords[0] & 15u) | ((i.rawWords[0] >> 10) & 48u));
                break;
            }
            if (!guards.empty() && guards.back().quad) {
                auto& arm = guards.back();
                auto& q = *arm.quad;
                for (unsigned j = 0; j < 4; ++j)
                    save(q.payload_dst.value_or(q.dst)+j,emit("(" + arm.mask.condition +
                         ") ? b" + std::to_string(q.slot) +
                         "[" + std::to_string(q.first_word+j) + "] : 0u"));
                q.waiting = false;
                break;
            }
            if (guarded_reload) {
                auto& reload = *guards.back().reload;
                const auto buffer = joined_pair.buffer(reload,stage.reads,check);
                auto active = "(" + guards.back().mask.condition + ")";
                if (guards.size() == 2) active = "(" + guards.front().mask.condition + ") && " + active;
                // A wider backing read still retires only the two VCC words.
                const unsigned count = reload.payload ? 2 : 4;
                for (unsigned j = 0; j < count; ++j)
                    save((reload.payload ? 106 : reload.dst)+j,emit(active + " ? " + buffer +
                         "[" + std::to_string(reload.payload_word+j) + "] : 0u"));
                if (!reload.payload) reload.pair_pc = pc+4;
                reload.waiting = false;
                break;
            }
            if (!guards.empty() && guards.back().waiting_pair) {
                auto& arm = guards.back();
                for (unsigned j = 0; j < 2; ++j) {
                    const auto index = required_prefix->end/4 - 2 + j;
                    save(106+j,emit("(" + arm.mask.condition + ") ? b" +
                        std::to_string(required_prefix->slot) + "[" + std::to_string(index) + "] : 0u"));
                }
                arm.waiting_pair = false;
                if (arm.scc_pair) required_prefix.reset(); // already covered at issue
                break;
            }
            // A position-only export wait does not switch masks when
            // primitive connectivity was already emitted.
            if (phase == position && primitive_done && immediate(a,0xff0f)) break;
            // Position export snapshots its four source expressions. VMEM
            // for subsequent parameter exports can still be outstanding.
            if ((phase == body || phase == position) && (pending || vm.issued != vm.retired) &&
                !(phase == position && immediate(a,0xff0f))) {
                if (!(i.rawWords[0] & 0x3f00u)) {
                    pending = false;
                    sm.wait();
                    if (guards.empty()) joined_descriptor.wait(pc,sm,stage.reads,msl,check);
                    if (partition && partition->loading.any()) {
                        auto active = guards.back().mask.condition;
                        if (guards.size() == 2)
                            active = "(" + guards.front().mask.condition + ") && (" + active + ")";
                        for (unsigned n = 0; n < words.size(); ++n)
                            if (partition->loading[n])
                                save(n,emit("(" + active + ") ? " + sm.read(n) + " : 0u"));
                        partition->loading.reset();
                    }
                }
                vm.wait((i.rawWords[0] & 15u) | ((i.rawWords[0] >> 10) & 48u));
                break;
            }
            check((phase == exported || phase == position) && immediate(a, 0xff0f)); // expcnt(0)
            phase = waited;
            break;
        case Exp:
            check(!i.exportIsCompressed && !i.exportValidMask);
            if (phase == prim_mask) {
                check(i.exportTarget == 20 && i.exportEnableMask == 1 && i.exportIsLast &&
                      a.kind == K::VectorRegister && a.reg == 0 && vgpr[0].empty());
                primitive_done = true;
                phase = exported;
            } else {
                if (i.exportTarget >= 13 && i.exportTarget <= 15)
                    unsupported("unverified vertex POS" + std::to_string(i.exportTarget - 12) +
                                " consumer for mask " + std::to_string(i.exportEnableMask));
                check(i.sourceCount == 4);
                auto component = [&](const Arg& src) {
                    check(!reg(src).empty());
                    return as_float(src);
                };
                if (phase == body) {
                    check(i.exportTarget == 12 && i.exportIsLast && i.exportEnableMask == 15);
                    result = "float4(" + component(a) + ", " + component(b) + ", " +
                             component(c) + ", " + component(i.source3) + ")";
                    phase = position;
                } else {
                    check(phase == position && !i.exportIsLast && i.exportTarget >= 32);
                    const unsigned location = i.exportTarget - 32;
                    check(location < varying_masks.size() && !varying_masks[location]);
                    const unsigned mask = i.exportEnableMask;
                    check(mask == 3 || mask == 7 || mask == 15);
                    varying_masks[location] = mask;
                    auto n = std::to_string(location);
                    fields += "    float4 attr" + n + " [[user(locn" + n + ")]];\n";
                    // Padding is never a supplied value. PixelInputs::finish
                    // checks each linked read against the routed mask above.
                    attributes += ", float4(" + component(a) + ", " + component(b) + ", ";
                    attributes += (mask & 4) ? component(c) : "0.0f";
                    attributes += ", ";
                    attributes += (mask & 8) ? component(i.source3) : "0.0f";
                    attributes += ")";
                }
            }
            break;
        case SEndpgm:
            check(!relative.unused);
            check((phase == position || phase == exported) && primitive_done && !result.empty() && immediate(a, 0));
            phase = finished;
            break;
        default: {
            check(phase == body || (phase == position && primitive_done));
            std::string expr;
            ScalarOffset selects_id;
            std::string bypass_source;
            if (guards.size() == 3 && a.kind == K::ScalarRegister && !pending && vm.issued == vm.retired)
                bypass_source = guards[1].transform.bypass(i,guards.front().target_read.start,guards,no_restore);
            if (i.family == F::VOP1 && i.op == VMovB32)
                expr = !bypass_source.empty() ? bypass_source : move ? sdwa_move(i,read,check) : read(a);
            else if (i.op == VCvtFlrI32F32) {
                floor_convert = true;
                expr = floor_i32(i,false,read,check);
            } else if (i.family == F::VOP1 && (i.op == VSinF32 || i.op == VCosF32)) {
                const auto src = i.rawWords[0] & 511u;
                check(src < 249 || src >= 255);
                turns = true;
                expr = "rdna_turn(" + read(a) + (i.op == VCosF32 ? ", true)" : ", false)");
            }
            else if (i.family == F::VOP1 && (i.op == VLogF32 || i.op == VFractF32 || i.op == VExpF32)) {
                const auto src = i.rawWords[0] & 511u;
                check(log || neg_exp || src < 249 || src >= 255);
                const auto x = as_float(a);
                expr = float_result(d,i.op == VFractF32 ? fract_f32(x) :
                                    i.op == VExpF32 ? "exp2(" + x + ")" : "log2(" + x + ")");
            }
            else if (i.family == F::VOP1 && i.op == VFloorF32) {
                check(i.wordCount == 1 && i.sourceCount == 1 &&
                      (a.kind == K::ScalarRegister || a.kind == K::VccLo ||
                       a.kind == K::VccHi || a.kind == K::VectorRegister));
                expr = "as_type<uint>(floor(" + as_float(a) + "))";
            } else if (i.family == F::VOP1 && (i.op == VRcpF32 || i.op == VRcpIflagF32 ||
                     i.op == VTruncF32 || i.op == VCvtU32F32 || i.op == VCvtI32F32 || i.op == VSqrtF32 ||
                     i.op == VRsqF32 || i.op == VRndneF32 || i.op == VCeilF32)) {
                const auto src = i.rawWords[0] & 511u;
                check(rcp_abs || src < 249 || src >= 255);
                const auto x = as_float(a);
                // AnyPS5 7251c7a emits the same default FDiv for both IR
                // reciprocals. This value-only path has no exception flags.
                if (i.op == VTruncF32) expr = "as_type<uint>(trunc(" + x + "))";
                else if (i.op == VSqrtF32) expr = "as_type<uint>(sqrt(" + x + "))";
                else if (i.op == VRsqF32) expr = "as_type<uint>(rsqrt(" + x + "))";
                else if (i.op == VRndneF32) expr = "as_type<uint>(rint(" + x + "))";
                else if (i.op == VCeilF32) expr = "as_type<uint>(ceil(" + x + "))";
                else if (i.op == VCvtI32F32) expr = float_to_i32(x);
                else if (i.op == VCvtU32F32)
                    expr = "!(" + x + " > 0.0f) ? 0u : " + x +
                           " >= 4294967296.0f ? 0xffffffffu : uint(" + x + ")";
                else expr = "as_type<uint>(1.0f / " + x + ")";
            } else if (i.family == F::VOP1 && i.op == VCvtF32U32)
                expr = "as_type<uint>(float(" + read(a) + "))";
            else if (i.family == F::VOP1 && i.op == VCvtF32I32)
                expr = "as_type<uint>(float(as_type<int>(" + read(a) + ")))";
            else if (i.family == F::VOP3 && i.op == VAddLshlU32) {
                check(i.wordCount == 2 && i.sourceCount == 3 &&
                      (a.kind == K::ScalarRegister || a.kind == K::VccLo || a.kind == K::VccHi) &&
                      b.kind == K::VectorRegister && c.kind == K::IntegerInlineConstant);
                expr = "(" + read(a) + " + " + read(b) + ") << (" + read(c) + " & 31u)";
            } else if (i.family == F::VOP3 && (i.op == VBfiB32 || i.op == VAndOrB32 || i.op == VLshlOrB32)) {
                check(c.kind == K::VectorRegister && (i.op == VLshlOrB32 ?
                    a.kind == K::VectorRegister && b.kind == K::IntegerInlineConstant :
                    a.kind == K::LiteralConstant && b.kind == K::VectorRegister));
                expr = vector_logic3(i.op,read(a),read(b),read(c));
            } else if (i.family == F::VOP3 && (i.op == VCubeidF32 || i.op == VCubescF32 || i.op == VCubetcF32)) {
                check(a.kind == K::VectorRegister && b.kind == K::VectorRegister && c.kind == K::VectorRegister);
                cube = true;
                expr = cube_expr(i.op,read(a),read(b),read(c));
            } else if (i.family == F::VOP3 && i.op == VLshlAddU32)
                expr = "(" + read(a) + " << (" + read(b) + " & 31u)) + " + read(c);
            else if (i.op == VOrB32)
                expr = vector_or(i,read,check);
            else if (i.family == F::VOP2 && i.op == VAndB32)
                expr = read(a) + " & " + read(b);
            else if (i.family == F::VOP2 && i.op == VLshrrevB32)
                expr = read(b) + " >> (" + read(a) + " & 31u)";
            else if (i.family == F::VOP2 && i.op == VAshrrevI32) {
                // Full DWORD SDWA only. REV puts the count before the signed value.
                check(d.explicitSdwaDst && a.kind == K::VectorRegister && b.kind == K::ScalarRegister);
                expr = "as_type<uint>(as_type<int>(" + read(b) + ") >> (" + read(a) + " & 31u))";
            }
            else if (i.family == F::VOP2 && i.op == VLshlrevB32)
                expr = read(b) + " << (" + read(a) + " & 31u)";
            else if (i.family == F::VOP2 && i.op == VAddNcU32)
                expr = read(a) + " + " + read(b);
            else if (i.family == F::VOP2 && i.op == VSubNcU32)
                expr = read(a) + " - " + read(b);
            else if (i.family == F::VOP3 && i.op == VAdd3U32)
                expr = read(a) + " + " + read(b) + " + " + read(c);
            else if ((i.family == F::VOP2 && i.op == VMulU32U24) ||
                     (i.family == F::VOP3 && i.op == VMadU32U24)) {
                // Unsigned low 24-bit factors. The addend and result are full DWORDs.
                expr = "(" + read(a) + " & 0xffffffu) * (" + read(b) + " & 0xffffffu)";
                if (i.op == VMadU32U24) expr += " + " + read(c);
            }
            else if (i.family == F::VOP3 && i.op == VMulLoU32)
                expr = read(a) + " * " + read(b);
            else if (i.family == F::VOP3 && i.op == VMulHiU32)
                expr = "mulhi(" + read(a) + ", " + read(b) + ")";
            else if (i.family == F::VOP3 && i.op == VBfeU32)
                expr = "(" + read(a) + " >> (" + read(b) + " & 31u)) & ((1u << (" +
                       read(c) + " & 31u)) - 1u)";
            else if ((i.family == F::VOP2 || i.family == F::VOP3) && i.op == VCndmaskB32) {
                const auto choice = i.family == F::VOP3 ? mask(c) : masks[106];
                const auto& condition = choice.condition;
                check(!condition.empty());
                const auto x = read(a), y = read(b);
                // Only the true arm has a known invocation range. Preserve
                // its predicate by SSA name across later SGPR/VGPR reuse.
                if (state.vertex_count && guards.empty() && select && i.wordCount == 2 &&
                    !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 27) &&
                    x == "inst" && y == "id")
                    selects_id = choice.exec_if;
                expr = "(" + condition + ") ? " + fp_source_bits(b,y) + " : " + fp_source_bits(a,x);
            } else if (i.family == F::VOP3 && i.op == VMed3F32) {
                // One literal, one SGPR and one VGPR in any order. The plain
                // VOP3 checks above exclude source and result modifiers.
                const std::array kinds{a.kind, b.kind, c.kind};
                check(i.wordCount == 3 && std::ranges::contains(kinds,K::LiteralConstant) &&
                      std::ranges::contains(kinds,K::ScalarRegister) &&
                      std::ranges::contains(kinds,K::VectorRegister));
                median = true;
                expr = "med3_bits(" + read(a) + ", " + read(b) + ", " + read(c) + ")";
            } else if (extrema) {
                // As in pixel lowering, apply ABS independently before the two comparisons.
                const std::string fn = i.op == VMin3F32 ? "fmin" : "fmax";
                expr = "as_type<uint>(" + fn + "(" + fn + "(" + as_float(a) + ", " +
                       as_float(b) + "), " + as_float(c) + "))";
            } else if (i.family == F::VOP2 && (i.op == VMinF32 || i.op == VMaxF32)) {
                const auto src = i.rawWords[0] & 511u;
                // The SDWA guard requires unmodified DWORDs. read() resolves
                // VCC_LO only as a defined scalar or retired load. Predicates
                // and conditional clobbers at joins invalidate that word.
                check(clamp_max || src < 249 || src >= 255 ||
                      (i.op == VMinF32 && d.explicitSdwaDst &&
                       a.kind == K::ScalarRegister &&
                       (b.kind == K::ScalarRegister || b.kind == K::VccLo)));
                const std::string fn = i.op == VMinF32 ? "fmin" : "fmax";
                expr = float_result(d,fn + "(" + as_float(a) + ", " + as_float(b) + ")");
            } else if (i.family == F::VOP2 && i.op == VSubrevF32) {
                const auto src = i.rawWords[0] & 511u;
                check(src < 249 || src >= 255);
                expr = "as_type<uint>(" + as_float(b) + " - " + as_float(a) + ")";
            } else if (i.family == F::VOP2 && (i.op == VSubF32 || i.op == VAddF32 || i.op == VMulF32)) {
                const char* op = i.op == VSubF32 ? " - " : i.op == VAddF32 ? " + " : " * ";
                expr = float_result(d,as_float(a,bypass_source) + op + as_float(b));
            } else if (mad || vop3_mac || (i.family == F::VOP2 && (i.op == VMacF32 || i.op == VMadmkF32 || i.op == VMadakF32))) {
                // The decoder shares MAC/MK/AK opcodes between separate and fused products.
                const auto x = as_float(a,bypass_source), y = as_float(b), z = as_float(i.op == VMacF32 ? d : c);
                if (i.op == VFmaF32 || (!mad && (i.opcodeId & 255u) >= 0x2b))
                    expr = float_result(d,"fma(" + x + ", " + y + ", " + z + ")");
                else {
                    separate_mac |= vop3_mac || scaled_mad;
                    auto product = "p" + std::to_string(serial);
                    msl += "    float " + product + " = " + x + " * " + y + ";\n";
                    expr = float_result(d,product + " + " + z);
                }
            } else check(false);
            const bool uniform_move = i.op == VMovB32 && guards.empty() &&
                (a.kind != K::VectorRegister || broadcasts.contains(reg(a)));
            const bool vertex_bytes = guards.empty() && i.family == F::VOP2 &&
                i.op == VLshlrevB32 && immediate(a,3) && read(b) == "id";
            auto& dst = reg(d);
            dst = emit(expr);
            if (selects_id) selected_ids.emplace(dst,std::move(selects_id));
            if (guards.empty() && i.op == VAndB32 && i.family == F::VOP2 &&
                (a.kind == K::LiteralConstant || a.kind == K::IntegerInlineConstant) &&
                a.value <= 255 && b.kind == K::VectorRegister && !d.explicitSdwaDst)
                byte_counts.emplace(dst,a.value);
            if (vertex_bytes) vm.vertex_bytes.insert(dst);
            if (uniform_move) broadcasts.insert(dst);
        }
        }
        // Check before any guard joins can hide a clobber, including a
        // secondary result or a component of a pending vector load.
        if (!spills.empty()) check(vgpr[scratch].empty() && !vm.pending[scratch] && phase == body);
        // A descriptor select can be scheduled after independent vector
        // work. Keep its captured operands while SCC remains unchanged.
        // After POS0 the export-only wait leaves both memory queues
        // untouched. Validated indexed formatted reads write
        // only VGPRs, even when they snapshot VCC_HI before pair reuse.
        // BFM preserves SCC and the captured comparison, even when it replaces VCC_LO.
        // Plain vector-to-vector RSQ cannot touch the scalar inputs or SCC.
        const bool parameter_gap = parameters &&
            (low_exponent || (i.op == SBfmB32 && d.kind == K::VccHi) ||
             (i.family == F::VOP1 && i.op == VRsqF32 && i.wordCount == 1 &&
              a.kind == K::VectorRegister && d.kind == K::VectorRegister) ||
             (i.op == SWaitcnt && i.rawWords[0] == 0xbf8cff0fu) ||
             (i.family == F::MUBUF && i.op == BufferLoadFormatXy && i.source2.kind == K::ScalarRegister));
        const bool preserves_comparison = parameter_gap || i.op == SNop || vop3_mac ||
            (phase == body && guards.empty() && vertex_xy_select_gap(program,i,comparison,sm)) ||
            (i.family == F::VOP1 && (i.op == VCvtF32U32 || i.op == VCvtF32I32 ||
                                     i.op == VRcpF32 || i.op == VMovB32)) ||
            (i.family == F::VOP2 && (i.op == VMulF32 || i.op == VAddF32 || i.op == VSubF32 ||
                                     i.op == VAndB32 || i.op == VMaxF32 || i.op == VMacF32 ||
                                     i.op == VAddNcU32)) || select ||
            (i.family == F::VOP3 && (i.op == VMed3F32 || i.op == VMadF32 || i.op == VLshlAddU32)) ||
            (i.family == F::MUBUF && (i.op == BufferLoadFormatXyz || i.op == BufferLoadFormatXyzw));
        if (i.op != SCmpEqU32 && i.op != SCmpLgU32 && !preserves_comparison && pc >= descriptor_select_pc)
            comparison = {};
        pc += i.wordCount * 4;
    } catch (const ScalarMemory::DataflowError&) {
        throw std::runtime_error("unsupported vertex scalar dataflow at byte " + std::to_string(pc) +
                                 " (RDNA op " + std::to_string(opcode) + ")");
    }
    if (required_prefix)
        throw std::runtime_error("unproven vertex buffer prefix at byte " +
                                 std::to_string(required_prefix->load_pc));
    check(!joined_descriptor.issue || joined_descriptor.retired);
    check(!count_xy.jump && !selected_word);
    check(phase == finished && !pending && vm.issued == vm.retired);
    joined_pair.resolve(state,joined_descriptor,stage.reads,unconditional_reads,msl,check);
    vm.textures(stage,params_msl);
    vm.buffers(stage,params_msl,msl,check);
    std::string source = "#include <metal_stdlib>\nusing namespace metal;\n";
    if (compare_float) source += Compare::float_msl;
    // Match pixel median ordering, including -0 before +0 and the minimum
    // of the numeric operands when a source is NaN.
    if (median) source += R"(
inline uint med3_key(uint x) {
    return (x & 0x80000000u) ? ~x : x ^ 0x80000000u;
}
inline uint med3_bits(uint a, uint b, uint c) {
    bool na = (a & 0x7fffffffu) > 0x7f800000u;
    bool nb = (b & 0x7fffffffu) > 0x7f800000u;
    bool nc = (c & 0x7fffffffu) > 0x7f800000u;
    uint lo = nb || (!na && med3_key(a) < med3_key(b)) ? a : b;
    if (na || nb || nc)
        return nc || (!(na && nb) && med3_key(lo) < med3_key(c)) ? lo : c;
    uint hi = lo == a ? b : a;
    return med3_key(c) < med3_key(lo) ? lo : (med3_key(c) > med3_key(hi) ? hi : c);
}
)";
    if (floor_convert) source += floor_i32_msl;
    if (cube) source += cube_msl;
    if (turns) source += turns_msl;
    if (uses_extract64) source += R"(
inline uint vertex_extract64(uint lo, uint hi, uint field, bool upper) {
    const uint offset = field & 63u;
    const uint count = min((field >> 16u) & 127u, 64u - offset);
    const uint start = upper ? 32u : 0u;
    if (count <= start) return 0u;
    const uint width = min(count - start, 32u);
    const uint bit = offset + start;
    const uint word = bit >= 32u ? hi >> (bit - 32u) :
                      bit == 0u ? lo : (lo >> bit) | (hi << (32u - bit));
    return word & (0xffffffffu >> (32u - width));
}
)";
    if (!fields.empty()) {
        source += "struct ArchiveVertexOut {\n    float4 pos [[position]];\n" + fields +
                  "};\nvertex ArchiveVertexOut ";
        result = "ArchiveVertexOut{" + result + attributes + "}";
    } else source += "vertex float4 ";
    if (separate_mac) msl.insert(0, "    #pragma clang fp contract(off)\n");
    source += "archive_vertex(" + params_msl + ") {\n" + msl + "    return " + result + ";\n}\n";
    stage.source = std::move(source);
    stage.varyings = varying_masks;
    return stage;
}

inline MetalStage vertex_msl(const ShaderRecompiler::RdnaProgram& program, VertexState state = {}) {
    if (auto stage = lower_vertex_msl(program,state,false)) return std::move(*stage);
    return lower_vertex_msl(program,state,true).value();
}
} // namespace archive_graphics
