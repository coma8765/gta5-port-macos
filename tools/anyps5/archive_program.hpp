#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <algorithm>

namespace archive_graphics {
// The caller obtains entry from the active stage registers. Compare the
// complete decoded span at that exact guest offset, never search by content.
inline ProgramPointer program_pc(uint64_t entry, const ShaderRecompiler::RdnaProgram& program,
                                 unsigned pc, std::span<const ps5::gpu::Snapshot> memory,
                                 std::string_view stage) {
    const auto size = program.code.size_bytes();
    constexpr uint64_t limit = uint64_t{1} << 48;
    auto fail = [&](const char* why, const char* what = "") {
        return std::runtime_error(std::string(why) + " " + std::string(stage) + what +
                                  " at byte " + std::to_string(pc));
    };
    if (!entry) throw fail("missing"," program base");
    if ((entry & 255) || entry >= limit || size > limit-entry || pc+uint64_t{4} >= size ||
        pc%4 || pc+uint64_t{4} >= limit-entry)
        throw fail("invalid"," program extent");
    for (const auto& [base,data] : memory) {
        if (base > entry || entry-base >= data.size()) continue;
        try {
            ps5::gpu::resource_range(base,data.size(),memory);
        } catch (const ps5::gpu::Error&) {
            throw fail("ambiguous program allocation for");
        }
        if (size > data.size()-(entry-base) ||
            std::memcmp(data.data()+(entry-base),program.code.data(),size)) break;
        // The code span can alias a snapshot updated in place. Check each
        // instruction's saved words, including literals, before trusting it.
        for (const auto& i : program.instructions) {
            const auto offset = i.programCounter / 4;
            if (i.programCounter % 4 || !i.wordCount || i.wordCount > i.rawWords.size() ||
                offset > program.code.size() || i.wordCount > program.code.size() - offset ||
                !std::equal(i.rawWords.begin(),i.rawWords.begin()+i.wordCount,program.code.begin()+offset))
                throw fail("unverified program allocation for");
        }
        return {entry+pc+4,base,data.size()};
    }
    throw fail("unverified program allocation for");
}

// Only adjacent, in-place immediate ADD/ADDC can retain pointer provenance.
// Other SALU operations may still produce values, never a literal-read root.
struct ProgramAdd {
    ProgramPointer pointer{};
    unsigned reg{}, next{};
    uint32_t low{};
    bool carry{}, high{};

    bool match(const ShaderRecompiler::RdnaInstruction& i) {
        using K = ShaderRecompiler::RdnaOperandKind;
        using O = ShaderRecompiler::RdnaOpcode;
        const auto dst = reg + high;
        if (!pointer.address || i.programCounter != next || i.op != (high ? O::SAddcU32 : O::SAddU32) ||
            i.destination.kind != K::ScalarRegister || i.destination.reg != dst) return false;
        auto x = i.source0, y = i.source1;
        if (x.kind != K::ScalarRegister) std::swap(x,y);
        if (x.kind != K::ScalarRegister || x.reg != dst ||
            (y.kind != K::IntegerInlineConstant && y.kind != K::LiteralConstant)) return false;
        if (!high) {
            const uint64_t sum = uint64_t(uint32_t(pointer.address)) + y.value;
            low = uint32_t(sum);
            carry = sum >> 32;
            next += i.wordCount*4;
            high = true;
        } else {
            const auto upper = (pointer.address >> 32) + y.value + carry;
            if (upper >= 65536) throw ScalarMemory::DataflowError();
            pointer.address = (upper << 32) | low;
            carry = false;
            next = 0;
        }
        return true;
    }
};
}
