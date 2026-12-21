#pragma once

#include "scoped_packets.hpp"
#include "scoped_patch.hpp"
#include "gpu/submission.hpp"

#include <string_view>

namespace ps5::runtime::live_profile {
inline constexpr std::array<std::string_view, 9> scoped_info_nids{
    "w6Dj1VJt5qY", "K2mciNVxUCE", "n8vgpaQg6dA", "-DtvmQ-tgEA", "dolOmWH+huQ",
    "Lkf86B98qPc", "MlEw1feXcjg", "J8YCgfKAMQs", "T9fjQIINoeE"};

namespace scoped_info_detail {
// AnyPS5 7251c7a8 libSceAgc/Misc/src/PacketInfo.cpp and
// Predication/src/Predication.cpp. Only range traversal skips type 2.
inline bool short_nop(uint32_t header) { return (header & 0x3fffff00u) == 0x3fff1000u; }

inline uint32_t packet_size(uint32_t header) {
    if (header >> 30 != 3) throw std::runtime_error("invalid_agc_packet_type");
    return short_nop(header) ? 1 : ((header >> 16) & 0x3fff) + 2;
}

inline uint64_t predicate_range(cpu::Engine& engine, uint64_t start, uint64_t end, uint32_t bit) {
    if (bit > 1 || !start || (start | end) % 4 || start > end ||
        end - start > gpu::max_submission_words * 4)
        throw std::runtime_error("invalid_agc_predication_range");
    struct Header { uint64_t address; uint32_t word; };
    std::vector<Header> patches;
    for (auto at = start; at < end;) {
        const auto word = patch_detail::read<1>(engine, at)[0];
        if (word >> 30 == 2 || short_nop(word)) {
            at += 4;
            continue;
        }
        const auto bytes = packet_size(word) * 4;
        if (bytes > end - at) throw std::runtime_error("invalid_agc_predication_range");
        patches.push_back({at, word});
        at += bytes;
    }
    // Only headers are writable operands. Restore earlier ones if a later
    // GuestMemory write fails its whole-range permission check.
    size_t done = 0;
    try {
        for (const auto& p : patches) {
            patch_detail::store(engine, p.address, (p.word & ~1u) | bit);
            ++done;
        }
    } catch (...) {
        bool restored = true;
        while (done) {
            const auto& p = patches[--done];
            try { patch_detail::store(engine, p.address, p.word); }
            catch (...) { restored = false; }
        }
        if (!restored) throw std::runtime_error("agc_predication_rollback_failed");
        throw;
    }
    return 0;
}

// Misc/src/ShaderFusion.cpp (unversioned entry), SceShaders.hpp and
// Shader/include/ShaderConstants.hpp. Copy the complete guest headers.
// SizeAlign::m_align receives only its low 32 bits in this ABI.
inline uint64_t fused_size(cpu::Engine& engine, const cpu::Registers& r) {
    auto header = [&](uint64_t at) {
        std::array<uint8_t, 96> bytes{};
        if (!at || at > UINT64_MAX - bytes.size() ||
            engine.memory().read(at, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_agc_shader_half");
        return bytes;
    };
    const auto front = header(r.rsi), back = header(r.rdx);
    constexpr size_t type = 90, sh_count = 92;
    if (!((front[type] == 4 && back[type] == 6) || (front[type] == 5 && back[type] == 7)))
        return 0x8a6c0008u;
    if (!r.rdi || r.rdi > UINT64_MAX - 12) throw std::runtime_error("invalid_agc_size_output");
    return patch_detail::store(engine, r.rdi, std::array<uint32_t, 3>{8u * back[sh_count], 0, 4});
}

// Patch/src/QueueEndOfPipeAction.cpp. These three operations only patch
// RELEASE_MEM. EVENT_WRITE_EOP supports the separate address patch.
inline uint64_t patch_release(cpu::Engine& engine, std::string_view nid, const cpu::Registers& r) {
    const auto p = patch_detail::read<8>(engine, r.rdi);
    if (p[0] != 0xc0064900) throw std::runtime_error("invalid_agc_release_packet");
    if (nid == scoped_info_nids[6]) {
        const auto select = p[2] >> 29;
        if (((p[2] >> 24) & 7) == 4) {
            if (r.rsi || p[3] || p[4]) throw std::runtime_error("invalid_agc_release_data");
        } else if (select == 5) {
            if (r.rsi) throw std::runtime_error("invalid_agc_release_data");
            return 0;
        }
        if (select == 1 && r.rsi > UINT32_MAX) throw std::runtime_error("invalid_agc_release_data");
        return patch_detail::store(engine, r.rdi + 20, r.rsi);
    }
    if (nid == scoped_info_nids[7]) {
        uint32_t gcr = uint16_t(r.rsi);
        if (gcr > 0xfff) throw std::runtime_error("invalid_agc_release_gcr");
        if ((gcr & 0x300) == 0x100) gcr |= 0x200;
        return patch_detail::store(engine, r.rdi + 4, (p[1] & ~0xfff000u) | (gcr << 12));
    }
    const uint32_t action = uint8_t(r.rsi);
    if (action > 0x3f) throw std::runtime_error("invalid_agc_release_action");
    return patch_detail::store(engine, r.rdi + 4,
                               (p[1] & ~0xf3fu) | action | (action >= 0x2f ? 0x600u : 0x500u));
}
}

inline uint64_t scoped_info(cpu::Engine& engine, std::string_view nid,
                            const cpu::Registers& r, ScopedStackBounds stack) {
    const auto& ids = scoped_info_nids;
    if (nid == ids[0] || nid == ids[5]) {
        const auto word = patch_detail::read<1>(engine, r.rdi)[0];
        const auto size = scoped_info_detail::packet_size(word);
        if (nid == ids[5]) return size;
        if (uint32_t(r.rsi) > 1) throw std::runtime_error("invalid_agc_predication");
        return patch_detail::store(engine, r.rdi, (word & ~1u) | uint32_t(r.rsi));
    }
    if (nid == ids[1]) return scoped_nop(engine, r, stack);
    if (nid == ids[2]) return scoped_info_detail::predicate_range(engine, r.rdi, r.rsi, uint32_t(r.rdx));
    if (nid == ids[3]) {
        // Misc/src/Suspend.cpp only implements mode zero.
        if (uint32_t(r.rdi)) throw std::runtime_error("unsupported_agc_submit_mode");
        return 0;
    }
    if (nid == ids[4]) return scoped_info_detail::fused_size(engine, r);
    if (nid == ids[6] || nid == ids[7] || nid == ids[8])
        return scoped_info_detail::patch_release(engine, nid, r);
    throw std::runtime_error("unsupported_scoped_info_nid");
}
}
