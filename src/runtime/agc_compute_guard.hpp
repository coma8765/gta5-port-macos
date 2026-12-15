#pragma once
#include "ps5/cpu.hpp"
#include "services/shader.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <optional>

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

// Both the dispatch and the sampler acquire lead to a sixteen-pair
// append on the current page. Pin the cursor before the guest resumes.
struct SurfaceUpload {
    uint64_t end{}, table{}, prefix{};

    using Pairs = std::array<uint8_t, 16 * 8>;
    std::optional<Pairs> published{};

    // A restarted list can start partway through a page above the
    // newest descriptor slot. Keep the DCB tail distinct from that list.
    uint64_t descriptor_tail{};

    // Only the checked surface CX add can publish this snapshot. Increasing
    // the list count by the same amount in another wrapper does not qualify.
    bool commit(cpu::Engine& engine, uint64_t current_table, uint64_t count) {
        Pairs pairs{};
        if (published || !table || table != current_table || table > UINT64_MAX - 4096 ||
            prefix > 512 - 16 || count != prefix + 16 ||
            engine.memory().read(table + prefix * 8, pairs) != cpu::CopyResult::ok) return false;
        published = pairs;
        return true;
    }

    // A later surface may append to the same page. Its sync starts at
    // a new cursor, but must not replace any previously committed pairs.
    bool retained(cpu::Engine& engine, uint64_t current_table, uint64_t current_tail,
                  uint64_t count) const {
        if (!published || table != current_table || descriptor_tail != current_tail ||
            !current_tail || current_tail > table || count > 512 || count < prefix + 16 ||
            prefix > 512 - 16 || table > UINT64_MAX - 4096) return false;
        Pairs bytes{};
        return engine.memory().read(table + prefix * 8, bytes) == cpu::CopyResult::ok &&
               bytes == *published;
    }

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t current_table,
                 uint64_t count, bool committed, const auto& cursor) const {
        if (!end || !table || table != current_table || prefix > 512 - 16 ||
            committed != published.has_value() || count != prefix + (committed ? 16 : 0))
            return false;
        const auto tail = descriptor_tail ? descriptor_tail : table;
        if (tail > table || tail < base) return false;
        if (published) {
            Pairs pairs{};
            if (!cursor.matches(engine, dcb, base, end, tail) ||
                engine.memory().read(table + prefix * 8, pairs) != cpu::CopyResult::ok ||
                pairs != *published) return false;
        } else if (!valid_command_buffer(engine, dcb, base, end, false, tail)) return false;
        return true;
    }
};

// A dispatch can restart the register lists instead of appending a viewport.
// In either case preserve the exact packet and its group count across the return.
struct DispatchRestart {
    using Packet = std::array<uint32_t, 5>;
    uint64_t packet{}, tail{};
    uint32_t groups{};

    bool intact(cpu::Engine& engine, uint64_t base, uint64_t end) const {
        if (!groups || !packet || packet < base || end < packet || end - packet != sizeof(Packet))
            return false;
        std::array<uint8_t, sizeof(Packet)> bytes{};
        return engine.memory().read(packet, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<Packet>(bytes) == Packet{0xc0031500, groups, 1, 1, 0x61};
    }

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t end) const {
        return tail && valid_command_buffer(engine, dcb, base, end, false, tail) &&
               intact(engine, base, end);
    }
};

struct DispatchedSurface {
    using Dispatch = DispatchRestart::Packet;
    SurfaceUpload upload{};
    uint32_t groups{};

    DispatchedSurface() = default;
    DispatchedSurface(uint64_t packet, uint64_t table, uint64_t prefix, uint32_t groups)
        : upload{packet + sizeof(Dispatch), table, prefix}, groups(groups) {}

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t current_table,
                 uint64_t count, bool committed, const auto& cursor) const {
        return upload.end >= sizeof(Dispatch) &&
               upload.matches(engine, dcb, base, current_table, count, committed, cursor) &&
               DispatchRestart{upload.end - sizeof(Dispatch), 0, groups}.intact(engine, base, upload.end);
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
