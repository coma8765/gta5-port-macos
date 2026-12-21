#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libSce{GameLiveStreaming,NpSessionSignaling,ErrorDialog}.txt.
inline constexpr std::array<std::string_view, 2> scoped_voice_nids{"U8IfNl6-Css", "ATRGkmbolVM"};
inline constexpr std::array<std::string_view, 4> scoped_stream_nids{
    "kvYEw2lBndk", "9yK6Fk8mKOQ", "OIIm19xu+NM", "lK8dLBNp9OE"
};
inline constexpr std::array<std::string_view, 2> scoped_signaling_nids{"ysmw6J-P8Ak", "CqJuNXo5yiM"};
inline constexpr std::array<std::string_view, 1> scoped_error_nids{"I88KChlynSs"};

inline constexpr std::array<std::string_view, 10> scoped_voice_extra_nids{
    "kLU6hhXsa2A", "lvNClhNHzxI", "iqQQW2cBmWU", "kE0kdvcHTiY", "H4zqFaDhHW4",
    "j9Xt85krooc", "eZu2RP0Ma3w", "PWokFqab5q4", "F7wS7FbfumQ", "SpxLratrO1Q"
};
inline constexpr std::array<std::string_view, 5> scoped_signaling_extra_nids{
    "r4XacqHvkn4", "cQkBH-pXhF0", "Z9Q9LzQDXf0", "yJw2m6UWDYU", "n1fn2KFeLDA"
};
inline constexpr std::array<std::string_view, 1> scoped_error_extra_nids{"M2ZF-ClLhgY"};

// AnyPS5 7251c7a8, the corresponding Export.cpp and include/Api.hpp files.
// No network, microphone, UI, or host device access. The
// caller gates module availability and calls reset on the final unload.
class ScopedOptional {
    bool stream_ready{}, error_ready{}, voice_ready{};
    uint64_t signaling_pool{}; // A successfully initialized pool is always nonzero.
    static constexpr uint32_t invalid_stream = 0x80a00002, stream_duplicate = 0x80a00003,
                              stream_uninitialized = 0x80a00004;

    bool error_open{};
    struct Voice {
        uint32_t limit{};
        bool local{};
        std::array<bool, 15> remote{};
        // Zero denotes a free connection. A live slot holds remote ID + 1.
        std::array<uint8_t, 15> connections{};
        std::array<uint32_t, 4> attributes{};

        template<class A> void checkpoint(A& ar) {
            ar(limit, local, remote, connections, attributes);
        }

        uint32_t dispatch(std::string_view nid, cpu::GuestMemory& mem, const cpu::Registers& r) {
            const auto& [connect, create_local, create_remote, delete_local, delete_remote,
                         disconnect, get, read, set, write] = scoped_voice_extra_nids;
            constexpr uint32_t invalid = 0x804e0902, full = 0x804e0907;
            if (limit != 7 && limit != 15) throw std::runtime_error("invalid_voice_limit");
            const uint32_t id = r.rdi, arg = r.rsi, peer = r.rdx;
            auto put = [&](uint64_t addr, uint32_t word) {
                return addr && addr <= UINT64_MAX - 3 &&
                    mem.write(addr, std::bit_cast<std::array<uint8_t, 4>>(word)) == cpu::CopyResult::ok;
            };
            auto exhausted = [&] { return put(r.rdi, UINT32_MAX) ? full : invalid; };
            if (nid == create_local) {
                if (local || arg == UINT32_MAX) return exhausted();
                if (!put(r.rdi, 0)) return invalid;
                local = true;
                attributes = {0x3f800000, 0, 0x3f800000, 0};
                return 0;
            }
            if (nid == delete_local) {
                if (!local || id) return invalid;
                local = false;
                return 0;
            }
            if (nid == create_remote || nid == connect) {
                if (!r.rdi) return invalid;
                if (nid == connect) {
                    if (arg || peer >= limit) return invalid;
                    if (!local || !remote[peer]) throw std::runtime_error("unsupported_voice_missing_port");
                }
                for (uint32_t i = 0; i < limit; ++i) {
                    if (nid == connect ? connections[i] != 0 : remote[i]) continue;
                    if (!put(r.rdi, i)) return invalid;
                    if (nid == connect) connections[i] = uint8_t(peer + 1);
                    else remote[i] = true;
                    return 0;
                }
                return exhausted();
            }
            if (id >= limit) return invalid;
            if (nid == disconnect) {
                connections[id] = 0;
                return 0;
            }
            if (nid == delete_remote) {
                if (!remote[id]) return invalid;
                remote[id] = false;
                auto it = std::ranges::find(connections, id + 1);
                if (it != connections.end()) *it = 0;
                return 0;
            }
            if (nid == read || nid == write) {
                if (!connections[id] || !r.rsi || !r.rdx) return invalid;
                return nid == write || put(r.rdx, 0) ? 0 : invalid;
            }
            // libSceVoice/Export.cpp: volumes, mute flags and disconnected
            // attribute 1001. The two remaining device backends are absent.
            constexpr std::array<unsigned, 9> sizes{4,1,4,1,0,1,4,0,2};
            if (!local || id || !r.rdx || arg >= sizes.size() || !sizes[arg] ||
                uint32_t(r.rcx) != sizes[arg] || (nid == set && arg > 3)) return invalid;
            if (arg == 6 || arg == 8) throw std::runtime_error("unsupported_voice_device_attribute");
            std::array<uint8_t, 4> bytes{};
            const auto data = std::span(bytes).first(sizes[arg]);
            const bool valid = r.rdx <= UINT64_MAX - (data.size() - 1);
            if (nid == get) {
                if (arg < 4) bytes = std::bit_cast<decltype(bytes)>(attributes[arg]);
                return valid && mem.write(r.rdx, data) == cpu::CopyResult::ok ? 0 : 0x804e0805;
            }
            if (!valid || mem.read(r.rdx, data) != cpu::CopyResult::ok) return invalid;
            const auto word = std::bit_cast<uint32_t>(bytes);
            attributes[arg] = (arg & 1) ? uint32_t(word != 0) :
                ((word & 0x7f800000) == 0x7f800000 ? 0 : word);
            return 0;
        }
    } voice;

public:
    template<class A> void checkpoint(A& ar) { ar(stream_ready, error_ready, voice_ready, signaling_pool, voice, error_open); }

    void reset(uint64_t module_id) {
        if (module_id == 0x1b) { voice_ready = false; voice = {}; }
        if (module_id == 0x81) stream_ready = false;
        if (module_id == 0x112) signaling_pool = 0;
        if (module_id == 0xac) error_ready = error_open = false;
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [stream_init, stream_term, program_info, status2] = scoped_stream_nids;
        const auto& [signaling_init, signaling_term] = scoped_signaling_nids;
        // AnyPS5 7251c7a8 libSceVoiceQoS/Export.cpp:141–395. Guest handles only.
        if (nid == scoped_voice_nids[0]) {
            if (voice_ready) return 0x804e0905;
            const auto type = uint32_t(r.rdx);
            if (!r.rdi || uint32_t(r.rsi) != 0x40000 || (type != 0x20000000 && type != 0x10000000))
                return 0x804e0902;
            voice.limit = type == 0x10000000 ? 15 : 7;
            voice_ready = true;
            return 0;
        }
        if (nid == scoped_voice_nids[1]) {
            if (!voice_ready) return 0x804e0901;
            reset(0x1b);
            return 0;
        }
        if (std::ranges::count(scoped_voice_extra_nids, nid)) {
            if (!voice_ready) return 0x804e0901;
            return voice.dispatch(nid, memory, r);
        }
        if (nid == stream_init) {
            if (r.rdi != 0x4000) return invalid_stream;
            if (stream_ready) return stream_duplicate;
            stream_ready = true;
            return 0;
        }
        if (nid == stream_term) {
            if (!stream_ready) return stream_uninitialized;
            stream_ready = false;
            return 0;
        }
        if (nid == program_info || nid == status2) {
            if (!stream_ready) return stream_uninitialized;
            const auto write = [&](const auto& bytes) -> uint32_t {
                if (!r.rdi || r.rdi > UINT64_MAX - (bytes.size() - 1) ||
                    memory.write(r.rdi, bytes) != cpu::CopyResult::ok) return invalid_stream;
                return 0;
            };
            if (nid == program_info) {
                static constexpr std::array<uint8_t, 0x134c> empty_program{};
                return write(empty_program);
            }
            // Status2 starts with signed userId = -1. On-air, counts,
            // resolution, padding and reserved fields are all zero.
            static constexpr std::array<uint8_t, 72> inactive{0xff, 0xff, 0xff, 0xff};
            return write(inactive);
        }
        if (nid == signaling_init) {
            if (signaling_pool) return 0x80553302;
            std::array<uint8_t, 40> param{};
            if (!r.rdi || r.rdi > UINT64_MAX - (param.size() - 1) ||
                memory.read(r.rdi, param) != cpu::CopyResult::ok) return 0x80553303;
            const auto pool_size = std::bit_cast<std::array<uint64_t, 5>>(param)[1];
            if (!pool_size) return 0x80553303;
            signaling_pool = pool_size;
            return 0;
        }
        if (nid == signaling_term) {
            if (!signaling_pool) return 0x80553301;
            signaling_pool = 0;
            return 0;
        }
        if (std::ranges::count(scoped_signaling_extra_nids, nid)) {
            if (!signaling_pool) return 0x80553301;
            if (nid == scoped_signaling_extra_nids[0]) {
                std::array<uint8_t, 8> params{};
                if (!r.rsi || !r.rcx || !r.r8 || r.rcx > UINT64_MAX - 7 ||
                    memory.read(r.rcx, params) != cpu::CopyResult::ok) return 0x80553303;
            }
            if ((nid == scoped_signaling_extra_nids[3] && !r.rcx) ||
                (nid == scoped_signaling_extra_nids[4] && !r.rdx)) return 0x80553303;
            // No context creation import is bound in this offline provider.
            return 0x80553308;
        }
        if (nid == scoped_error_extra_nids[0]) {
            if (!error_ready || error_open) return 0x80ed0005;
            std::array<uint8_t, 16> param{};
            if (!r.rdi || r.rdi > UINT64_MAX - 15 || memory.read(r.rdi, param) != cpu::CopyResult::ok ||
                std::bit_cast<std::array<uint32_t, 4>>(param)[0] != param.size()) return 0x80ed0003;
            error_open = true;
            return 0;
        }
        if (nid == scoped_error_nids[0]) {
            if (error_ready) return 0x80ed0002;
            error_ready = true;
            return 0;
        }
        throw std::runtime_error("unsupported_optional_call");
    }
};
} // namespace ps5::services
