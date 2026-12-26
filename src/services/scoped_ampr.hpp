#pragma once

#include "ps5/cpu.hpp"
#include <bit>
#include <initializer_list>
#include <string_view>

namespace ps5::services {
// ps5rs libSceAmpr.txt. Generic and APR lifecycle, storage, accessors,
// native read and kernel event queue completion recording and measurement.
inline constexpr std::array<std::string_view, 16> scoped_ampr_nids{
    "8aI7R7WaOlc", "GuchCTefuZw", "a8uLzYY--tM", "Qs1xtplKo0U",
    "N-FSPA4S3nI", "ULvXMDz56po", "baQO9ez2gL4", "RPCAhx-aabE",
    "GnxKOHEawhk", "gzndltBEzWc", "tZDDEo2tE5k", "VEDMaQmJZng",
    "mQ16-QdKv7k", "vWU-odnS+fU", "o67gODLFpls", "Zi3dBUjgyXI"
};

namespace ampr_detail {
// AnyPS5 7251c7a8 libkernel/Apr/include/AprCommandBuffer.hpp.
struct Buffer {
    uint16_t type, recording;
    uint32_t offset, count, size;
    uint64_t base;
};
static_assert(sizeof(Buffer) == 24 && std::endian::native == std::endian::little);
using EventCommand = std::array<uint64_t, 5>;
static_assert(sizeof(EventCommand) == 40);

template<class T>
inline auto bytes(T& value) {
    return std::span<uint8_t>(reinterpret_cast<uint8_t*>(&value), sizeof(value));
}

inline bool valid(uint64_t address, size_t n) {
    return address && address <= UINT64_MAX - (n - 1);
}

// GuestMemory checks each whole copy while the guest is paused. Snapshot
// disjoint outputs before publishing and undo earlier writes on failure.
struct Output {
    uint64_t address;
    std::span<const uint8_t> data;
    std::array<uint8_t, sizeof(EventCommand)> prior{};
};

inline bool publish(cpu::GuestMemory& memory, std::initializer_list<Output> outputs) {
    std::array<Output, 3> writes{};
    size_t n = 0;
    for (auto out : outputs) {
        if (n == writes.size() || out.data.empty() || out.data.size() > out.prior.size() ||
            !valid(out.address, out.data.size())) return false;
        for (size_t i = 0; i < n; ++i) {
            const auto& prev = writes[i];
            if (out.address <= prev.address + (prev.data.size() - 1) &&
                prev.address <= out.address + (out.data.size() - 1)) return false;
        }
        if (memory.read(out.address, std::span(out.prior).first(out.data.size())) != cpu::CopyResult::ok)
            return false;
        writes[n++] = out;
    }
    for (size_t i = 0; i < n; ++i) {
        if (memory.write(writes[i].address, writes[i].data) == cpu::CopyResult::ok) continue;
        while (i) {
            auto& old = writes[--i];
            if (memory.write(old.address, std::span(old.prior).first(old.data.size())) != cpu::CopyResult::ok)
                throw std::runtime_error("ampr_rollback_failed");
        }
        return false;
    }
    return true;
}

inline uint32_t read_size(uint64_t dest, uint64_t size, uint64_t offset) {
    constexpr uint64_t limit = 0xf00000000000ull;
    if (!size || size > (1ull << 32) || dest > limit || size > limit - dest ||
        offset >= (1ull << 40)) return 0;
    return offset < (1ull << 32) ? 20 : 24;
}
}

// AnyPS5 libSceAmpr/Export.cpp:445-535,567-583,629-671,699-725,820-824.
// Only guest-owned buffers are recorded. No host expansion or file I/O.
inline uint64_t scoped_ampr(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace ampr_detail;
    const auto& [ctor, dtor, apr_ctor, apr_dtor, set, clear, reset, base, offset, count,
                 size, type, read, measure, event, measure_event] = scoped_ampr_nids;
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, busy = 0x80020010, perm = 0x80020001;
    if (nid == dtor || nid == apr_dtor) return 0;
    if (nid == measure_event) return sizeof(EventCommand);
    if (nid == event && !r.rsi) return invalid;
    if (nid == measure) {
        const auto n = read_size(r.rsi, r.rdx, r.rcx);
        return n ? n : invalid;
    }
    const bool getter = nid == base || nid == offset || nid == count || nid == size || nid == type;
    if (!getter && nid != ctor && nid != apr_ctor && nid != set && nid != clear && nid != reset &&
        nid != read && nid != event)
        throw std::runtime_error("unsupported_ampr_call");
    const bool pointer_result = getter || nid == clear;
    if (!r.rdi) return pointer_result ? 0 : invalid;
    if (nid == apr_ctor && (!r.rsi || !r.rdx)) return invalid;
    uint64_t at{};
    uint32_t n{};
    if (nid == read) {
        if (!r.rsp || r.rsp > UINT64_MAX - 15 || memory.read(r.rsp + 8, bytes(at)) != cpu::CopyResult::ok)
            return fault;
        n = read_size(r.r8, r.r9, at);
        if (!n) return invalid;
    }
    Buffer b{};
    if (!valid(r.rdi, sizeof(b)) || (nid != ctor && memory.read(r.rdi, bytes(b)) != cpu::CopyResult::ok))
        return pointer_result ? 0 : fault;
    if (nid == base) return b.base;
    if (nid == offset) return b.offset;
    if (nid == count) return b.count;
    if (nid == size) return b.size;
    if (nid == type) return b.type;
    if (nid == read || nid == event) {
        if (nid == event) {
            if (b.recording & 2) return perm; // MapActive
            n = sizeof(EventCommand);
        }
        if (!b.base) return perm;
        if (n > b.size || b.offset > b.size - n) return busy;
        if (b.count > 0x7ffffffeu) return invalid;
        if (b.base > UINT64_MAX - b.offset) return fault;
        const auto dest = b.base + b.offset;
        b.offset += n;
        ++b.count;
        if (nid == event) {
            // Export.cpp RecordWriteKernelEventQueue: opcode/bytes, queue,
            // sign-extended int32 ident, opaque data, reserved userData.
            const auto ident = uint64_t(int64_t(int32_t(r.rdx)));
            EventCommand command{(uint64_t(n) << 32) | 6, r.rsi, ident, r.rcx, 0};
            b.recording |= 4; // HostEncoded
            return publish(memory, {{dest, bytes(command)}, {r.rdi, bytes(b)}}) ? 0 : fault;
        }
        std::array<uint32_t, 6> words{
            (n == 20 ? 0x428u : 0x528u) | ((uint32_t(at) & 0x3ffffu) << 12),
            uint32_t(r.r9 - 1), uint32_t(r.rcx) & 0x7fffffffu, uint32_t(r.r8),
            (uint32_t(at) & 0xfffc0000u) | uint32_t(r.r8 >> 32), uint32_t(at >> 32)
        };
        b.recording |= 1;
        return publish(memory, {{dest, bytes(words).first(n)}, {r.rdi, bytes(b)}}) ? 0 : fault;
    }
    b.recording &= 0xfffb;
    if (nid == apr_ctor) {
        b.type = 1;
        uint64_t zero{};
        if (r.rsi == r.rdx)
            return publish(memory, {{r.rsi, bytes(zero)}, {r.rdi, bytes(b)}}) ? 0 : fault;
        return publish(memory, {{r.rsi, bytes(zero)}, {r.rdx, bytes(zero)}, {r.rdi, bytes(b)}}) ? 0 : fault;
    }
    const auto old = b.base;
    b.offset = b.count = 0;
    if (nid == reset)
        return memory.write(r.rdi + 2, bytes(b).subspan(2, 10)) == cpu::CopyResult::ok ? 0 : fault;
    b.base = nid == set ? r.rsi : 0;
    b.size = nid == set ? uint32_t(r.rdx) : 0;
    if (memory.write(r.rdi, bytes(b)) != cpu::CopyResult::ok) return nid == clear ? 0 : fault;
    return nid == clear ? old : 0;
}
}
