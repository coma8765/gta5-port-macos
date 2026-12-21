#pragma once

#include "gpu/commands.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <istream>
#include <vector>

namespace ps5::gpu::realtime_relocation {

// Narrow certificates for pinned GFX1010 fragment binaries. The digest is
// SHA-256 of the little-endian instruction stream, entry through S_ENDPGM
// inclusive. A changed instruction (including a branch) needs a new audit.
// Disassemble with llvm-mc --disassemble -triple=amdgcn-amd-amdhsa
// -mcpu=gfx1010 -mattr=+wavefrontsize64,-wavefrontsize32. Track the *incoming*
// s28:s29 pair through branches, stopping at a dominating overwrite. Only
// constant-offset s_load_dwordx4/x8 reads rooted in this pair are permitted.
struct Certificate {
    size_t code_bytes;
    size_t table_bytes;
    std::string sha256;
};

// This is a trusted local compiler audit supplied explicitly by the operator,
// never inferred from a pack, guest bytes or alias history. Fail closed on an
// unsupported schema or any incomplete or malformed record.
inline std::vector<Certificate> read_certificates(std::istream& input) {
    std::string schema;
    if (!(input >> schema) || schema != "gfx1010-srt-v1") return {};
    std::vector<Certificate> result;
    while (input >> std::ws && !input.eof()) {
        Certificate c{};
        if (result.size() >= 128 || !(input >> c.code_bytes >> c.table_bytes >> c.sha256) ||
            c.code_bytes < 4 || c.code_bytes > 65536 || c.code_bytes % 4 ||
            !c.table_bytes || c.table_bytes > 128 || c.table_bytes % 4 ||
            c.sha256.size() != 64 || c.sha256.find_first_not_of("0123456789abcdef") != std::string::npos)
            return {};
        result.push_back(std::move(c));
    }
    return input.bad() ? std::vector<Certificate>{} : result;
}

inline bool covers_table(size_t required, size_t bytes, Word mode) {
    return required && mode == 0x3c && bytes >= required && bytes <= 128;
}

inline bool packed_selectors(std::span<const uint8_t> selectors) {
    constexpr std::array<uint8_t, 8> packed{0, 0, 0, 0, 1, 0, 0, 0};
    return std::ranges::equal(selectors, packed);
}
} // namespace ps5::gpu::realtime_relocation
