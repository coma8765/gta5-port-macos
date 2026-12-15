#pragma once
#include "runtime/native_startup.hpp"
#include <cstring>

namespace ps5::runtime {

template<size_t Size>
struct RegisterSnapshot {
    std::array<uint8_t, Size> bytes{};
    uint64_t source{};

    bool pin(cpu::Engine& engine, uint64_t address) {
        source = 0;
        if (!address || engine.memory().read(address, bytes) != cpu::CopyResult::ok) return false;
        source = address;
        return true;
    }

    bool matches(cpu::Engine& engine, uint64_t address, uint64_t destination = 0) const {
        std::array<uint8_t, Size> live{};
        auto same = [&](uint64_t at) {
            return engine.memory().read(at, live) == cpu::CopyResult::ok && live == bytes;
        };
        return source && source == address && same(source) && (!destination || same(destination));
    }
};

// The state wrapper commits two independent pairs. While the second is
// being copied and added, the first must still match its published bytes.
struct ClearStatePair {
    RegisterSnapshot<8> first{};
    static constexpr uint64_t offset = 164 * 8;
    bool published(cpu::Engine& engine, uint64_t table) {
        return table && table <= UINT64_MAX - offset - 7 && first.pin(engine, table + offset);
    }
    bool intact(cpu::Engine& engine, uint64_t table, uint64_t count) const {
        return count == 164 || (count == 165 && table && table <= UINT64_MAX - offset - 7 &&
                                first.matches(engine, table + offset));
    }
};

// Unlike a restarted UC list, the post-clear append follows the writer
// directly. Preserve its payload and the exact UC slot until count publication.
struct ClearConfig {
    uint64_t end{}, destination{};
    RegisterSnapshot<88> writer{};

    bool completed(uint64_t start, uint64_t packet, uint64_t cursor, uint32_t words) {
        if (end || !start || start != packet || words != 20 ||
            start > UINT64_MAX - 88 || cursor != start + 88) return false;
        end = cursor;
        return true;
    }

    bool accepts(const PlatformCall& call, uint64_t frame, uint64_t pending) const {
        return end && frame && frame <= UINT64_MAX - 0x177 && call.rsp == frame &&
               call.source == frame + 0x170 && call.output == 1 && pending == (destination ? 1 : 0) &&
               call.service == (destination ? Service::uc_add : Service::uc_copy);
    }

    bool verify(cpu::Engine& engine, uint64_t dst, bool add) {
        if (!end || !dst || add != bool(destination)) return false;
        if (add) return destination == dst && writer.matches(engine, end - 88);
        if (!writer.pin(engine, end - 88)) return false;
        constexpr uint64_t header = (12ull << 32) | 0xc0147600;
        if (std::memcmp(writer.bytes.data(), &header, sizeof(header))) return false;
        destination = dst;
        return true;
    }
};

struct NestedPublication {
    uint64_t end{};
    bool consume(uint64_t restart, uint64_t cursor) {
        if (!end || restart != end || cursor != end) return false;
        end = 0;
        return true;
    }
};

// Classify by the registered stack depth before inspecting generic links.
// A copied generic frame cannot authorize a phase-specific reservation.
inline bool writer_site(uint64_t sp, uint64_t nested, bool pixel, uint64_t primitive,
                        bool sampling, bool outer_sample, bool outer_writer) {
    if (!nested) return true;
    if (nested < 0x20 || nested > UINT64_MAX - 0x50) return false;
    if (pixel) {
        if (sp == nested - 0x20) return sampling && !outer_sample;
        if (sp == nested + 0x10) return sampling && outer_sample;
    } else {
        if (sp == nested + 0x40) return primitive == sp && !outer_writer;
        if (sp == nested + 0x50) return primitive == sp && outer_writer;
    }
    return true;
}
}
