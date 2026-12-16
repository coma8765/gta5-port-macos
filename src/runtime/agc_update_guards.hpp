#pragma once
#include "runtime/native_startup.hpp"
#include "runtime/agc_compute_guard.hpp"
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

// Between payload lookup and the UC restart the guest fills the direct
// packet and allocates a block from the opposite end of the same DCB.
struct PixelAllocation {
    RegisterSnapshot<128> packet{}, block{};

    bool pin(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t start,
             uint64_t end, uint64_t prior_tail) {
        constexpr uint64_t size = 4 * 1024 * 1024;
        if (packet.source || start < base || start > end || end - start != packet.bytes.size() ||
            prior_tail < end || prior_tail - end < block.bytes.size() + 20 ||
            base > UINT64_MAX - size || prior_tail > base + size - 3 * 4096) return false;
        const auto tail = prior_tail - block.bytes.size();
        PixelAllocation next;
        if (!valid_command_buffer(engine, dcb, base, end, false, tail) ||
            !next.packet.pin(engine, start) || !next.block.pin(engine, tail)) return false;
        const auto words = std::bit_cast<std::array<uint64_t, 16>>(next.packet.bytes);
        if (words.front() != (12ull << 32 | 0xc01e7600u) || words.back() != tail) return false;
        *this = next;
        return true;
    }

    bool retained(cpu::Engine& engine) const {
        return packet.matches(engine, packet.source) && block.matches(engine, block.source);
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

// The static draw leaves 34 entries on the CX page. After the 16-pair
// surface upload, both state wrappers append to that same list.
class StaticStatePairs {
    RegisterSnapshot<8> first{};
    bool complete{};

public:
    bool accepts(cpu::Engine& engine, const MainCall& main, const NestedContext& profile,
                 const PlatformCall& call, const RegisterList& cx, const SurfaceUpload& upload,
                 uint64_t dcb, uint64_t base, uint64_t sync_end) const {
        constexpr uint64_t size = 4 * 1024 * 1024;
        const bool second = first.source != 0;
        if (complete || !base || base > UINT64_MAX - size || !sync_end ||
            cx.drawn || cx.capacity != 34 || cx.count != (second ? 17 : 16) || cx.pending > 1 ||
            !cx.packet || cx.packet < base || cx.packet > sync_end ||
            sync_end - cx.packet < sizeof(indirect::Packet) || upload.prefix || upload.end != sync_end ||
            profile.selector != 0x1f || !profile.sp || profile.sp > UINT64_MAX - 0x77 ||
            call.rsp != profile.sp || call.output != 1 || call.source != profile.sp + 0x50 ||
            call.service != (cx.pending ? Service::cx_add : Service::cx_copy) ||
            !call.callers || main.context_pairs.size() != 2) return false;
        const auto& pair = main.context_pairs[second];
        const auto top = base + size, tail = top - 0x7400;
        if (!pair.wrapper || !pair.caller || pair.byte != second || pair.wrapper != call.length ||
            pair.wrapper == main.context_pairs[!second].wrapper ||
            call.callers->rbp != profile.sp + 0x38 || call.callers->parent != profile.sp + 0x68 ||
            call.callers->resume != pair.wrapper || call.callers->parent_resume != pair.caller ||
            cx.table != top - 0x5800 + 478 * 8 ||
            !valid_command_buffer(engine, dcb, base, sync_end, false, tail) ||
            !upload.retained(engine, cx.table, tail, cx.count) ||
            (second && !first.matches(engine, cx.table + 16 * 8))) return false;
        indirect::verify_list(engine, cx.packet, indirect::cx, cx.table, cx.count);
        return true;
    }

    bool published(cpu::Engine& engine, const RegisterList& cx) {
        if (complete || !cx.table || cx.table > UINT64_MAX - 17 * 8) return false;
        if (!first.source) return cx.count == 17 && first.pin(engine, cx.table + 16 * 8);
        if (cx.count != 18 || !first.matches(engine, cx.table + 16 * 8)) return false;
        complete = true;
        return true;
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
