#pragma once

#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <vector>

namespace gpu {
using Word = std::uint32_t;
using Address = std::uint64_t;
using Snapshot = std::map<Address, Word>;

struct Error {
    const char* reason;
    std::size_t offset;
    Address address = 0;
    std::size_t bytes = 0;
};

struct Packet {
    std::size_t offset;
    Word opcode;
    std::span<const Word> payload;
};

// Validate the entire stream before dereferencing any external address.
inline std::vector<Packet> packets(std::span<const Word> words) {
    std::vector<Packet> result;
    for (std::size_t i = 0; i < words.size();) {
        const Word header = words[i];
        if ((header >> 30) != 3) throw Error{"expected_type3", i};
        const auto length = 2 + ((header >> 16) & 0x3fff);
        if (length > words.size() - i) throw Error{"truncated_packet", i};
        result.push_back({i, (header >> 8) & 0xff, words.subspan(i + 1, length - 1)});
        i += length;
    }
    return result;
}

struct Table {
    Address address;
    std::vector<Word> pairs;
};

// Only the observed 0x64 indexed pair layout is supported. The interpretation
// of the register space on PS5 is a separate question.
inline Table lookup(const Packet& p, const Snapshot& memory) {
    const auto w = p.payload;
    if (p.opcode != 0x64 || w.size() != 4 || w[2] != 0x80000000 || (w[0] & 3) ||
        !w[3] || w[3] > 0x3fff)
        throw Error{"unsupported_table", p.offset};
    Table table{(Address(w[1]) << 32) | w[0], {}};
    const std::size_t bytes = 8 * w[3];
    if (table.address > std::numeric_limits<Address>::max() - (bytes - 1))
        throw Error{"range_overflow", p.offset, table.address, bytes};
    for (std::size_t i = 0; i < bytes; i += 4) {
        const auto it = memory.find(table.address + i);
        if (it == memory.end())
            throw Error{"missing_range", p.offset, table.address + i, bytes - i};
        table.pairs.push_back(it->second);
    }
    return table;
}

struct Move {
    Word vdst;
    Word literal;
};

inline Move literal_move(std::span<const Word> code) {
    if (code.size() < 2) throw Error{"truncated_shader", 0};
    // RDNA 2 VOP1, opcode 1, SRC0 = literal. Only VDST may vary.
    if ((code[0] & 0xfe01ffff) != 0x7e0002ff) throw Error{"unsupported_shader", 0};
    return {(code[0] >> 17) & 0xff, code[1]};
}
} // namespace gpu
