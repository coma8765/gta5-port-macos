#pragma once

#include "gpu/scalar_views.hpp"
#include "gpu/submission.hpp"

#include <optional>
#include <span>

namespace ps5::runtime::live_profile {
// GFX1010 fields checked with llvm-mc -triple=amdgcn-amd-amdhsa -mcpu=gfx1010
// -show-encoding. The span begins at the verified entry. Metadata following
// S_ENDPGM in the same allocation is outside the straight-line program.
inline bool decode_scoped_image_store(std::span<const uint32_t> code) {
    if (code.size() < 15) return false;
    // V_LSHL_ADD_U32 computes (group << 3) + local with no modifiers.
    const auto coordinate = [&](size_t pc, uint32_t axis) {
        const auto operands = code[pc + 1];
        return (code[pc] >> 8) == 0xd74600 && (code[pc] & 255) == 4 + axis &&
               (operands & 511) == 12 + axis && ((operands >> 9) & 511) == 128 + 3 &&
               (operands >> 18) == 256 + axis;
    };
    const auto move = [](uint32_t op, uint32_t dst, uint32_t src) {
        return (op & 0xfe01fe00u) == 0x7e000200u &&
               ((op >> 17) & 255) == dst && (op & 511) == src;
    };
    if (!coordinate(0, 0) || !coordinate(4, 1) || !move(code[6], 6, 14)) return false;

    // S_BUFFER_LOAD_DWORDX4 s[16:19], s[8:11], null, offset zero.
    if ((code[2] >> 13) != (0xf4280000u >> 13) || (code[2] & 63) != 8 / 2 ||
        ((code[2] >> 6) & 127) != 16 || code[3] != (125u << 25)) return false;
    if (code[7] != 0xbf8cc07fu) return false; // S_WAITCNT lgkmcnt(0)
    for (uint32_t lane = 0; lane < 4; ++lane)
        if (!move(code[8 + lane], lane, 16 + lane)) return false;

    // IMAGE_STORE v[0:3], v[4:6], s[0:7], dmask XYZW, 2D array.
    return (code[12] >> 12) == 0xf0200 && ((code[12] >> 8) & 15) == 15 &&
           (code[12] & 255) == (5u << 3) && code[13] == 4 && code[14] == 0xbf810000u;
}

// user begins at COMPUTE_USER_DATA_0. This plans the scalar input only.
// Grid, destination layout and memory ownership are the caller's proofs.
inline std::optional<gpu::BufferRange> scoped_image_store_input(
    std::span<const uint32_t> code, std::span<const uint32_t> user) {
    if (!decode_scoped_image_store(code)) return std::nullopt;
    if (user.size() < 12) throw gpu::Error{"missing_compute_user_data", 0};
    const gpu::Float4Buffer constants(user.subspan(8, 4), 1);
    return gpu::BufferRange{constants.load_address<4>(0), 4 * sizeof(uint32_t)};
}
}
