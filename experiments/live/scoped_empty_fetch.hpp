#pragma once

#include "gpu/shader/program_sections.hpp"
#include <optional>

namespace ps5::runtime::live_profile::resource_detail {
// A missing or unsupported fetch layout is not evidence of an empty bank.
// Call only for a verified primitive registration. Retain its resource
// controls so later SH writes must still agree at the draw.
inline std::optional<std::array<gpu::Word,2>> empty_primitive_fetch(
        const gpu::Resource& header, gpu::Word low, gpu::Word high) {
    using namespace gpu::program_detail;
    if (!header.address || header.address % 8 || header.bytes.size() < 96 ||
        header.bytes.size() > 65536 || header.address > (gpu::Address{1} << 48) - header.bytes.size() ||
        header.bytes[90] != 2 ||
        !relocated_program(header,0xc8,low,high,Sections::indexed)) return {};
    auto read = [&](size_t pos, unsigned bytes) { return read_field(header,pos,bytes); };
    if (read(80,4) || !read(8,8)) return {};
    const auto user = read(8,8) - header.address;
    // No indirect user data, eleven absent direct offsets, no sharp tables.
    if (read(user+40,4) || read(user+44,2) != 11 || read(user+46,8)) return {};
    const auto direct = read(user,8) - header.address;
    for (size_t i = 0; i < 11; ++i)
        if (read(direct+2*i,2) != 0xffff) return {};

    std::array<gpu::Word,2> controls{};
    bool seen[2]{};
    const auto sh = read(32,8) - header.address;
    for (size_t i = 0; i < header.bytes[92]; ++i) {
        const auto pos = sh + 8*i;
        const auto reg = read(pos,4);
        if (reg != 0x8a && reg != 0x8b) continue;
        const auto index = reg - 0x8a;
        if (seen[index]) return {};
        seen[index] = true;
        controls[index] = gpu::Word(read(pos+4,4));
    }
    // Same supported primitive flags as scoped_chain_state, zero user SGPRs.
    if (!seen[0] || !seen[1] || controls[1] != 0x30000) return {};
    return controls;
}
}
