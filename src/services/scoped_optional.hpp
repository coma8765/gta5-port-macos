#pragma once

#include "ps5/cpu.hpp"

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

// AnyPS5 7251c7a8, the corresponding Export.cpp and include/Api.hpp files.
// Only offline lifecycle and inactive broadcast queries are exposed. The
// caller gates module availability and calls reset on the final unload.
class ScopedOptional {
    bool stream_ready{}, error_ready{}, voice_ready{};
    uint64_t signaling_pool{}; // A successfully initialized pool is always nonzero.
    static constexpr uint32_t invalid_stream = 0x80a00002, stream_duplicate = 0x80a00003,
                              stream_uninitialized = 0x80a00004;

public:
    template<class A> void checkpoint(A& ar) { ar(stream_ready, error_ready, voice_ready, signaling_pool); }

    void reset(uint64_t module_id) {
        if (module_id == 0x1b) voice_ready = false;
        if (module_id == 0x81) stream_ready = false;
        if (module_id == 0x112) signaling_pool = 0;
        if (module_id == 0xac) error_ready = false;
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [stream_init, stream_term, program_info, status2] = scoped_stream_nids;
        const auto& [signaling_init, signaling_term] = scoped_signaling_nids;
        // AnyPS5 7251c7a8 libSceVoiceQoS/Export.cpp:141–181. Only model
        // lifecycle. No ports, chat packets or host audio devices are opened.
        if (nid == scoped_voice_nids[0]) {
            if (voice_ready) return 0x804e0905;
            const auto type = uint32_t(r.rdx);
            if (!r.rdi || uint32_t(r.rsi) != 0x40000 || (type != 0x20000000 && type != 0x10000000))
                return 0x804e0902;
            voice_ready = true;
            return 0;
        }
        if (nid == scoped_voice_nids[1]) {
            if (!voice_ready) return 0x804e0901;
            voice_ready = false;
            return 0;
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
        if (nid == scoped_error_nids[0]) {
            if (error_ready) return 0x80ed0002;
            error_ready = true;
            return 0;
        }
        throw std::runtime_error("unsupported_optional_call");
    }
};
} // namespace ps5::services
