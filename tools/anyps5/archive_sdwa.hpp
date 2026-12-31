#pragma once

#include "RdnaDecoder/RdnaProgram.hpp"
#include <cstdint>
#include <string>

namespace archive_graphics {
// Apply ABS before NEG on the sign bit, preserving signed zeros and NaN payloads.
inline std::string fp_source_bits(const ShaderRecompiler::RdnaOperand& op, std::string value) {
    if (op.absolute) value = "(" + value + " & 0x7fffffffu)";
    if (op.negate) value = "(" + value + " ^ 0x80000000u)";
    return value;
}

// SDWA selectors 0..3 name bytes, 4..5 name words and 6 names the DWORD.
// Extract before inserting, even when source and destination alias.
inline std::string sdwa_move(const ShaderRecompiler::RdnaInstruction& i,
                                   auto read, auto require) {
    const auto& src = i.source0;
    const auto& dst = i.destination;
    // V_MOV's decoder ignores CLAMP and OMOD. Check their encoded bits too.
    require(!(i.rawWords[1] & 0xff40e000u) && src.sdwaSel <= 6 && dst.sdwaSel <= 6 &&
            dst.sdwaDstUnused <= 2 && (!src.sdwaSext || src.sdwaSel < 6));
    auto offset = [](unsigned sel) { return sel < 4 ? sel * 8 : (sel - 4) * 16; };
    auto field = [](std::string bits, unsigned sel, bool sign) {
        const unsigned width = sel < 4 ? 8 : 16;
        if (sign) {
            const auto shift = std::to_string(32 - width) + "u";
            return "as_type<uint>(as_type<int>(" + bits + " << " + shift + ") >> " + shift + ")";
        }
        return "(" + bits + (width == 8 ? " & 255u)" : " & 65535u)");
    };
    auto value = read(src);
    if (src.sdwaSel < 6)
        value = field("(" + value + " >> " + std::to_string(offset(src.sdwaSel)) + "u)",
                      src.sdwaSel, src.sdwaSext);
    // V_MOV applies float source modifiers after SDWA extraction.
    value = fp_source_bits(src,value);
    if (dst.sdwaSel == 6) return value;
    const unsigned shift = offset(dst.sdwaSel);
    value = "(" + field(value, dst.sdwaSel, dst.sdwaDstUnused == 1) +
            " << " + std::to_string(shift) + "u)";
    if (dst.sdwaDstUnused == 2) {
        const uint32_t mask = (dst.sdwaSel < 4 ? 255u : 65535u) << shift;
        value = "(" + read(dst) + " & " + std::to_string(~mask) + "u) | " + value;
    }
    return value;
}
}
