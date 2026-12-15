#pragma once
#include "ps5/cpu.hpp"
#include "services/shader.hpp"

#include <array>
#include <bit>
#include <cstring>

namespace ps5::runtime {
// The queue writer checks the packet capacity. Also require this session's
// command allocation and preserve the three indirect register tables.
inline bool valid_command_buffer(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t expected_cursor,
                                 bool payload_lookup = false, uint64_t expected_tail = 0) {
    constexpr uint64_t size = 4 * 1024 * 1024;
    std::array<uint8_t, 32> data{};
    if (!dcb || dcb % 8 || !base || base > UINT64_MAX - size ||
        engine.memory().read(dcb, data) != cpu::CopyResult::ok) return false;
    const auto [bottom, top, up, down] = std::bit_cast<std::array<uint64_t, 4>>(data);
    return bottom == base && top == base + size && !((bottom | up | down) & 3) &&
           up >= bottom && (up < down || (payload_lookup && up == down)) && down <= top - 3 * 4096 &&
           (!expected_cursor || up == expected_cursor) && (!expected_tail || down == expected_tail) &&
           engine.gpu_readable(base, size);
}

// The compute helper returns the dispatch packet address. Hold its
// exact position and the current register prefix until the target upload
// publishes its sixteen pairs. Sync packets can advance the cursor later.
struct DispatchedSurface {
    uint64_t packet{}, table{}, prefix{};
    uint32_t groups{};

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t current_table,
                 uint64_t count, bool committed) const {
        using Dispatch = std::array<uint32_t, 5>;
        if (!packet || packet < base || packet > UINT64_MAX - sizeof(Dispatch) ||
            !groups || !table || table != current_table || prefix > 512 - 16 ||
            count != prefix + (committed ? 16 : 0) ||
            !valid_command_buffer(engine, dcb, base, committed ? 0 : packet + sizeof(Dispatch),
                                  false, table)) return false;
        if (committed) {
            std::array<uint8_t, 8> up{};
            if (engine.memory().read(dcb + 16, up) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(up) < packet + sizeof(Dispatch)) return false;
        }
        std::array<uint8_t, sizeof(Dispatch)> bytes{};
        if (engine.memory().read(packet, bytes) != cpu::CopyResult::ok) return false;
        return std::bit_cast<Dispatch>(bytes) == Dispatch{0xc0031500, groups, 1, 1, 0x61};
    }
};

// The caller already verified the relocated compute shader. Its special
// section has a byte length, and only a single dword at +16 is required.
inline bool valid_compute_modifier(cpu::Engine& engine, uint64_t header, uint64_t modifier) {
    std::array<uint8_t, 96> fixed{};
    if (modifier != 0x21 || !header || header % 8 ||
        engine.memory().read(header, fixed) != cpu::CopyResult::ok) return false;
    uint64_t special;
    uint32_t size;
    uint16_t length;
    std::memcpy(&special, fixed.data() + 40, sizeof(special));
    std::memcpy(&size, fixed.data() + 64, sizeof(size));
    std::memcpy(&length, fixed.data() + 88, sizeof(length));
    if (size > services::Shader::max_header || header > UINT64_MAX - size ||
        length < 20 || length > size || special % 4 || special < header ||
        special - header < fixed.size() || special - header > size - length) return false;
    std::array<uint8_t, 4> value{};
    return engine.memory().read(special + 16, value) == cpu::CopyResult::ok &&
           std::bit_cast<uint32_t>(value) == modifier;
}
}
