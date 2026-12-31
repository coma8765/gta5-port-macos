#pragma once

#include "archive_pixel_inputs.hpp"
#include <bitset>

namespace archive_graphics {

// Each invocation can observe its own bit. Only a comparison uniform across
// the active lanes also tells us whether the entire wave's mask is nonzero.
// There is no guest wave ballot or lane numbering in the pixel ABI.
struct PixelMask {
    std::string bit;
    bool uniform{};
};

struct PixelPredicates {
    using K = ShaderRecompiler::RdnaOperandKind;
    using O = ShaderRecompiler::RdnaOpcode;
    using Operand = ShaderRecompiler::RdnaOperand;
    static constexpr unsigned none = 128;
    std::array<PixelMask,108> masks{};
    std::array<std::string,108> literals{};
    std::string scc;
    unsigned saved = none; // outer EXEC snapshot for whole-quad mode
    bool compare_float{};

    // One forward skip, or a narrowed EXEC range ending at its exact restore.
    // Only register operations are legal inside. In particular, speculating a
    // descriptor load would add a binding even on the path that skips it.
    struct Region {
        std::string condition, entry_scc;
        unsigned start{}, target{}, restore = none;
        std::array<std::string,256> before;
        std::array<unsigned,256> packed_before;
        std::bitset<108> written;
    } region;
    bool guarded() const { return !region.condition.empty(); }
    std::bitset<256> conditional; // no reaching VGPR definition on the skipped path

    static bool pair(const Operand& operand) {
        return operand.kind == K::VccLo ||
               (operand.kind == K::ScalarRegister && operand.reg <= 100 && !(operand.reg & 1));
    }

    static unsigned physical(const Operand& operand) {
        if (operand.kind == K::VccLo) return 106;
        if (operand.kind == K::VccHi) return 107;
        return operand.reg;
    }

    PixelMask mask(const Operand& operand, auto require) const {
        if (operand.kind == K::ExecLo) return {"true",true};
        if (operand.kind == K::IntegerInlineConstant && !operand.value) return {"false",true};
        require(pair(operand));
        const auto& value = masks[physical(operand)];
        require(!value.bit.empty());
        return value;
    }

    void overwrite(unsigned reg, auto require) {
        const unsigned base = reg & ~1u;
        require(reg < literals.size() && base != saved && base != region.restore);
        masks[base] = {};
        literals[reg].clear();
        if (guarded()) region.written.set(reg);
    }

    void write_pair(const Operand& operand, PixelMask value, ScalarMemory& sm, auto require) {
        require(pair(operand));
        const auto dst = physical(operand);
        for (unsigned reg : {dst,dst+1}) {
            overwrite(reg,require);
            sm.invalidate(reg);
        }
        masks[dst] = std::move(value);
    }

    void enter(std::string condition, unsigned pc, unsigned target, unsigned restore,
               const PixelInputs& inputs, auto require) {
        require(!guarded() && !condition.empty() && (!target || target > pc));
        region = {std::move(condition),scc,pc,target,restore,inputs.regs,inputs.packed,{}};
    }

    void join(unsigned pc, PixelInputs& inputs, std::string& body, auto require) {
        require(!region.target || pc == region.target);
        // All expressions are pure. Select only at the join so an intermediate
        // register may be defined and consumed entirely inside the region.
        for (unsigned r = 0; r < inputs.regs.size(); ++r) {
            auto& value = inputs.regs[r];
            const auto& old = region.before[r];
            // Only a packing mode present on both paths is evidence at export.
            if (inputs.packed[r] != region.packed_before[r]) inputs.packed[r] = 0;
            if (value == old) continue;
            if (old.empty()) {
                value.clear();
                conditional.set(r);
                continue;
            }
            const auto name = "join" + std::to_string(pc) + "_" + std::to_string(r);
            body += "    uint " + name + " = " + region.condition + " ? " + value + " : " + old + ";\n";
            value = name;
        }
        // A scalar or predicate written on only one path cannot be used
        // after reconvergence. ScalarMemory was invalidated by the writer.
        for (unsigned r = 0; r < literals.size(); ++r) {
            if (!region.written[r]) continue;
            literals[r].clear();
            masks[r & ~1u] = {};
        }
        if (scc != region.entry_scc) scc.clear();
        region = {};
    }

    static std::string integer(O op, std::string a, std::string b) {
        const bool signed_order = op == O::SCmpLtI32 || op == O::SCmpLeI32 || op == O::SCmpGtI32 ||
                                  op == O::SCmpGeI32 || op == O::VCmpLtI32 || op == O::VCmpLeI32 ||
                                  op == O::VCmpGtI32 || op == O::VCmpGeI32;
        if (signed_order) {
            a = "as_type<int>(" + a + ")";
            b = "as_type<int>(" + b + ")";
        }
        const char* relation;
        switch (op) {
        case O::SCmpEqI32: case O::SCmpEqU32: case O::VCmpEqI32: case O::VCmpEqU32: relation = " == "; break;
        case O::SCmpLgI32: case O::SCmpLgU32: case O::VCmpNeI32: case O::VCmpNeU32: relation = " != "; break;
        case O::SCmpLtI32: case O::SCmpLtU32: case O::VCmpLtI32: case O::VCmpLtU32: relation = " < "; break;
        case O::SCmpLeI32: case O::SCmpLeU32: case O::VCmpLeI32: case O::VCmpLeU32: relation = " <= "; break;
        case O::SCmpGtI32: case O::SCmpGtU32: case O::VCmpGtI32: case O::VCmpGtU32: relation = " > "; break;
        case O::SCmpGeI32: case O::SCmpGeU32: case O::VCmpGeI32: case O::VCmpGeU32: relation = " >= "; break;
        default: throw std::runtime_error("unsupported integer comparison");
        }
        return a + relation + b;
    }

    // VOPC F32 condition bits select less, equal, greater and unordered.
    // Compare representations to keep NaNs and signed zero independent of
    // Metal's floating-point optimization mode.
    static constexpr const char* float_msl = R"(
inline uint pixel_order(uint x) {
    if ((x & 0x7fffffffu) == 0u) return 0x80000000u;
    return (x & 0x80000000u) ? ~x : x ^ 0x80000000u;
}
inline bool pixel_compare(uint x, uint y, uint condition) {
    bool unordered = (x & 0x7fffffffu) > 0x7f800000u || (y & 0x7fffffffu) > 0x7f800000u;
    uint a = pixel_order(x), b = pixel_order(y);
    uint result = unordered ? 8u : a < b ? 1u : a == b ? 2u : 4u;
    return (condition & result) != 0u;
}
)";
};
}
