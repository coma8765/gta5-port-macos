#pragma once

#include "archive_pixel_inputs.hpp"
#include <bitset>
#include <vector>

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

    enum class Activity { inactive, active, unresolved };
    struct Region {
        std::string condition, entry_scc;
        unsigned start{}, target{}, restore = none;
        std::array<std::string,256> before;
        std::array<unsigned,256> packed_before;
        std::bitset<108> written;
        bool alternate{};
    };
    std::vector<Region> regions;
    bool guarded() const { return !regions.empty(); }
    bool narrowed() const {
        for (const auto& r : regions)
            if (r.restore != none && r.condition != "true") return true;
        return false;
    }
    // An EXEC mask by itself does not suppress scalar instructions. Only
    // an explicit branch can prove that the wave skips the instruction.
    Activity activity() const {
        bool uncertain = false;
        for (const auto& r : regions) {
            if (r.target && r.condition == "false") return Activity::inactive;
            uncertain |= r.condition != "true";
        }
        return uncertain ? Activity::unresolved : Activity::active;
    }
    static std::string invert(const std::string& bit) {
        if (bit == "true") return "false";
        if (bit == "false") return "true";
        return "!" + bit;
    }
    void forward(unsigned pc, unsigned target, auto require) const {
        require(target > pc);
        for (const auto& r : regions) require(!r.target || target <= r.target);
    }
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
        if (operand.kind == K::ExecLo) return {"true",!narrowed()};
        if (operand.kind == K::IntegerInlineConstant && !operand.value) return {"false",true};
        require(pair(operand));
        const auto& value = masks[physical(operand)];
        require(!value.bit.empty());
        return value;
    }

    void overwrite(unsigned reg, auto require) {
        const unsigned base = reg & ~1u;
        require(reg < literals.size() && base != saved);
        masks[base] = {};
        literals[reg].clear();
        for (auto& r : regions) {
            require(base != r.restore);
            r.written.set(reg);
        }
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
        require(regions.size() < 32 && !condition.empty());
        if (target) forward(pc,target,require);
        regions.push_back({std::move(condition),scc,pc,target,restore,inputs.regs,inputs.packed,{}});
    }

    void forget_writes(const Region& region) {
        // ScalarMemory was invalidated by the writer. Do not resurrect
        // either the original descriptor or a conditional replacement.
        for (unsigned r = 0; r < literals.size(); ++r) {
            if (!region.written[r]) continue;
            literals[r].clear();
            masks[r & ~1u] = {};
        }
        if (scc != region.entry_scc) scc.clear();
    }

    void alternate(unsigned pc, unsigned target, PixelInputs& inputs, auto require) {
        auto& r = regions.back();
        require(!r.alternate);
        r.alternate = true;
        r.start = pc;
        r.target = target;
        if (target) forward(pc,target,require);
        r.condition = invert(r.condition);
        // Translate the other arm from the original VGPR state. Keep
        // the first arm's definitions for the final select.
        std::swap(r.before,inputs.regs);
        std::swap(r.packed_before,inputs.packed);
        if (r.condition != "false") forget_writes(r);
    }

    void join(unsigned pc, PixelInputs& inputs, std::string& body, auto require) {
        auto& region = regions.back();
        require(!region.target || pc == region.target);
        if (region.condition == "false" && region.target) {
            // The branch skipped every instruction in this arm. Restore
            // even definitions which existed only in the first arm.
            inputs.regs = std::move(region.before);
            inputs.packed = region.packed_before;
            regions.pop_back();
            return;
        }
        if (region.condition == "true") {
            regions.pop_back();
            return;
        }
        // All expressions are pure. Select only at the join so an intermediate
        // register may be defined and consumed entirely inside the region.
        for (unsigned r = 0; r < inputs.regs.size(); ++r) {
            auto& value = inputs.regs[r];
            const auto& old = region.before[r];
            // Only a packing mode present on both paths is evidence at export.
            const auto mode = inputs.packed[r], other = region.packed_before[r];
            if (mode != other) {
                require(!mode || !other || mode == packed_zero || other == packed_zero);
                inputs.packed[r] = mode == packed_zero ? other : other == packed_zero ? mode : 0;
            }
            if (value == old) continue;
            if (old.empty() || value.empty()) {
                value.clear();
                conditional.set(r);
                continue;
            }
            const auto name = "join" + std::to_string(pc) + "_" + std::to_string(r) +
                              (regions.size() > 1 ? "_" + std::to_string(region.start) : "");
            body += "    uint " + name + " = " + region.condition + " ? " + value + " : " + old + ";\n";
            value = name;
        }
        forget_writes(region);
        regions.pop_back();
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
