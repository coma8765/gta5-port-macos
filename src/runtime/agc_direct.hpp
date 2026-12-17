#pragma once
#include "runtime/agc_queue.hpp"
#include "runtime/agc_compute_guard.hpp"
#include <cstring>

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1437
inline constexpr auto sh_direct_nid = "n2fD4A+pb+g";
inline bool sh_direct_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", sh_direct_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// Cb/src/Registers.cpp:26-29 and Command/src/Packet.cpp:93-99,261-268.
// A null source reserves space for the caller to fill in place. The returned
// pointer addresses the packet header, two words before that payload.
inline uint64_t agc_sh_direct(cpu::Engine& engine, const cpu::Registers& args) {
    if ((args.rsi != 0x8c && args.rsi != 12) || args.rdx || args.rcx != 12)
        throw std::runtime_error("unsupported_agc_sh_direct");
    return append_agc_packet<2, 12>(engine, args.rdi, std::array{0xc00c7600u, uint32_t(args.rsi)});
}

inline uint64_t agc_primitive_reserve(cpu::Engine& engine, const cpu::Registers& args, uint64_t sync_end) {
    std::array<uint8_t, 8> cursor{};
    if (!sync_end || args.rdi > UINT64_MAX - 23 ||
        engine.memory().read(args.rdi + 16, cursor) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(cursor) != sync_end)
        throw std::runtime_error("changed_primitive_cursor");
    if (args.rsi != 0x8c) throw std::runtime_error("unsupported_agc_sh_direct");
    return agc_sh_direct(engine, args);
}

template<uint32_t Count = 20>
inline uint64_t agc_pixel_reserve(cpu::Engine& engine, const cpu::Registers& args) {
    static_assert(Count == 16 || Count == 20 || Count == 24 || Count == 28 || Count == 30);
    if (args.rsi != 12 || args.rdx || args.rcx != Count)
        throw std::runtime_error("unsupported_agc_sh_direct");
    return append_agc_packet<2, Count>(engine, args.rdi, std::array{0xc0007600u | (Count << 16), 12u});
}

// The cursor may already point past another writer. Only a returned
// payload lookup can arm the sampler for this selector.
struct PixelPublication {
    bool ready{};
    bool can_reserve() const { return !ready; }
    bool can_sample() const { return ready; }
};

inline bool direct_config_ready(uint64_t sp, uint64_t views, uint64_t writer, uint64_t pending) {
    return views >= 16 && (sp != views - 16 || (writer && pending));
}

// The register lists stay on the same page after the compute target.
// Only successful direct writes advance the end pinned by global acquire.
struct PixelCursor {
    bool owns_payload(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t packet,
                      uint32_t words) const {
        const uint64_t bytes = (uint64_t(words) + 2) * 4;
        return table && packet && end >= bytes && packet == end - bytes &&
               valid_command_buffer(engine, dcb, base, end, true, table);
    }

    uint64_t end{}, table{};

    uint64_t reserve(cpu::Engine& engine, const cpu::Registers& args, uint64_t base, uint32_t words) {
        if (!end || !table || !valid_command_buffer(engine, args.rdi, base, end, false, table))
            throw std::runtime_error("changed_pixel_cursor");
        if (args.rsi != 12) throw std::runtime_error("unsupported_agc_sh_direct");
        uint64_t packet;
        switch (words) {
        case 12: packet = agc_sh_direct(engine, args); break;
        case 16: packet = agc_pixel_reserve<16>(engine, args); break;
        case 20: packet = agc_pixel_reserve<20>(engine, args); break;
        case 24: packet = agc_pixel_reserve<24>(engine, args); break;
        case 28: packet = agc_pixel_reserve<28>(engine, args); break;
        case 30: packet = agc_pixel_reserve<30>(engine, args); break;
        default: throw std::runtime_error("unsupported_agc_sh_direct");
        }
        end += (words + 2) * sizeof(uint32_t);
        return packet;
    }
};

// The non-null form snapshots eight guest words before changing the DCB.
// Same WriteRegisterRange ABI as above, with no reserved payload.
inline uint64_t agc_sh_upload(cpu::Engine& engine, const cpu::Registers& args) {
    std::array<uint8_t, 32> payload{};
    if (args.rsi != 0x240 || args.rcx != 8 || args.rsp % 16 != 8 ||
        args.rsp > UINT64_MAX - 136 - payload.size() || args.rdx != args.rsp + 136)
        throw std::runtime_error("unsupported_agc_sh_upload");
    if (engine.memory().read(args.rdx, payload) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_agc_sh_upload");
    std::array<uint32_t, 10> packet{0xc0087600, 0x240};
    std::memcpy(packet.data() + 2, payload.data(), payload.size());
    return append_agc_packet(engine, args.rdi, packet);
}
}
