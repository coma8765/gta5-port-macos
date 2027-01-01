#pragma once

#include "RdnaDecoder/RdnaProgram.hpp"
#include <stdexcept>
#include <string>

namespace archive_graphics {
// V_SIN_F32 and V_COS_F32 take turns. Every finite binary32 value
// from 2^23 in magnitude is integral, including values that would
// overflow if we doubled them for the pi-scaled functions.
inline constexpr const char* turns_msl = R"(
inline uint rdna_turn(uint bits, bool cosine) {
    uint magnitude = bits & 0x7fffffffu;
    if (magnitude > 0x7f800000u) return bits | 0x00400000u;
    if (magnitude == 0x7f800000u) return 0xffc00000u;
    if (magnitude == 0u) return cosine ? 0x3f800000u : bits;
    if (magnitude >= 0x4b000000u) return cosine ? 0x3f800000u : 0u;
    float x = as_type<float>(bits);
    return as_type<uint>(cosine ? cospi(2.0f * x) : sinpi(2.0f * x));
}
)";

// Apply floating-point result modifiers in instruction order.
inline std::string float_result(const ShaderRecompiler::RdnaOperand& dst, std::string value) {
    switch (dst.omod) {
    case 1: value = "(" + value + ") * 2.0f"; break;
    case 2: value = "(" + value + ") * 4.0f"; break;
    case 3: value = "(" + value + ") * 0.5f"; break;
    }
    if (dst.clamp) value = "saturate(" + value + ")";
    return "as_type<uint>(" + value + ")";
}

// A tiny negative input can round up to 1. Keep non-finite results
// out of fmin, which would select the numeric operand.
inline std::string fract_f32(const std::string& x) {
    return "(!isfinite(" + x + ") ? " + x + " - " + x +
           " : fmin(abs(" + x + " - floor(" + x + ")), as_type<float>(0x3f7fffffu)))";
}

// VOP2 uses VCC implicitly. VOP3B encodes the destination mask pair in
// bits 8..14. Accept only unmodified, unclamped forms with a mask input.
inline bool plain_addc(const ShaderRecompiler::RdnaInstruction& i) {
    using F = ShaderRecompiler::RdnaInstructionFamily;
    using K = ShaderRecompiler::RdnaOperandKind;
    const auto src = i.rawWords[0] & 511u;
    if (i.family == F::VOP2)
        return (src < 249 || src >= 255) && i.source2.kind == K::VccLo && i.destination2.kind == K::VccLo;
    return i.family == F::VOP3 && i.opcodeId == 0x128 && !(i.rawWords[0] & 0x8000u) &&
           !(i.rawWords[1] >> 27) && (i.source2.kind == K::ScalarRegister || i.source2.kind == K::VccLo);
}

// Capture both additions before publishing the new predicate. The destination
// VGPR or carry pair can also be one of the inputs.
inline std::string add_with_carry(std::string x, std::string y, std::string carry,
                                  auto emit_partial, auto write_result) {
    const auto sum = emit_partial(x + " + " + y);
    const auto result = write_result(sum + " + ((" + carry + ") ? 1u : 0u)");
    return "(" + sum + " < " + x + " || " + result + " < " + sum + ")";
}

// Keep NaNs and values outside the signed integer range out of the cast.
inline std::string float_to_i32(const std::string& x) {
    return "isnan(" + x + ") ? 0u : " + x + " <= -2147483648.0f ? 0x80000000u : " +
           x + " >= 2147483648.0f ? 0x7fffffffu : as_type<uint>(int(" + x + "))";
}

// Shared by primitive and pixel stages. Keep uniformity and mask ownership
// in the caller, where the state of the current EXEC region is available.
struct Compare {
    using O = ShaderRecompiler::RdnaOpcode;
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

    // RDNA 2 VOPC 136. Classify the original bits so signaling NaNs,
    // signed zero and subnormal values survive floating-point optimizations.
    static constexpr const char* class_msl = R"(
inline bool rdna_class_f32(uint bits, uint mask) {
    uint magnitude = bits & 0x7fffffffu;
    bool negative = (bits >> 31u) != 0u;
    uint index;
    if (magnitude > 0x7f800000u) index = (bits >> 22u) & 1u;
    else if (magnitude == 0x7f800000u) index = negative ? 2u : 9u;
    else if (magnitude >= 0x00800000u) index = negative ? 3u : 8u;
    else if (magnitude != 0u) index = negative ? 4u : 7u;
    else index = negative ? 5u : 6u;
    return (mask & (1u << index)) != 0u;
}
)";

    // VOPC F32 condition bits select less, equal, greater and unordered.
    // Compare representations to keep NaNs and signed zero independent of
    // Metal's floating-point optimization mode.
    static constexpr const char* float_msl = R"(
inline uint rdna_order(uint x) {
    if ((x & 0x7fffffffu) == 0u) return 0x80000000u;
    return (x & 0x80000000u) ? ~x : x ^ 0x80000000u;
}
inline bool rdna_compare(uint x, uint y, uint condition) {
    bool unordered = (x & 0x7fffffffu) > 0x7f800000u || (y & 0x7fffffffu) > 0x7f800000u;
    uint a = rdna_order(x), b = rdna_order(y);
    uint result = unordered ? 8u : a < b ? 1u : a == b ? 2u : 4u;
    return (condition & result) != 0u;
}
)";
};
}
