#pragma once

#include "scoped_dma.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {
// ps5rs libSceAgc.txt. DCB AtomicGds, AtomicMem, GetLodStats, MemSemaphore,
// PrimeUtcl2, SetBaseIndirectArgs, SetIndexIndirectArgs, SetPredication,
// ACB AtomicGds, AtomicMem, EventWrite, MemSemaphore, PrimeUtcl2, ResetQueue.
inline constexpr std::array<std::string_view, 14> scoped_agc_atomic_nids{
    "zARR5aCmkoY", "1-gUn1PI4Sw", "vuSXe69VILM", "G0jrLdvEqDw",
    "jt3pl7EN17o", "RmaJwLtc8rY", "0o3VDdtA6nM", "bbFueFP+J4k",
    "gQkqkLttcpw", "XKKuA6VkSRc", "cFazmnXpJOE", "q4VuU-QsLOE",
    "szG7hz2yEhA", "JrtiDtKeS38"
};

namespace scoped_detail {
// AnyPS5 7251c7a8 libSceAgc/{DcbFlow,Acb}/src/Control.cpp. The public
// non-0900 wrappers clear bit 7 before packing the operation.
inline uint64_t append_gds(cpu::Engine& engine, const cpu::Registers& r,
                           ScopedStackBounds stack, bool compute) {
    const uint64_t index_slot = compute ? 8 : 16;
    check_scoped_stack(r.rsp, index_slot + 40, stack);
    const auto control = uint32_t(compute ? r.rsi : r.rdx);
    const auto mode = uint32_t(compute ? r.rdx : r.rcx);
    const auto gds = uint32_t(compute ? r.rcx : r.r8);
    const auto src = uint32_t(compute ? r.r8 : r.r9);
    const auto unit = compute ? 0u : uint32_t(r.rsi) & 3u;
    const auto operation = (control & 0x7fu) | ((control & 0x200u) << 7) |
        ((control & 0x20u) << 13) | ((control & 0x40u) << 14) |
        (!(control & 0x20) && mode == 1 ? 0x20000u : 0u) | (unit << 30);
    const auto offset = compute ? uint16_t(r.r9) : dcb_stack<uint16_t>(engine, r.rsp, 8);
    const auto index = dcb_stack<uint16_t>(engine, r.rsp, index_slot);
    const auto mask = dcb_stack<uint32_t>(engine, r.rsp, index_slot + 8);
    const auto data = dcb_stack<uint32_t>(engine, r.rsp, index_slot + 16);
    const auto compare = dcb_stack<uint64_t>(engine, r.rsp, index_slot + 24);
    const auto extra = dcb_stack<uint64_t>(engine, r.rsp, index_slot + 32);
    return scoped_append(engine, r, std::array<uint32_t, 11>{0xc0091d00, operation,
        ((gds & 1u) << 8) | (src & 0x3fu), offset, index, mask & 0x00ff00ffu, data,
        uint32_t(compare), uint32_t(compare >> 32), uint32_t(extra), uint32_t(extra >> 32)}, stack);
}

// Command/src/Memory.cpp WriteAtomicMem. The ACB address precedes cachePolicy.
inline uint64_t append_atomic_mem(cpu::Engine& engine, const cpu::Registers& r,
                                  ScopedStackBounds stack, bool compute) {
    const uint64_t compare_slot = compute ? 8 : 16;
    check_scoped_stack(r.rsp, compare_slot + 8 + sizeof(uint16_t), stack);
    const auto op = uint32_t(compute ? r.rsi : r.rdx);
    const auto command = uint32_t(compute ? r.rdx : r.rcx);
    const auto unit = compute ? 0u : uint32_t(r.rsi) & 3u;
    const auto address = compute ? r.rcx : r.r9;
    const auto source = compute ? r.r9 : dcb_stack<uint64_t>(engine, r.rsp, 8);
    const auto compare = dcb_stack<uint64_t>(engine, r.rsp, compare_slot);
    const auto interval = dcb_stack<uint16_t>(engine, r.rsp, compare_slot + 8);
    const auto control = (op & 0x7fu) | ((command & 15u) << 8) |
                         ((uint32_t(r.r8) & 3u) << 25) | (unit << 30);
    return scoped_append(engine, r, std::array<uint32_t, 9>{0xc0071e00, control,
        uint32_t(address), uint32_t(address >> 32), uint32_t(source), uint32_t(source >> 32),
        uint32_t(compare), uint32_t(compare >> 32), uint32_t(interval) >> 6}, stack);
}

// Command/src/Control.cpp WriteMemSemaphore and Packet.cpp TryAllocateQueuePacket.
// All forms require eleven available words even when only eight are consumed.
inline uint64_t append_semaphore(cpu::Engine& engine, const cpu::Registers& r,
                                 ScopedStackBounds stack, bool compute) {
    std::array<uint8_t, 56> bytes{};
    if (!r.rdi || r.rdi % 8 || r.rdi > UINT64_MAX - bytes.size() ||
        engine.memory().read(r.rdi, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_command_buffer");
    const auto [bottom, top, up, down, callback, user, reserved] =
        std::bit_cast<std::array<uint64_t, 7>>(bytes);
    const auto limit = down ? down : top;
    if (!bottom || up < bottom || up > limit || limit > top || ((bottom | up | limit | top) & 3) ||
        (limit - up) / 4 < 11ull + uint32_t(reserved))
        throw std::runtime_error("invalid_scoped_semaphore_capacity");
    const auto op = uint8_t(r.r8);
    const auto low = uint32_t(r.rsi), high = uint32_t(r.rsi >> 32);
    std::array<uint32_t, 11> words{0xc0027900, 0x342,
        (op == 6 ? 0xc9010000u : 0xc9020000u) | (high & 0xffffu), low};
    size_t at = 4;
    if (op == 6) {
        // The NOP payload remains untouched in the producer's allocation.
        std::array<uint8_t, 8> prior{};
        if (engine.memory().read(up + 20, prior) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_agc_packet_range");
        words[at++] = 0xc0011000;
        std::memcpy(words.data() + at, prior.data(), prior.size());
        at += 2;
    }
    words[at++] = 0xc0023900;
    words[at++] = low & ~7u;
    words[at++] = high;
    words[at++] = ((op & 7u) << 29) | ((uint32_t(r.rcx) & 1u) << 20) | ((uint32_t(r.rdx) & 1u) << 16);
    if (op == 7) {
        words[at++] = compute ? 0xc0017900 : 0xc0017904;
        words[at++] = 0x342;
        words[at++] = 0xc9000000;
    }
    return scoped_append(engine, r, std::span(words).first(at), stack);
}
}

inline uint64_t scoped_agc_atomic(cpu::Engine& engine, std::string_view nid, const cpu::Registers& r,
                                  ScopedStackBounds stack = {}) {
    const auto& [dg, dm, lod, ds, dp, base, index, pred, ag, am, event, as, ap, reset] = scoped_agc_atomic_nids;
    if (nid == dg || nid == ag) return scoped_detail::append_gds(engine, r, stack, nid == ag);
    if (nid == dm || nid == am) return scoped_detail::append_atomic_mem(engine, r, stack, nid == am);
    if (nid == ds || nid == as) return scoped_detail::append_semaphore(engine, r, stack, nid == as);
    auto emit = [&](auto words) { return scoped_append(engine, r, words, stack); };
    // Command/src/Memory.cpp WritePrimeUtcl2.
    if (nid == dp || nid == ap) {
        const auto control = (uint32_t(r.rsi) & 7u) | ((uint32_t(r.rdx) & 1u) << 3) |
                             (nid == dp ? 0x40000000u : 0u);
        return emit(std::array<uint32_t, 5>{0xc0035d00, control, uint32_t(r.rcx) & ~0x3fffu,
                                             uint32_t(r.rcx >> 32), uint32_t(r.r8) & 0x3fffu});
    }
    // DcbDraw/src/{Stats,Instancing,IndexBuffer}.cpp
    if (nid == lod) {
        check_scoped_stack(r.rsp, 20, stack);
        const auto report = scoped_detail::dcb_stack<uint8_t>(engine, r.rsp, 8);
        const auto interval = scoped_detail::dcb_stack<uint32_t>(engine, r.rsp, 16);
        const auto control = ((uint32_t(r.rsi) & 3u) << 28) | ((report & 1u) << 19) |
            ((uint32_t(r.r9) & 1u) << 18) | ((uint32_t(r.r8) & 255u) << 10) | ((interval & 255u) << 2);
        return emit(std::array<uint32_t, 5>{0xc0038e00, uint32_t(r.rcx), uint32_t(r.rdx) & ~63u,
                                             uint32_t(r.rdx >> 32), control});
    }
    if (nid == base) {
        if (r.rdx & 1) throw std::runtime_error("invalid_scoped_indirect_base");
        return emit(std::array<uint32_t, 4>{0xc0021100u | (uint32_t(r.rsi) << 1), 1,
                                             uint32_t(r.rdx) & ~6u, uint32_t(r.rdx >> 32)});
    }
    if (nid == index)
        return emit(std::array<uint32_t, 4>{0xc0029100, uint32_t(r.rsi) & ~15u,
                                             uint32_t(r.rsi >> 32), uint32_t(r.rdx) & 0xffffu});
    // Command/src/Control.cpp WritePredication, Acb/src/{Sync,Control}.cpp
    if (nid == pred) {
        const auto control = ((uint32_t(r.rsi) & 1u) << 8) | ((uint32_t(r.rcx) & 1u) << 12) |
                             ((uint32_t(r.rdx) & 7u) << 16);
        return emit(std::array<uint32_t, 4>{0xc0022000, control, uint32_t(r.r8) & ~15u, uint32_t(r.r8 >> 32)});
    }
    if (nid == event) {
        const uint32_t type = uint8_t(r.rsi);
        if (type > 63 || (r.rdx && (type & 0xfe) == 0x38))
            throw std::runtime_error("invalid_scoped_acb_event");
        return emit(std::array<uint32_t, 2>{0xc0004600, type | (type == 7 ? 0x400u : 0u)});
    }
    if (nid == reset) return emit(std::array<uint32_t, 2>{0xc0001024, uint32_t(r.rsi)});
    throw std::runtime_error("unsupported_scoped_agc_atomic");
}
}
