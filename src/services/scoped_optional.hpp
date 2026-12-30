#pragma once

#include "ps5/cpu.hpp"
#include "services/scoped_system_extra.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libSce{GameLiveStreaming,NpSessionSignaling,ErrorDialog,Rudp}.txt.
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
inline constexpr std::array<std::string_view, 3> scoped_signaling_plugin_nids{
    "r8mVMwlafF8", "9r7dM3puxMk", "OTilStjd9L8"}; // RequestPrepare, ActivateUser, GetLocalNetInfo
inline constexpr std::array<std::string_view, 7> scoped_signaling_extra_nids{
    "r4XacqHvkn4", "cQkBH-pXhF0", "Z9Q9LzQDXf0", "yJw2m6UWDYU", "n1fn2KFeLDA",
    "aBuX0PX-T7I", "GtuZGmN-tKw" // sceNpSessionSignalingCreateContext2, sceNpSessionSignalingCreateContext
};
inline constexpr std::array<std::string_view, 3> scoped_rudp_nids{"amuBfI-AQc4", "SUEVes8gvmw", "3hBvwqEwqj8"};
inline constexpr std::array<std::string_view, 3> scoped_error_extra_nids{
    "M2ZF-ClLhgY", "WWiGuh9XfgQ", "9XAxK2PMwk8"};

// AnyPS5 7251c7a8, the corresponding Export.cpp and include/Api.hpp files.
// No network, microphone, UI, or host device access. The
// caller gates module availability and calls reset on the final unload.
class ScopedOptional {
    bool stream_ready{}, voice_ready{};
    uint32_t error_status{};
    static constexpr uint32_t invalid_stream = 0x80a00002, stream_duplicate = 0x80a00003,
                              stream_uninitialized = 0x80a00004;

    // libSceRudp/Export.cpp:342-357,393-415,455-465. The pool is never
    // accessed and an offline session never dispatches a guest event.
    struct Rudp {
        uint32_t pool_size{};
        uint64_t handler{}, argument{};

        uint32_t dispatch(std::string_view nid, const cpu::Registers& r) {
            const auto& [init, set_handler, end] = scoped_rudp_nids;
            if (nid == init) {
                if (pool_size) return 0x80770002;
                const auto size = int32_t(r.rsi);
                if (!r.rdi || size <= 0 || r.rdi > UINT64_MAX - (size - 1)) return 0x80770004;
                if (size < 0xc58 || r.rdi % 8) return 0x80770007;
                pool_size = uint32_t(size);
                return 0;
            }
            if (!pool_size) return 0x80770001;
            if (nid == set_handler) {
                if (!r.rdi) return 0x80770022;
                handler = r.rdi;
                argument = r.rsi;
            } else if (nid == end) *this = {};
            return 0;
        }
    } rudp;

    // libSceNpSessionSignaling/Export.cpp:103-224. Ten local contexts,
    // one per user. Only their generation IDs survive destruction.
    struct Signaling {
        struct Context {
            uint32_t id{}, user{};
            bool active{};
        };
        uint64_t pool_size{};
        std::array<Context, 10> contexts{};

        uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
            constexpr uint32_t invalid = 0x80553303, full = 0x80553307, missing = 0x80553308;
            const auto& [init, term] = scoped_signaling_nids;
            const auto& [activate, deactivate, destroy, info, status, create2, create] = scoped_signaling_extra_nids;
            if (nid == init) {
                if (pool_size) return 0x80553302;
                std::array<uint64_t, 5> params{};
                if (!scoped_io::get(memory, r.rdi, params) || !params[1]) return invalid;
                pool_size = params[1];
                for (uint32_t i = 0; i < contexts.size(); ++i) contexts[i].id = 1000 + i;
                return 0;
            }
            if (!pool_size) return 0x80553301;
            const auto& [prepare, activate_user, local] = scoped_signaling_plugin_nids;
            if (nid == local) return r.rsi ? 0x80552d06 : invalid;
            if ((nid == prepare && !r.rsi) || (nid == activate_user && (!r.rsi || !r.rdx))) return invalid;
            if (nid == term) {
                *this = {};
                return 0;
            }
            // AnyPS5 7251c7a8 libSceNpSessionSignaling/include/Api.hpp:53-71
            // and Export.cpp:168-174. Both variants read 56 bytes and write
            // a 32-bit ID. The connection callbacks differ and stay unused offline.
            if (nid == create || nid == create2) {
                std::array<uint32_t, 14> params{};
                if (!r.rsi || !scoped_io::get(memory, r.rdi, params)) return invalid;
                for (const auto& c : contexts)
                    if (c.active && c.user == params[0]) return full;
                auto slot = std::ranges::find(contexts, false, &Context::active);
                if (slot == contexts.end()) return full;
                if (!scoped_io::put(memory, r.rsi, slot->id)) return invalid;
                slot->user = params[0];
                slot->active = true;
                return 0;
            }
            std::array<uint32_t, 2> session{};
            if (nid == activate && (!r.rsi || !r.r8 || !scoped_io::get(memory, r.rcx, session))) return invalid;
            if ((nid == info && !r.rcx) || (nid == status && !r.rdx)) return invalid;
            const auto id = uint32_t(r.rdi);
            const auto index = id % contexts.size();
            auto& slot = contexts[index];
            if (!slot.active || slot.id != id) return missing;
            if (nid == prepare || nid == activate_user) return 0x80552d06;
            if (nid == destroy) {
                const auto next = id + contexts.size();
                slot = {uint32_t(next <= 100000 ? next : 1000 + index)};
                return 0;
            }
            if (nid == activate) {
                const auto [mode, option] = session;
                if ((mode == 1 && option) || (mode == 2 && !option)) return invalid;
                return 0x80552d06; // No remote session is available.
            }
            return nid == deactivate ? 0x8055330a : 0x8055330c; // No group or connection.
        }
    } signaling;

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
    template<class A> void checkpoint(A& ar) { ar(stream_ready, voice_ready, error_status, signaling, voice, rudp); }

    void reset(uint64_t module_id) {
        if (module_id == 0x1b) { voice_ready = false; voice = {}; }
        if (module_id == 0x81) stream_ready = false;
        if (module_id == 0x21) rudp = {};
        if (module_id == 0x112) signaling = {};
        if (module_id == 0xac) error_status = 0;
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [stream_init, stream_term, program_info, status2] = scoped_stream_nids;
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
        if (std::ranges::count(scoped_rudp_nids, nid)) return rudp.dispatch(nid, r);
        if (std::ranges::count(scoped_signaling_nids, nid) || std::ranges::count(scoped_signaling_extra_nids, nid) ||
            std::ranges::count(scoped_signaling_plugin_nids, nid))
            return signaling.dispatch(nid, memory, r);
        // libSceErrorDialog/Export.cpp. No host modal is presented, so
        // UpdateStatus finishes an open notification on the first poll.
        const auto& [open, update, term] = scoped_error_extra_nids;
        if (nid == scoped_error_nids[0]) {
            if (error_status) return 0x80ed0002;
            error_status = 1;
            return 0;
        }
        if (nid == open) {
            if (error_status != 1 && error_status != 3) return 0x80ed0005;
            std::array<uint32_t,4> param{};
            if (!scoped_io::get(memory, r.rdi, param) || param[0] != sizeof(param)) return 0x80ed0003;
            error_status = 2;
            return 0;
        }
        if (nid == update) {
            if (error_status == 2) error_status = 3;
            return error_status;
        }
        if (nid == term) {
            if (!error_status) return 0x80ed0001;
            error_status = 0;
            return 0;
        }
        throw std::runtime_error("unsupported_optional_call");
    }
};
} // namespace ps5::services
