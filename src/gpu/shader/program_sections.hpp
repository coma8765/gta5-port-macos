#pragma once

#include "gpu/submission.hpp"

namespace ps5::gpu::program_detail {
// The caller has checked the fixed header, allocation size and stage.
// Each variable section is validated before reading any of its fields.
inline Address read_field(const Resource& r, size_t pos, unsigned bytes) {
    Address value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= Address(r.bytes[pos+i]) << (8*i);
    return value;
}

enum class Sections { profiled, indexed };

inline bool relocated_program(const Resource& r, Word reg, Word low, Word high, Sections policy) {
    const auto size = r.bytes.size();
    if (size < 96) return false;
    auto read = [&](size_t at, unsigned n) { return read_field(r, at, n); };
    // Six top-level sections and five optional user-data arrays. An empty
    // section may point just past the end of the allocation.
    std::array<std::pair<size_t,size_t>,11> ranges{};
    size_t used = 0;
    auto section = [&](size_t field, Address bytes, unsigned alignment) {
        const auto pointer = read(field, 8);
        if (!pointer && !bytes) return true;
        if (pointer < r.address || pointer % alignment) return false;
        const auto start = pointer - r.address;
        if (start < 96 || start > size || bytes > size - start) return false;
        if (policy == Sections::profiled && start <= field) return false;
        if (bytes) {
            for (size_t i = 0; i < used; ++i)
                if (start < ranges[i].second && ranges[i].first < start + bytes) return false;
            ranges[used++] = {start, start + bytes};
        }
        return true;
    };
    const auto user = read(8,8);
    const unsigned count = r.bytes[92];
    if (count < 2 || (!user && policy == Sections::profiled) ||
        !section(8, user ? 56 : 0, 8) || !section(24, 8 * r.bytes[91], 4) ||
        !section(32, 8 * count, 4) || !section(40, read(88,2), 4) ||
        !section(48, 4 * read(80,4), 4) || !section(56, 4 * read(86,2), 4))
        return false;
    if (user) {
        const auto offset = user - r.address;
        for (unsigned i = 0; i < 5; ++i)
            if (!section(offset + 8*i, 2 * read(offset + 44 + 2*i, 2), 2)) return false;
    }

    // Exactly one adjacent LO/HI pair, including every flag bit in HI.
    const auto sh = read(32,8) - r.address;
    bool found = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto pos = sh + 8*i;
        const auto slot = read(pos,4);
        if (slot == reg + 1) return false;
        if (slot != reg) continue;
        if (found || i+1 >= count || read(pos+8,4) != reg + 1 ||
            read(pos+4,4) != low || read(pos+12,4) != high) return false;
        found = true;
        ++i;
    }
    return found;
}
}
