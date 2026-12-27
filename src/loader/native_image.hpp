#pragma once

#include "loader/module.hpp"
#include <cstring>
#include <stdexcept>

namespace ps5::loader {
// The loader has already rejected opaque records. Only the ELF header and
// program table use this base. Segment offsets are physical file offsets.
inline bool native_image(const Module& m) {
    return (m.module_kind == "elf" && !m.elf_offset && !m.wrapper_records) ||
           (m.module_kind == "self" && m.wrapper_records && m.wrapper_records <= 256 &&
            m.elf_offset == 32u + m.wrapper_records * 32u);
}

// Verify the logical p_offset against its containing PT_LOAD before using
// the record's physical bytes. Wrapped segments need not be contiguous.
inline uint64_t native_backing(const Module& m, std::span<const uint8_t> file, uint64_t vaddr,
                               uint64_t size, uint64_t logical, const char* error) {
    auto get = [&](uint64_t at, auto value) {
        if (at > file.size() || sizeof(value) > file.size() - at) throw std::runtime_error(error);
        std::memcpy(&value, file.data() + at, sizeof(value));
        return value;
    };
    if (!native_image(m)) throw std::runtime_error(error);
    const auto table = get(m.elf_offset + 32, uint64_t{});
    if (table > file.size() - m.elf_offset ||
        m.program_headers > (file.size() - m.elf_offset - table) / 56) throw std::runtime_error(error);
    size_t load = 0;
    for (size_t i = 0; i < m.program_headers; ++i) {
        const auto ph = m.elf_offset + table + i * 56;
        if (get(ph, uint32_t{}) != 1) continue;
        if (load >= m.segments.size()) break;
        const auto& s = m.segments[load++];
        if (vaddr < s.vaddr || size > s.filesz || vaddr - s.vaddr > s.filesz - size) continue;
        const auto delta = vaddr - s.vaddr;
        if (get(ph + 16, uint64_t{}) != s.vaddr || get(ph + 32, uint64_t{}) != s.filesz ||
            logical < delta || get(ph + 8, uint64_t{}) != logical - delta ||
            s.offset > file.size() || s.filesz > file.size() - s.offset) break;
        return s.offset + delta;
    }
    throw std::runtime_error(error);
}
}
