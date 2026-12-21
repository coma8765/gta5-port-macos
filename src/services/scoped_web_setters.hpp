#pragma once

#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs libSceNpCppWebApi. AnyPS5 7251c7a8 Export.cpp:27-46, 153-157,
// 1142-1147, 4173-4186 and 7915-7947. The session/leaderboard setters
// take scalar references. Cloud labels take the value by register instead.
inline constexpr std::array<std::string_view, 18> web_setter_nids{
    "SyilEZ5n3wU", "+oqyRiwxW18", "bCCKHTeKetw", "GzqrUd4brhA", // max spectators
    "SQMjAiGtsiI", "63mPNKdUOZY", "fqF2T3M8uxk", "puesPxZFDaQ", // user types, join state
    "8C36kDPJiS0", "pBSgMrf0tnM", "wJWqKZOj4Ts",                 // swap, group, account ID
    "vx4I6uMoiww", "m5DU6GnjSlo",                               // leaderboard labels
    "9KX8MktrvHA", "Uy+spyud5AY", "yU4-BCjWhHo",               // cloud labels
    "kWH76XkadNY", "cxh9Tu8zj+0"                                // parameter text checks
};

inline uint64_t scoped_web_setters(std::string_view nid, cpu::GuestMemory& memory,
                                   const cpu::Registers& r) {
    static_assert(std::endian::native == std::endian::little);
    const auto& [max1, max2, max3, max4, joinable, invitable, join1, join2, swap, group, account,
                 label1, label2, cloud1, cloud2, cloud3, container_ids, operation_id] = web_setter_nids;
    auto address = [](uint64_t base, size_t offset, size_t bytes) {
        if (!base || base > UINT64_MAX - offset - (bytes - 1))
            throw std::runtime_error("invalid_web_setter_address");
        return base + offset;
    };
    auto read = [&](uint64_t base, size_t offset, size_t bytes) {
        uint64_t word{};
        if (memory.read(address(base, offset, bytes),
                        {reinterpret_cast<uint8_t*>(&word), bytes}) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_web_setter_value");
        return word;
    };
    auto write = [&](uint64_t base, size_t offset, size_t bytes, uint64_t value) {
        // Stage the complete scalar and presence flag, including for aliased inputs.
        std::array<uint8_t, 9> field{};
        std::memcpy(field.data(), &value, bytes);
        field[bytes] = 1;
        if (memory.write(address(base, offset, bytes + 1),
                         std::span(field).first(bytes + 1)) != cpu::CopyResult::ok)
            throw std::runtime_error("unwritable_web_setter_model");
    };
    if (nid == container_ids || nid == operation_id) {
        if (!read(r.rdi, 8, 8)) return 0x80553502;
        return r.rsi ? 0 : 0x80553503;
    }
    if (nid == cloud1 || nid == cloud2 || nid == cloud3) {
        if (auto data = read(r.rdi, 8, 8))
            write(data, nid == cloud1 ? 0x24 : nid == cloud2 ? 0x74 : 0x84, 4, r.rsi);
        return 0;
    }
    size_t offset;
    if (nid == max1 || nid == max2) offset = 0x14;
    else if (nid == max3 || nid == max4 || nid == group) offset = 0x18;
    else if (nid == joinable) offset = 0x70;
    else if (nid == invitable) offset = 0x78;
    else if (nid == join1 || nid == join2) offset = 0x74;
    else if (nid == swap) offset = 0x119;
    else if (nid == account) offset = 0x10;
    else if (nid == label1) offset = 0x28;
    else if (nid == label2) offset = 0x44;
    else throw std::runtime_error("unsupported_web_setter");
    const size_t bytes = nid == swap ? 1 : nid == account ? 8 : 4;
    const auto value = read(r.rsi, 0, bytes);
    write(r.rdi, offset, bytes, value);
    return nid == label1 || nid == label2 ? 0 : value;
}
}
