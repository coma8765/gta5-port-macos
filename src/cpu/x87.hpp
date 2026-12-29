#pragma once
#include "x87_environment.hpp"
#include "x87_math.hpp"
#include "x87_stack.hpp"

namespace ps5::cpu::x87 {
// Both decoders retain the complete ModRM for the saved last opcode.
// Only these forms may bypass the reference engine.
enum class Kind { other, transfer, arithmetic, control, mxcsr };
struct Form {
    Kind kind{};
    unsigned bytes{};
    bool write{};
    bool waiting{true};
    constexpr bool fx() const { return bytes == 512; }
    constexpr bool restore() const { return fx() && !write; }
    constexpr bool control() const { return kind == Kind::control || kind == Kind::mxcsr; }
    constexpr bool uses_mxcsr() const { return fx() || kind == Kind::mxcsr; }
    constexpr bool changes_state(uint8_t op, uint8_t mr) const {
        if (!control()) return true;
        // FLDENV, FLDCW, FNSTENV, FNCLEX, EMMS and FXRSTOR.
        return (op == 0xd9 && (mr & 0x38) != 0x38) || op == 0xdb || op == 0x77 || restore();
    }
};
constexpr Form describe(uint8_t op, uint8_t mr) {
    using enum Kind;
    const unsigned group = (mr >> 3) & 7;
    if (op == 0x9b || op == 0x77) return {control};
    if (mr >= 0xc0) {
        if (op == 0xdb && mr == 0xe2) return {control, 0, false, false};
        if (op == 0xdf && mr == 0xe0) return {control, 0, false, false};
        if ((op == 0xd9 && (mr < 0xd0 || mr == 0xe8 || mr == 0xee)) ||
            (op == 0xdd && group == 3) || (op == 0xda && group <= 3) ||
            (op == 0xdb && group <= 2) || ((op == 0xdb || op == 0xdf) && group == 5))
            return {transfer};
        if ((op == 0xd8 || op == 0xdc || op == 0xde) && (group < 2 || group >= 4)) return {arithmetic};
        if (op == 0xd9 && (mr == 0xe0 || mr == 0xe1 || mr == 0xf4 || mr == 0xf5 ||
                           mr == 0xfa || mr == 0xfc || mr == 0xfd)) return {arithmetic};
        return {};
    }
    if (op == 0xae) {
        // The decoder prints m64 for FXSAVE and FXRSTOR. The architectural
        // memory area spans 512 bytes and must start on a 16-byte boundary.
        if (group < 2) return {control, 512, group == 0, false};
        if (group < 4) return {mxcsr, 4, group == 3, false};
    }
    if (op == 0xd9 && group >= 4)
        return {control, group & 1 ? 2u : 28u, group >= 6, group < 6};
    if (op == 0xdd && group == 7) return {control, 2, true, false};
    if (op == 0xd9 && (group == 0 || group == 2 || group == 3)) return {transfer, 4, group != 0};
    if (op == 0xdd && group <= 3) return {transfer, 8, group != 0};
    if (op == 0xdb && group < 2) return {transfer, 4, group == 1};
    if (op == 0xdf && group == 0) return {transfer, 2};
    if ((op == 0xdb || op == 0xdf) && (group == 5 || group == 7))
        return {transfer, op == 0xdb ? 10u : 8u, group == 7};
    if ((op == 0xd8 || op == 0xdc) && (group < 2 || group >= 4))
        return {arithmetic, op == 0xd8 ? 4u : 8u};
    if (op == 0xda && group == 4) return {arithmetic, 4};
    if (op == 0xde && group == 0) return {arithmetic, 2};
    return {};
}

// Called only with a complete memory grant and after the pending-exception
// check. Control instructions never replace the saved instruction pointer.
inline bool apply(Form form, uint8_t op, uint8_t mr, State& s, uint8_t* data, uint64_t pc,
                  uint64_t address, uint32_t& mxcsr, uint8_t* xmm, uint64_t& rax,
                  uint32_t& flags, bool& store) {
    if (form.control()) return environment(s, op, mr, data, mxcsr, xmm, rax, store);
    s.ip = pc;
    s.fop = ((op & 7) << 8) | mr;
    s.cs = 0;
    if (form.bytes) {
        s.dp = address;
        s.ds = 0;
    }
    if (form.kind == Kind::transfer) return stack(s, op, mr, data, flags, store);
    return arithmetic(s, op, mr, data);
}
}
