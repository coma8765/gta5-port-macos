#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::services {
// Geometry halves only. The caller owns shader type, registration and
// address patching. Layout follows AnyPS5 7251c7a8 libSceAgc ShaderFusion.
namespace geometry_detail {
using Bytes = std::span<const uint8_t>;
constexpr size_t max_bytes = 4u << 20; // ScopedShader's code allocation limit.

inline uint32_t load(Bytes bytes, size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("truncated_geometry_instruction");
    const auto* p = bytes.data() + offset;
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void store(std::vector<uint8_t>& bytes, size_t offset, uint32_t word) {
    for (unsigned i = 0; i < 4; ++i) bytes[offset+i] = uint8_t(word >> (8*i));
}

struct Front {
    size_t prefix, constants, trailer;
    size_t back_offset() const { return (prefix + 255) & ~size_t{255}; }
};

inline Front parse(Bytes front) {
    if (front.empty() || front.size() % 4 || front.size() > max_bytes)
        throw std::runtime_error("invalid_geometry_half_size");
    // Locate the final complete trailer. Its program length excludes
    // embedded constants but includes the indirect transfer and CODE_ENDs.
    constexpr std::array<uint8_t,8> magic{'b','a','r','e','f','o','o','t'};
    if (front.size() < 24) throw std::runtime_error("missing_geometry_trailer");
    const auto searchable = front.first(front.size()-16);
    const auto found = std::find_end(searchable.begin(),searchable.end(),magic.begin(),magic.end());
    if (found == searchable.end()) throw std::runtime_error("missing_geometry_trailer");
    const auto trailer = size_t(found-searchable.begin());
    const size_t length = load(front,trailer+20);
    if (!length || length%4 || length > trailer)
        throw std::runtime_error("invalid_geometry_program_size");
    size_t end = length;
    while (end && load(front,end-4) == 0xbf9f0000u) end -= 4;
    if (end) {
        const auto transfer = load(front,end-4);
        if (transfer == 0xbe802006u || transfer == 0xbefd2106u)
            return {end-4,length,trailer};
    }
    throw std::runtime_error("missing_geometry_transfer");
}

// RDNA instruction framing for locating relocations, not ISA execution.
// Keep literal operands, vector modifiers and MIMG NSA words opaque.
// Reference: pinned RdnaDecoder/src/Rdna*OpDecoder.cpp.
inline size_t instruction_bytes(Bytes tail) {
    const auto op = load(tail,0);
    if (!(op >> 31)) {
        const auto src = op & 511;
        switch (op >> 25) { // VOP2 with mandatory second-word constant
        case 0x20: case 0x21: case 0x2c: case 0x2d: case 0x37: case 0x38:
            return 8;
        default: // VOP1/2/C with optional DPP8, SDWA, DPP or literal
            return src == 233 || src == 234 || src == 249 || src == 250 || src == 255 ? 8 : 4;
        }
    }
    if (op >> 30 == 2) {
        const auto family = (op >> 23) & 127;
        if (family == 127) return 4; // SOPP
        if (family == 125) return (op & 255) == 255 ? 8 : 4; // SOP1
        if (family >= 96 && family < 125) return family == 0x75 ? 8 : 4; // SOPK SETREG_IMM32
        return (op & 255) == 255 || ((op >> 8) & 255) == 255 ? 8 : 4; // SOP2/SOPC
    }
    switch (op >> 26) {
    case 0x32: return 4; // VINTRP
    case 0x33: case 0x35: { // VOP3P/VOP3 share at most one literal
        const auto operands = load(tail,4);
        for (unsigned shift : {0,9,18})
            if (((operands >> shift) & 511) == 255) return 12;
        return 8;
    }
    case 0x36: case 0x37: case 0x38: case 0x3a: case 0x3d: case 0x3e: return 8;
    case 0x3c: return 8 + 4*((op >> 1) & 3);
    default: throw std::runtime_error("unsupported_geometry_instruction");
    }
}

inline void relocate(std::vector<uint8_t>& output, Bytes prefix, size_t source,
                     size_t destination, size_t count) {
    for (size_t pc = 0; pc < prefix.size();) {
        const auto tail = prefix.subspan(pc);
        const auto instruction = load(tail,0);
        if ((instruction & 0xff80ff00u) != 0xbe801f00u) {
            const auto size = instruction_bytes(tail);
            if (size > tail.size()) throw std::runtime_error("truncated_geometry_instruction");
            pc += size;
            continue;
        }
        // S_GETPC_B64 s[n:n+1], S_ADD_U32 with literal, S_ADDC_U32 with zero.
        const auto n = (instruction >> 16) & 127;
        if (tail.size() < 16 || (instruction & 255) || n > 104 || n%2 ||
            load(tail,4) != (0x800000ffu | (n << 16) | (n << 8)) ||
            load(tail,12) != (0x82000080u | ((n+1) << 16) | ((n+1) << 8)))
            throw std::runtime_error("unsupported_geometry_pc_reference");
        const size_t origin = pc + 4;
        const uint64_t target = uint64_t(origin) + load(tail,8);
        if (target >= prefix.size()) {
            if (target < source || target-source >= count)
                throw std::runtime_error("invalid_geometry_constant_reference");
            // Compute the new displacement from the target so a large
            // CODE_END pad can also move the constants toward the front.
            store(output,pc+8,uint32_t(destination + (target-source) - origin));
        }
        pc += 16;
    }
}
}

inline size_t geometry_fusion_back_offset(std::span<const uint8_t> front) {
    return geometry_detail::parse(front).back_offset();
}

inline std::vector<uint8_t> fuse_geometry_code(std::span<const uint8_t> front,
                                               std::span<const uint8_t> back,
                                               uint32_t constants_dqw) {
    const auto layout = geometry_detail::parse(front);
    if (back.empty() || back.size()%4 || back.size() > geometry_detail::max_bytes)
        throw std::runtime_error("invalid_geometry_half_size");
    if (constants_dqw > (layout.trailer - layout.constants)/16)
        throw std::runtime_error("invalid_geometry_constant_size");
    const size_t count = size_t(constants_dqw)*16;
    const auto end = layout.back_offset() + back.size();
    const auto moved = count ? (end+15) & ~size_t{15} : end;
    if (moved + count > geometry_detail::max_bytes)
        throw std::runtime_error("geometry_fusion_size_limit");
    std::vector<uint8_t> result(moved+count);
    std::copy_n(front.begin(),layout.prefix,result.begin());
    for (size_t i = layout.prefix; i < layout.back_offset(); i += 4)
        geometry_detail::store(result,i,0xbf800000u); // S_NOP
    std::copy(back.begin(),back.end(),result.begin()+layout.back_offset());
    if (count) {
        geometry_detail::relocate(result,front.first(layout.prefix),layout.constants,moved,count);
        std::copy_n(front.begin()+layout.constants,count,result.begin()+moved);
    }
    return result;
}

inline std::array<uint32_t,2> fuse_geometry_resources(uint32_t front1, uint32_t front2,
                                                       uint32_t back1, uint32_t back2) {
    constexpr uint32_t vgpr = 63, components = 3u << 29, mode = 3u << 16;
    constexpr uint32_t user_lds = (31u << 1) | (1u << 27) | (1u << 18);
    const auto lanes = std::max(front1 & vgpr,back1 & vgpr);
    const auto total = [](uint32_t a, uint32_t b) {
        return 4*((a & 63)+1) + 8*(b >> 28);
    };
    const auto [small,large] = std::minmax({total(front1,front2),total(back1,back2)});
    // The pinned GS merge scales the biased total difference by 64.
    const auto shared = large > 4*(lanes+1) ? (large-small+7)/64 : 0;
    return {(back1 & ~(components | vgpr)) | lanes | std::max(front1 & components,back1 & components),
            (back2 & ~(0xf0000000u | user_lds | mode)) | (front2 & user_lds) |
                std::max(front2 & mode,back2 & mode) | (shared << 28)};
}
}
