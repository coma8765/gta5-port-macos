#pragma once
#include "archive_smem.hpp"

namespace archive_graphics {
// LaneMask carries a nonnegative read index or -1. Keep implicit VCC
// distinct so it cannot authorize the explicit-pair descriptor reload.
inline constexpr int vertex_direct_vcc = 1 << 30;

// Preserve the exact retired word behind an ordered (SGPR > 0.0) mask.
// A later pair copy may outlive both the source and its descriptor SGPRs.
inline int vertex_gt_word(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm,
                          unsigned word = 0) {
    using K = ShaderRecompiler::RdnaOperandKind;
    if (i.op != ShaderRecompiler::RdnaOpcode::VCmpGtF32 || i.wordCount != 2 ||
        i.sourceCount != 2 || i.source1.kind != K::IntegerInlineConstant || i.source1.value != 0 ||
        i.rawWords[0] != 0x7c0900f9u || i.source0.kind != K::ScalarRegister) return -1;
    const bool vcc = i.destination.kind == K::VccLo;
    if (vcc) {
        if (word || i.rawWords[1] != (0x86860000u | i.source0.reg)) return -1;
    } else if (i.destination.kind != K::ScalarRegister ||
               i.rawWords[1] != (0x86868000u | (i.destination.reg << 8) | i.source0.reg)) return -1;
    const auto x = sm.value(i.source0.reg);
    if (x.terms.size() != 1 || x.terms[0].op != ScalarOffset::loaded || x.terms[0].word != word) return -1;
    if (x.terms[0].value >= vertex_direct_vcc) return -1;
    return int(x.terms[0].value) | (vcc ? vertex_direct_vcc : 0);
}

// The alternate begins with either a direct payload or a descriptor
// reload followed by an indirect payload. Each load has its own drain.
struct VertexVccRead {
    unsigned start{};
    int test = -1;
    unsigned descriptor{}, data{};
    int payload = -1;
    unsigned fallback_table{};

    // Only the two private pairs killed by the outer join. Check the
    // reaching load before predicate() overwrites the aliased upper pair.
    bool compare(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm) const {
        if (payload < 0 || i.op != ShaderRecompiler::RdnaOpcode::VCmpGtF32) return false;
        const unsigned dst = i.destination.reg;
        if (dst != data && dst != data+2) return false;
        const unsigned word = dst == data ? 2 : 3;
        return i.source0.reg == data+word && vertex_gt_word(i,sm,word) == payload;
    }

    bool accepts(const ShaderRecompiler::RdnaInstruction& i, unsigned join, auto require) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        const unsigned pc = i.programCounter;
        const bool direct = test & vertex_direct_vcc;
        const unsigned end = start + (direct ? 12 : 24);
        if (test < 0 || pc < start || pc >= end) return false;
        if (pc == start && i.op != (direct ? SBufferLoadDwordx4 : SLoadDwordx4)) {
            test = -1;
            return false;
        }
        require(end <= join);
        if (pc == start+8 || pc == start+20) {
            require(i.op == SWaitcnt && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu);
            return true;
        }
        const bool raw = !direct && pc == start;
        require((pc == start || pc == start+12) && i.op == (raw ? SLoadDwordx4 : SBufferLoadDwordx4) &&
                i.wordCount == 2 && i.dataDwordCount == 4 &&
                i.source0.kind == RdnaOperandKind::ScalarRegister &&
                i.destination.kind == RdnaOperandKind::ScalarRegister &&
                (i.rawWords[0] & 0xffffe000u) == (raw ? 0xf4080000u : 0xf4280000u) &&
                (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
        if (direct) {
            const unsigned dst = i.destination.reg, base = i.source0.reg;
            require(!(base & 3) && (dst+4 <= base || base+4 <= dst) &&
                    i.rawWords[0] == (0xf4280000u | dst << 6 | base >> 1));
            // The join discards both private ranges. Only one was written.
            descriptor = data = dst;
        } else if (raw) descriptor = i.destination.reg;
        else {
            data = i.destination.reg;
            require(i.source0.reg == descriptor && data != descriptor);
        }
        return true;
    }

    // The outer direct load and its wait were checked by accepts(). The
    // first comparison consumes payload[1] before the two private masks
    // replace the payload. Neither of those writes may touch VCC.
    bool nested(const ShaderRecompiler::RdnaProgram& program, unsigned pc) const {
        using namespace ShaderRecompiler;
        if (payload < 0 || !(test & vertex_direct_vcc) || pc != start+40) return false;
        auto gt = [&](unsigned delta, unsigned mod) {
            const auto* i = FindInstructionAtProgramCounter(program,start+delta);
            return i && i->op == RdnaOpcode::VCmpGtF32 && i->wordCount == 2 &&
                   i->rawWords[0] == 0x7c0900f9u && i->rawWords[1] == mod;
        };
        const auto* branch = FindInstructionAtProgramCounter(program,pc-4);
        return gt(12,0x86860000u | (data+1)) &&
               gt(20,0x86868000u | (data << 8) | (data+2)) &&
               gt(28,0x86868000u | ((data+2) << 8) | (data+3)) &&
               branch && branch->op == RdnaOpcode::SCbranchVccz && branch->wordCount == 1;
    }

    // The outer fallthrough drained the last VM read. The alternate
    // restarted from the entry queue. Its own wait must not retire the
    // pending destination on the nested skip (VectorMemory::alternate).
    static bool nested_vm_wait(const ShaderRecompiler::RdnaInstruction& i, const auto& vm) {
        const auto& outer = vm.skipped.front();
        return i.rawWords[0] == 0xbf8c3f70u && i.wordCount == 1 &&
               vm.issued == vm.retired+1 && vm.issued == outer.entry.issued &&
               vm.retired == outer.entry.retired && outer.first_retired == vm.issued;
    }

    bool nested_word(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm) const {
        using K = ShaderRecompiler::RdnaOperandKind;
        const auto& a = i.source0;
        return i.wordCount == 2 && i.dataDwordCount == 1 &&
               a.kind == K::ScalarRegister && sm.direct(a.reg,2) &&
               i.destination.kind == K::ScalarRegister && i.destination.reg == data &&
               i.rawWords[0] == (0xf4000000u | data << 6 | a.reg >> 1) &&
               i.rawWords[1] == 0xfa000004u;
    }

    // Two adjacent fields after the nested DWORD and its LGKM drain.
    // No load intervenes between the outer payload and this conditional read.
    bool nested_field(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm) const {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        using E = ScalarOffset;
        const bool low = i.destination.kind == K::VccLo;
        const unsigned field = low ? (1u << 16) | 26u : (12u << 16) | 14u;
        if (i.programCounter != start+(low ? 60 : 52) || payload < 0 || data != 4 ||
            i.op != RdnaOpcode::SBfeU32 || i.family != RdnaInstructionFamily::SOP2 ||
            i.wordCount != 2 || i.sourceCount != 2 ||
            i.rawWords[0] != (low ? 0x93eaff04u : 0x9385ff04u) || i.rawWords[1] != field ||
            i.source0.kind != K::ScalarRegister || i.source0.reg != data ||
            i.source1.kind != K::LiteralConstant || i.source1.value != field ||
            (!low && (i.destination.kind != K::ScalarRegister || i.destination.reg != data+1))) return false;
        const E raw{{{E::loaded,unsigned(payload)+1,0}}};
        if (sm.value(data) != raw) return false;
        // Two vector moves could also fill the first eight bytes. Require
        // the live s5 extraction from this very same retired read.
        return !low || sm.value(data+1) == E::combine(E::bit_and,
            E::combine(E::shr,raw,{{{E::literal,14}}}),{{{E::literal,4095}}});
    }

    // Track the executed prefix, not just the PC. Vector moves may consume
    // intermediate results but cannot stand in for a missing scalar producer.
    enum class FieldStep { initial, low, masked, compared, selected, shifted, consumed, descriptor_read };

    bool advance_field(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm,
                       FieldStep& step) const {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        using enum RdnaOpcode;
        using enum FieldStep;
        const auto& a = i.source0;
        const auto& b = i.source1;
        const auto& d = i.destination;
        const auto pc = i.programCounter-start;
        auto exact = [&](unsigned delta, RdnaOpcode op, F family, unsigned bits) {
            return pc == delta && i.op == op && i.family == family && i.wordCount == 1 &&
                   i.rawWords[0] == bits && i.sourceCount == 2;
        };
        switch (step) {
        case initial:
            if (!nested_field(i,sm)) return false;
            if (d.kind == K::VccLo) step = low;
            break;
        case low:
            // Same s4 as both extractions. The two VCC words are data.
            if (!exact(68,SAndB32,F::SOP2,0x876b9f04u) || d.kind != K::VccHi ||
                a.kind != K::ScalarRegister || a.reg != data ||
                b.kind != K::IntegerInlineConstant || b.value != 31) return false;
            step = masked;
            break;
        case masked:
            if (!exact(72,SCmpEqU32,F::SOPC,0xbf066a80u) || a.kind != K::IntegerInlineConstant ||
                a.value != 0 || b.kind != K::VccLo) return false;
            step = compared;
            break;
        case compared:
            // Capture bit 26 == 0 in s[0:1] before the shift replaces SCC and VCC_LO.
            if (!exact(76,SCselectB64,F::SOP2,0x8580807eu) || d.kind != K::ScalarRegister ||
                d.reg != 0 || a.kind != K::ExecLo || b.kind != K::IntegerInlineConstant || b.value != 0)
                return false;
            step = selected;
            break;
        case selected:
            if (!exact(80,SLshlB32,F::SOP2,0x8f6a846bu) || d.kind != K::VccLo ||
                a.kind != K::VccHi || b.kind != K::IntegerInlineConstant || b.value != 4) return false;
            step = shifted;
            break;
        case shifted:
            if (pc != 84 || i.op != VCndmaskB32 || i.family != F::VOP3 || i.wordCount != 2 ||
                i.rawWords[0] != 0xd5010000u || i.rawWords[1] != 0x00020b08u || i.sourceCount != 3 ||
                d.kind != K::VectorRegister || d.reg != 0 || a.kind != K::VectorRegister || a.reg != 8 ||
                b.kind != K::VectorRegister || b.reg != 5 || i.source2.kind != K::ScalarRegister ||
                i.source2.reg != 0) return false;
            step = consumed;
            break;
        case consumed: case descriptor_read: return false;
        }
        return true;
    }

    bool begin_table(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm,
                     FieldStep& step) const {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        const auto& a = i.source0;
        if (step != FieldStep::consumed || i.programCounter != start+92 ||
            i.op != RdnaOpcode::SLoadDwordx4 || i.family != RdnaInstructionFamily::SMEM ||
            i.wordCount != 2 || i.dataDwordCount != 4 || i.sourceCount != 2 ||
            i.destination.kind != K::ScalarRegister || i.destination.reg != 0 ||
            a.kind != K::ScalarRegister || !sm.direct(a.reg,2) ||
            i.source1.kind != K::VccLo || i.memoryOffset ||
            i.rawWords[0] != (0xf4080000u | (a.reg >> 1)) || i.rawWords[1] != 0xd4000000u)
            return false;
        step = FieldStep::descriptor_read;
        return true;
    }

    // The table's own LGKM wait precedes this straight-line prefix.
    // A vector move may consume a partial result but cannot replace a step.
    bool table_op(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm, unsigned step) const {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        using E = ScalarOffset;
        const auto& a = i.source0;
        const auto& b = i.source1;
        const auto& d = i.destination;
        auto reg = [](const auto& x, unsigned n) {
            if (n == 106) return x.kind == K::VccLo;
            if (n == 107) return x.kind == K::VccHi;
            return x.kind == K::ScalarRegister && x.reg == n;
        };
        auto op = [&](unsigned delta, RdnaOpcode code, unsigned bits, unsigned dst, unsigned src) {
            return i.programCounter == start+delta && i.op == code && i.family == F::SOP2 &&
                   i.rawWords[0] == bits && reg(d,dst) && reg(a,src);
        };
        auto literal = [&](unsigned x) {
            return i.wordCount == 2 && b.kind == K::LiteralConstant && b.value == x && i.rawWords[1] == x;
        };
        // Both halves must be defined constants. Their values are data:
        // the two-bit selector always picks a 12-bit field at 0,16,32 or 48.
        auto constant = [&](unsigned n) {
            const auto x = sm.value(n);
            return x.terms.size() == 1 && x.terms.front().op == E::literal;
        };
        if (i.sourceCount != 2) return false;
        switch (step) {
        // Keep the original high 13 bits and insert s4[13:7] at bit 12.
        case 0: return op(104,SAndB32,0x876bff03u,107,3) && literal(0xfff80000u) &&
                   sm.value(3) == E{{{E::loaded,unsigned(payload)+2,3}}};
        case 1: return op(112,SBfeU32,0x9386ff04u,6,4) && literal(0x70007u) &&
                   sm.value(4) == E{{{E::loaded,unsigned(payload)+1,0}}};
        case 2: return op(120,SLshlB32,0x8f6a8c06u,106,6) && i.wordCount == 1 &&
                   b.kind == K::IntegerInlineConstant && b.value == 12;
        case 3: return op(124,SOrB32,0x88076a6bu,7,107) && i.wordCount == 1 && reg(b,106);
        // s4[6:5] chooses the low twelve bits of one halfword.
        case 4: return op(128,SBfeU32,0x93eaff04u,106,4) && literal(0x20005u);
        case 5: return op(136,SLshl4AddU32,0x98eaff6au,106,106) && literal(12u << 16);
        case 6: return a.kind == K::ScalarRegister && a.reg >= 8 && a.reg <= 100 && !(a.reg & 1) &&
                   op(144,SBfeU64,0x94ea6a00u | a.reg,106,a.reg) && i.wordCount == 1 &&
                   i.dataDwordCount == 2 && reg(b,106) && constant(a.reg) && constant(a.reg+1);
        case 7: return op(148,SOrB32,0x886a6a07u,106,7) && i.wordCount == 1 && reg(b,106);
        // A zero seven-bit field keeps the original table word.
        case 8: return i.programCounter == start+152 && i.family == F::SOPC && i.op == SCmpEqU32 &&
                   i.wordCount == 1 && i.rawWords[0] == 0xbf068006u && reg(a,6) &&
                   b.kind == K::IntegerInlineConstant && b.value == 0;
        case 9: return op(156,SCselectB32,0x85036a03u,3,3) && i.wordCount == 1 && reg(b,106);
        default: return false;
        }
    }

    // Ordered x > +0 iff the unsigned bits lie in [1, +inf]. Outside
    // that interval at least one of these differences has bit 31 set.
    static ScalarOffset vccz(unsigned load, unsigned word = 0) {
        using E = ScalarOffset;
        const E x{{{E::loaded,load,word}}};
        const auto outside = E::combine(E::bit_or,E::combine(E::sub,x,{{{E::literal,1}}}),
                                         E::combine(E::sub,{{{E::literal,0x7f800000u}}},x));
        return E::combine(E::shr,outside,{{{E::literal,31}}});
    }

    void select_word(std::vector<Read>& reads, std::span<const unsigned> mandatory, auto require) const {
        auto& r = reads.back();
        require(r.raw && r.parent == -1 && !r.program && !r.soffset && r.bytes == 4 && r.offset == 4);
        require(std::ranges::any_of(mandatory,[&](unsigned n) {
            const auto& prior = reads[n];
            return prior.raw && prior.parent == -1 && !prior.program && !prior.soffset &&
                   prior.sgpr == r.sgpr && prior.offset == 0 && prior.bytes == 4;
        }));
        // Keep the exact subspan on a distinct slot. Only outer taken AND
        // inner fallthrough can request +4. Both skips reuse the mandatory +0.
        for (const auto& prior : std::span(reads).first(reads.size()-1)) require(prior.slot != r.slot);
        using E = ScalarOffset;
        const auto inner = E::three(E::select,vccz(payload,1),{{{E::literal,0}}},{{{E::literal,4}}});
        r.offset = 0;
        r.soffset = E::three(E::select,vccz(test & ~vertex_direct_vcc),inner,{{{E::literal,0}}});
        require(bool(r.soffset));
    }

    // select_word already substitutes the mandatory +0 DWORD on either
    // bypass. Require its exact indexed x4 on the same direct table, so
    // the substituted offset cannot demand even one new byte.
    void validate_table(std::span<const Read> reads, std::span<const unsigned> mandatory,
                        auto require) {
        using E = ScalarOffset;
        auto index = [](unsigned load) {
            return E::combine(E::shl,E::combine(E::bit_and,{{{E::loaded,load,0}}},
                              {{{E::literal,31}}}),{{{E::literal,4}}});
        };
        const auto& table = reads.back();
        const unsigned word = unsigned(payload)+1;
        require(word+2 == reads.size());
        const auto& selected = reads[word];
        require(selected.soffset && selected.sgpr == table.sgpr+2 &&
                table.raw && table.parent == -1 && !table.program && !table.offset &&
                table.bytes == 16 && table.soffset == index(word));
        for (const auto& prior : reads.first(reads.size()-1)) require(prior.slot != table.slot);
        const auto match = std::ranges::find_if(mandatory,[&](unsigned m) {
            const auto& prior = reads[m];
            if (!prior.raw || prior.parent != -1 || prior.program || prior.offset || !prior.soffset ||
                prior.sgpr != table.sgpr || prior.bytes != 16) return false;
            const auto n = prior.soffset.terms.front().value;
            if (n >= m || prior.soffset != index(n) || std::ranges::find(mandatory,n) == mandatory.end())
                return false;
            const auto& base = reads[n];
            return base.raw && base.parent == -1 && !base.program && !base.soffset &&
                   base.sgpr == selected.sgpr && !base.offset && base.bytes == 4;
        });
        require(match != mandatory.end());
        fallback_table = *match;
    }

    bool xyz(const ShaderRecompiler::RdnaInstruction& i, unsigned ops) const {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        return ops == 10 && i.programCounter == start+160 && i.family == RdnaInstructionFamily::MUBUF &&
               i.op == RdnaOpcode::BufferLoadFormatXyz && i.wordCount == 2 && i.sourceCount == 3 &&
               i.rawWords[0] == 0xe0082000u && i.rawWords[1] == 0x05000000u &&
               i.idxen && !i.offen && !i.memoryOffset && i.dataDwordCount == 3 &&
               i.destination.kind == K::VectorRegister && i.destination.reg == 0 &&
               i.source0.kind == K::VectorRegister && i.source0.reg == 0 &&
               i.source1.kind == K::ScalarRegister && i.source1.reg == 0 &&
               i.source2.kind == K::ScalarRegister && i.source2.reg == 5;
    }

    // VADDR is also VDATA. All three words must still belong to this
    // issue when the immediate VM_CNT(0) retires it on this edge alone.
    bool xyz_wait(const ShaderRecompiler::RdnaInstruction& i, const auto& vm) const {
        return i.programCounter == start+168 && i.wordCount == 1 && i.rawWords[0] == 0xbf8c3f70u &&
               vm.issued == vm.retired+1 && vm.pending[0] == vm.issued &&
               vm.pending[1] == vm.issued && vm.pending[2] == vm.issued;
    }

    // After the exact XYZ drain, accept only a contiguous prefix of
    // ((Z * row2 + row3) + Y * row1) + X * row0. The fourth MAD
    // replaces v2 only after all three uses of Z. MAC reads old VDST.
    struct Transform {
        bool issued{}, ready{};
        unsigned step{}, base{};

        // A contiguous continuation after the last X MAC. The two x16
        // placements use three schedules. Only s32 with v6 first places
        // normalized X in v12 and reverses the scale multiplies.
        unsigned bytes{};
        bool swapped{};

        bool normalize(const ShaderRecompiler::RdnaInstruction& i, unsigned start) {
            using namespace ShaderRecompiler;
            using enum RdnaOpcode;
            using F = RdnaInstructionFamily;
            using K = RdnaOperandKind;
            if (step != 9 || i.programCounter != start+224+bytes) return false;
            if (!bytes) swapped = i.source0.reg == 7;
            if (swapped && base != 32) return false;
            const bool reverse = base == 32 && !swapped;
            const unsigned x = reverse ? 12 : 11;
            auto vg = [](const auto& arg, unsigned n) {
                return arg.kind == K::VectorRegister && arg.reg == n;
            };
            auto binary = [&](RdnaOpcode op, unsigned d, unsigned a, unsigned b) {
                const unsigned code = op == VSubF32 ? 0x08000000u :
                                      op == VMulF32 ? 0x10000000u : 0x3e000000u;
                return i.op == op && i.family == F::VOP2 && i.wordCount == 1 && i.sourceCount == 2 &&
                       i.rawWords[0] == (code | d<<17 | b<<9 | 256 | a) &&
                       vg(i.destination,d) && vg(i.source0,a) && vg(i.source1,b);
            };
            auto scale = [&](unsigned d, unsigned factor, unsigned value) {
                return reverse ? binary(VMulF32,d,value,factor) : binary(VMulF32,d,factor,value);
            };
            auto negate = [&](unsigned d, unsigned a) {
                return i.op == VMovB32 && i.family == F::VOP1 && i.wordCount == 2 && i.sourceCount == 1 &&
                       i.rawWords[0] == (0x7e0002f9u | d<<17) && i.rawWords[1] == (0x00160600u | a) &&
                       vg(i.destination,d) && vg(i.source0,a) && i.source0.negate;
            };
            auto subtract_product = [&](unsigned d, unsigned a, unsigned b) {
                // VOP3 MAC with NEG1, implicit old VDST and no fused rounding.
                return i.op == VMacF32 && i.family == F::VOP3 && i.wordCount == 2 &&
                       i.rawWords[0] == (0xd51f0000u | d) && i.rawWords[1] == (0x40020100u | b<<9 | a) &&
                       vg(i.destination,d) && vg(i.source0,a) && vg(i.source1,b) && i.source1.negate;
            };
            auto floor_length = [&](unsigned d) {
                return i.op == VMaxF32 && i.family == F::VOP2 && i.wordCount == 2 && i.sourceCount == 2 &&
                       i.rawWords[0] == (0x200000ffu | d<<17 | d<<9) && i.rawWords[1] == 0x322bcc77u &&
                       i.source0.kind == K::LiteralConstant && i.source0.value == i.rawWords[1] &&
                       vg(i.destination,d) && vg(i.source1,d);
            };
            auto reciprocal = [&](unsigned d) {
                return i.op == VRsqF32 && i.family == F::VOP1 && i.wordCount == 1 && i.sourceCount == 1 &&
                       i.rawWords[0] == (0x7e005d00u | d<<17 | d) && vg(i.destination,d) && vg(i.source0,d);
            };
            // read()/reg() check every live-in and destination against the
            // pending queue. Each in-place write follows its last old use.
            switch (bytes) {
            case 0: return binary(VSubF32,1,swapped ? 7 : 6,2);
            case 4: return binary(VSubF32,2,swapped ? 6 : 7,10);
            case 8: return binary(VSubF32,0,9,12);
            case 12: return binary(VMulF32,10,1,1);
            case 16: return binary(VMacF32,10,2,2);
            case 20: return binary(VMacF32,10,0,0);
            case 24: return floor_length(10);
            case 32: return reciprocal(10);
            case 36: return scale(0,10,0);
            case 40: return scale(2,10,2);
            case 44: return scale(x,10,1);
            case 48: return binary(VMulF32,1,3,0);
            case 52: return binary(VMulF32,14,4,2);
            case 56: return binary(VMulF32,17,16,x);
            case 60: return negate(23-x,x);
            case 68: return negate(13,2);
            case 76: return subtract_product(1,2,16);
            case 84: return subtract_product(14,x,3);
            case 92: return subtract_product(17,0,4);
            case 100: return negate(15,0);
            case 108: return binary(VMulF32,0,1,1);
            case 112: return binary(VMacF32,0,17,17);
            case 116: return binary(VMacF32,0,14,14);
            case 120: return floor_length(0);
            case 128: return reciprocal(0);
            case 132: return scale(10,0,1);
            case 136: return scale(x,0,17);
            case 140: return scale(14,0,14);
            default: return false;
            }
        }

        // Before the conditional table replaces s[0:3], retain only the
        // first three retired words of the mandatory prefix on the same
        // resource as the outer compare. Do not revive a scalar descriptor.
        std::string incoming;
        unsigned consumed{};
        bool voted{};
        void remember(const ScalarMemory& sm, std::span<const Read> reads,
                      std::span<const unsigned> mandatory, unsigned vote) {
            using E = ScalarOffset;
            const auto first = sm.value(0);
            if (first.terms.size() != 1 || first.terms.front().op != E::loaded) return;
            const unsigned n = first.terms.front().value;
            if (std::ranges::find(mandatory,n) == mandatory.end()) return;
            const auto& r = reads[n];
            if (!r.prefix() || r.bytes != 32 || r.offset || r.slot != reads[vote].slot ||
                r.sgpr != reads[vote].sgpr) return;
            for (unsigned j = 0; j < 3; ++j)
                if (sm.value(j) != E{{{E::loaded,n,j}}}) return;
            incoming = "b" + std::to_string(r.slot);
        }

        // Only the payload[2] fallthrough after the complete transform
        // bypass. The preceding EXEC intersection and VCCZ are checked
        // by nested_vote and vcc_forward_join. No intervening writes.
        std::string bypass(const ShaderRecompiler::RdnaInstruction& i, unsigned start,
                           const auto& guards, unsigned no_restore) {
            using namespace ShaderRecompiler;
            using enum RdnaOpcode;
            using K = RdnaOperandKind;
            // s0..2 are read as data only. The moves preserve the
            // incoming axis while the three accumulators form a cross product.
            const unsigned x = base == 32 && !swapped ? 12 : 11;
            struct Use { unsigned offset, dst, scalar, vector; RdnaOpcode op; };
            const Use uses[] = {
                {0,0,1,16,VMulF32}, {4,1,2,4,VMulF32}, {8,2,0,3,VMulF32},
                {12,10,0,0,VMovB32}, {16,x,1,0,VMovB32},
                {20,0,2,3,VMacF32}, {28,1,0,16,VMacF32}, {36,2,1,4,VMacF32},
                {44,14,2,0,VMovB32}
            };
            if (!voted || bytes != 144 || incoming.empty() || consumed >= std::size(uses) ||
                guards[1].alternate_start != start+372 || guards[2].alternate_end != guards[0].target ||
                guards[2].target != start+480 || guards[2].restore != no_restore ||
                !guards[2].mask.uniform) return {};
            const auto [offset,d,a,b,op] = uses[consumed];
            if (i.programCounter != start+380+offset || i.op != op) return {};
            const bool mul = op == VMulF32, mac = op == VMacF32;
            if (i.source0.kind != K::ScalarRegister || i.source0.reg != a ||
                i.destination.kind != K::VectorRegister || i.destination.reg != d ||
                i.wordCount != (mac ? 2 : 1) ||
                ((mul || mac) && (i.source1.kind != K::VectorRegister || i.source1.reg != b))) return {};
            if (mac) {
                if (i.rawWords[0] != (0xd51f0000u | d) ||
                    i.rawWords[1] != (0x20020000u | b<<9 | a)) return {};
            } else if (i.rawWords[0] != ((mul ? 0x10000000u : 0x7e000200u) | d<<17 | b<<9 | a))
                return {};
            ++consumed;
            return incoming + "[" + std::to_string(a) + "]";
        }

        bool advance(const ShaderRecompiler::RdnaInstruction& i, unsigned start,
                     const ScalarMemory& sm, std::span<const Read> reads,
                     std::span<const unsigned> mandatory) {
            using namespace ShaderRecompiler;
            using K = RdnaOperandKind;
            using F = RdnaInstructionFamily;
            using E = ScalarOffset;
            if (!ready || step >= 9 || i.programCounter != start+172+4*(step+std::min(step,4u)))
                return false;
            if (!step) {
                if (i.source0.reg != 40 && i.source0.reg != 44) return false;
                base = i.source0.reg-8;
                // All twelve live words must still name the same retired
                // unconditional x16. The fourth column is scratch space.
                const auto first = sm.value(base);
                if (first.terms.size() != 1 || first.terms.front().op != E::loaded) return false;
                const unsigned n = first.terms.front().value;
                if (std::ranges::find(mandatory,n) == mandatory.end()) return false;
                const auto& r = reads[n];
                if (!r.prefix() || r.sgpr != 12 || r.offset || r.bytes != 64) return false;
                for (unsigned j = 0; j < 16; ++j)
                    if (j%4 != 3 && sm.value(base+j) != E{{{E::loaded,n,j}}}) return false;
            }
            constexpr unsigned dst[] = {11,10,12,2,10,12,2,10,12};
            const unsigned col = step%3, row = 2-step/3;
            const unsigned a = base+4*row+col, d = dst[step];
            if (i.destination.kind != K::VectorRegister || i.destination.reg != d ||
                i.source0.kind != K::ScalarRegister || i.source0.reg != a ||
                i.source1.kind != K::VectorRegister || i.source1.reg != row) return false;
            if (step < 4) {
                const unsigned c = row == 2 ? base+12+col : 267;
                if (i.family != F::VOP3 || i.op != RdnaOpcode::VMadF32 || i.wordCount != 2 ||
                    i.sourceCount != 3 || i.rawWords[0] != (0xd5410000u | d) ||
                    i.rawWords[1] != (a | ((256+row)<<9) | (c<<18)) ||
                    i.source2.kind != (row == 2 ? K::ScalarRegister : K::VectorRegister) ||
                    i.source2.reg != (c & 255)) return false;
            } else if (i.family != F::VOP2 || i.op != RdnaOpcode::VMacF32 || i.wordCount != 1 ||
                       i.sourceCount != 2 || i.rawWords[0] != (0x3e000000u | (d<<17) | (row<<9) | a))
                return false;
            ++step;
            return true;
        }
    };

    // On either skip, select_word and validate_table reduce these two
    // logical reads to the mandatory pair. Compare the complete computed
    // view, including the rewritten control word and the scalar byte bias.
    bool covered_xyz(const MetalStage& stage, std::span<const unsigned> mandatory) const {
        const auto& view = stage.buffers.back();
        auto desc = view.descriptor;
        auto bias = view.base_offset;
        if (desc.computed.size() != 4 || !bias || !fallback_table) return false;
        const unsigned word = unsigned(payload)+1;
        const auto base = stage.reads[fallback_table].soffset.terms.front().value;
        auto substitute = [&](ScalarOffset& expr) {
            for (auto& term : expr.terms) {
                if (term.op != ScalarOffset::loaded) continue;
                if (term.value == word) term.value = base;
                else if (term.value == word+1) term.value = fallback_table;
            }
        };
        for (auto& expr : desc.computed) substitute(expr);
        substitute(bias);
        return std::ranges::any_of(mandatory,[&](unsigned n) {
            const auto& prior = stage.buffers[n];
            return prior.typed == TypedFormat::none && prior.formatted_words == 3 &&
                   prior.extent == 12 && !prior.formatted_offset &&
                   prior.descriptor == desc && prior.base_offset == bias;
        });
    }

    void validate(std::vector<Read>& reads, auto require) {
        auto& r = reads.back();
        const auto& cmp = reads.at(test & ~vertex_direct_vcc);
        if (test & vertex_direct_vcc) {
            // scalar_load resolved the reaching descriptor. Both references
            // must still name the same direct user prefix. Its already bound
            // span covers every payload byte even on VCCZ fallthrough.
            require(cmp.prefix() && cmp.bytes == 16 && r.prefix() && r.bytes == 16 &&
                    r.sgpr == cmp.sgpr && r.slot == cmp.slot && r.offset <= cmp.offset);
            payload = int(reads.size())-1;
            return;
        }
        if (r.raw) {
            require(!cmp.raw && !cmp.soffset && cmp.bytes == 16 && !cmp.parent_word &&
                    cmp.parent >= 0 && cmp.parent < test);
            const auto& prior = reads[cmp.parent];
            require(prior.raw && prior.parent == -1 && !prior.program && !prior.soffset &&
                    prior.bytes == 16 && prior.slot == r.slot && prior.sgpr == r.sgpr &&
                    prior.offset == r.offset && r.parent == -1 && !r.program);
            return;
        }
        require(r.parent == int(reads.size())-2 && !r.parent_word && r.offset+16 == cmp.offset);
        payload = int(reads.size())-1;
        // Bind the previous 16 bytes only for VCCZ. On fallthrough reuse
        // the comparison itself. No snapshot of the skipped bytes is needed.
        using E = ScalarOffset;
        const auto taken = vccz(test);
        r.soffset = E::three(E::select,taken,{{{E::literal,0}}},{{{E::literal,16}}});
    }
};
}
