#pragma once

#include "services/scoped_ampr.hpp"
#include <algorithm>
#include <cstring>
#include <vector>

namespace ps5::services {
// ps5rs libSceAmpr. Order matches the named bindings in scoped_ampr_marker.
inline constexpr std::array<std::string_view, 16> scoped_ampr_marker_nids{
    "4UkZbYKVF7c", "GmOguNIsuKk", "tNn5WBkta60", "pFQ9UHpO52s",
    "mv0O8Zg0woU", "dXPaz65HNmk", "f12ObAMEi9A", "4quckD2y7Pg", "sWbST0oQKsc",
    "NNIZ-FMyz3M", "Xp85BP3+BBI", "pbnNnahE8vk", "0RdLmAh7WVo",
    "3OfeY4pzDV0", "VGkEj4d6-Kg", "tmfr97+ED5I"
};

// AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp. Both forms carry diagnostics
// only. Never treat a payload word as the start of a new operation.
inline size_t ampr_marker_size(std::span<const uint8_t> commands) {
    if (commands.size() < 4) return 0;
    uint32_t op{}, size{};
    std::memcpy(&op, commands.data(), 4);
    if ((op & 0xffff00ffu) == 0x5452000fu) {
        size = 4 * (1 + ((op >> 8) & 15));
    } else if (op >= 10 && op <= 12) {
        if (commands.size() >= 8) std::memcpy(&size, commands.data() + 4, 4);
        if (size > commands.size()) throw std::runtime_error("truncated_apr_command");
        if ((size & 7) || (op == 11 ? size != 8 : size < 16))
            throw std::runtime_error("invalid_apr_marker");
        if (op != 11 && !std::memchr(commands.data() + 8, 0, size - 8))
            throw std::runtime_error("invalid_apr_marker");
    } else return 0;
    if (size > commands.size()) throw std::runtime_error("truncated_apr_command");
    return size;
}

namespace ampr_detail {
// Copy through the terminating NUL, including when it is the last mapped
// byte. Fall back to one byte when a larger probe straddles a boundary.
inline bool marker_text(cpu::GuestMemory& memory, uint64_t src, std::vector<uint8_t>& packet) {
    constexpr size_t limit = 32u << 20;
    std::array<uint8_t, 256> scratch;
    for (size_t left = limit; left;) {
        auto chunk = std::span(scratch).first(std::min(left, scratch.size()));
        if (!valid(src, chunk.size()) || memory.read(src, chunk) != cpu::CopyResult::ok) {
            chunk = chunk.first(1);
            if (!src || memory.read(src, chunk) != cpu::CopyResult::ok) return false;
        }
        const auto end = std::ranges::find(chunk, 0);
        packet.insert(packet.end(), chunk.begin(), end);
        if (end != chunk.end()) {
            packet.resize((packet.size() + 8) & ~size_t{7});
            return true;
        }
        if (src > UINT64_MAX - chunk.size()) return false;
        src += chunk.size();
        left -= chunk.size();
    }
    return false;
}
}

// AnyPS5 libSceAmpr/Export.cpp 246-296,585-627,672-697,797-851.
// Retain the scoped runtime's fixed guest allocation and atomic publication.
inline uint64_t scoped_ampr_marker(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace ampr_detail;
    const auto& [marker, make_nop, nop, data, pop, push, push_color, set, set_color,
                 m_nop, m_data, m_pop, m_push, m_push_color, m_set, m_set_color] = scoped_ampr_marker_nids;
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, busy = 0x80020010, perm = 0x80020001;
    if (nid == m_pop) return 8;
    if (nid == m_nop || nid == m_data) {
        const auto words = uint32_t(r.rdi);
        return words && words <= 16 ? words * 4 : invalid;
    }
    std::vector<uint8_t> packet(8);
    if (nid == m_push || nid == m_push_color || nid == m_set || nid == m_set_color)
        return r.rdi && marker_text(memory, r.rdi, packet) ? packet.size() : invalid;
    if (std::ranges::find(scoped_ampr_marker_nids, nid) == scoped_ampr_marker_nids.end())
        throw std::runtime_error("unsupported_ampr_call");
    if (!r.rdi) return invalid;
    Buffer b;
    if (!valid(r.rdi, sizeof(b)) || memory.read(r.rdi, bytes(b)) != cpu::CopyResult::ok) return fault;
    auto next = b;
    auto read = [&](uint64_t src, std::span<uint8_t> dst) {
        return valid(src, dst.size()) && memory.read(src, dst) == cpu::CopyResult::ok;
    };
    uint32_t length;
    if (nid == make_nop || nid == nop || nid == data) {
        if (!b.base) return perm;
        uint32_t header = 0x5452000f;
        if (nid == make_nop) {
            const auto n = uint32_t(r.rcx);
            if (n > (r.r8 ? 56u : 60u) || (n && !r.rdx)) return invalid;
            const auto start = r.r8 ? 8u : 4u;
            length = start + ((n + 3) & ~3u);
            packet.resize(length);
            if (r.r8 && !read(r.r8, std::span(packet).subspan(4, 4))) return fault;
            if (n && !read(r.rdx, std::span(packet).subspan(start, n))) return fault;
            header |= (r.rsi & 15) << 12;
        } else {
            const auto words = uint32_t(r.rsi);
            if (nid == data ? words > 15 : (!words || words > 16)) return invalid;
            // WithData counts payload words. Plain Nop counts the header too.
            length = 4 * (words + (nid == data));
            const bool copy = nid == data && r.rdx && words;
            packet.resize(copy ? length : 4);
            if (copy && !read(r.rdx, std::span(packet).subspan(4))) return fault;
        }
        header |= (length / 4 - 1) << 8;
        std::memcpy(packet.data(), &header, 4);
    } else {
        const uint32_t type = nid == marker ? uint32_t(r.rsi) :
                              nid == pop ? 3 : nid == push || nid == push_color ? 2 : 1;
        if (type == 5 || type == 6) {
            uint32_t color;
            if (!r.rcx) return invalid;
            if (!read(r.rcx, bytes(color))) return fault;
        } else if (!type || type > 3) return invalid;
        if (type != 3) {
            const auto src = nid == marker ? r.rdx : r.rsi;
            if (!src) return invalid;
            if (!marker_text(memory, src, packet)) return fault;
        }
        if (!b.base) return perm;
        length = uint32_t(packet.size());
        const uint32_t opcode = type == 3 ? 11 : type & 1 ? 12 : 10;
        std::memcpy(packet.data(), &opcode, 4);
        std::memcpy(packet.data() + 4, &length, 4);
        next.recording |= 4;
    }
    if (length > b.size || b.offset > b.size - length) return busy;
    if (b.count >= 0x7fffffff) return invalid;
    if (b.base > UINT64_MAX - b.offset) return fault;
    const auto dst = b.base + b.offset;
    if (!valid(dst, length) || (dst <= r.rdi + sizeof(b) - 1 && r.rdi <= dst + (length - 1))) return fault;
    next.offset += length;
    ++next.count;
    // Payload may exceed publish()'s fixed scratch. While paused, write the
    // small descriptor first so only that descriptor needs a rollback copy.
    if (memory.write(r.rdi, bytes(next)) != cpu::CopyResult::ok) return fault;
    if (memory.write(dst, packet) == cpu::CopyResult::ok) return 0;
    if (memory.write(r.rdi, bytes(b)) != cpu::CopyResult::ok) throw std::runtime_error("ampr_rollback_failed");
    return fault;
}
}
