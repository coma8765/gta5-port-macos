#pragma once

#include "scoped_append.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
namespace scoped_detail {
// SysV stack slots are eight bytes apart, but only the parameter width is defined.
template<class T>
T dcb_stack(cpu::Engine& engine, uint64_t rsp, uint64_t offset) {
    std::array<uint8_t, sizeof(T)> bytes{};
    if (!rsp || rsp > UINT64_MAX - offset - sizeof(T) ||
        engine.memory().read(rsp + offset, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_scoped_dcb_stack");
    return std::bit_cast<T>(bytes);
}

// AnyPS5 7251c7a8 Command/src/Memory.cpp WriteDma and WriteWait.
inline std::array<uint32_t, 7> dma_packet(bool compute, uint32_t unit, uint32_t dst,
        uint32_t dst_cache, uint64_t destination, uint8_t src, uint32_t src_cache, uint64_t source,
        uint32_t size, uint32_t wait, uint32_t confirm, uint32_t block) {
    // Resolve the three counter selectors before packing the low nibble.
    if (src == 0x14 || src == 0x24 || src == (compute ? 0x25 : 0x64)) {
        const auto slot = src == 0x14 ? 0u : src == 0x24 ? 1u : 2u;
        source = (unit ? 0x30148u : 0x30174u) + 8u * slot;
    }
    const auto control = unit | (src_cache << 13) | ((dst & 3u) << 20) |
                         (dst_cache << 25) | ((src & 3u) << 29) | (block << 31);
    const auto command = size | ((src & 4u) << 24) | ((dst & 4u) << 25) |
                         ((src & 8u) << 25) | ((dst & 8u) << 26) | (wait << 30) | (confirm << 31);
    return {
        0xc0055000, control, uint32_t(source), uint32_t(source >> 32),
        uint32_t(destination), uint32_t(destination >> 32), command};
}

inline std::vector<uint32_t> wait_packet(
        bool compute, uint8_t size, uint8_t compare, uint8_t op, uint32_t cache, uint64_t address,
        uint64_t reference, uint64_t mask, uint32_t interval) {
    if (compare > 6 || op > (size ? 7 : 15) || interval > 0xffff ||
        address >> 48 || (!size && (address & 3)))
        throw std::runtime_error("invalid_scoped_wait_reg_mem");

    const auto lo = uint32_t(address), hi = uint32_t(address >> 32);
    const auto control = 0x10u | compare | (cache << 25);
    const uint32_t tag = compute ? 0 : 4;
    // The 64-bit wrapper keeps the original address while the wait aligns down.
    if (size) {
        const auto bits = ((op & 1u) << 8) | ((op & 6u) << 5);
        return {
            0xc0027900u | tag, 0x342, 0xc8020000u | hi, lo,
            0xc0079300, control | bits, lo & ~7u, hi, uint32_t(reference), uint32_t(reference >> 32),
            uint32_t(mask), uint32_t(mask >> 32), interval, 0xc0017900u | tag, 0x342, 0xc8000000};
    }
    const auto bits = ((op & 3u) << 8) | ((op & 12u) << 4);
    return {
        0xc0027900u | tag, 0x342, 0xc8010000u | hi, lo,
        0xc0053c00, control | bits, lo, hi, uint32_t(reference), uint32_t(mask), interval,
        0xc0017900u | tag, 0x342, 0xc8000000};
}

inline uint64_t append_wait(cpu::Engine& engine, const cpu::Registers& args, ScopedStackBounds stack,
        bool compute, uint8_t size, uint8_t compare, uint8_t op, uint32_t cache, uint64_t address,
        uint64_t reference, uint64_t mask, uint32_t interval) {
    return scoped_append(engine, args, wait_packet(compute, size, compare, op, cache, address,
                                                  reference, mask, interval), stack);
}
}

// AnyPS5 7251c7a8 libSceAgc DcbFlow/src/{Memory,Sync}.cpp and Command/src/Memory.cpp.
// Only encode DCB commands. GPU addresses here are packet fields, not host pointers.
inline uint64_t scoped_dma_data(cpu::Engine& engine, const cpu::Registers& args,
                                ScopedStackBounds stack = {}) {
    using scoped_detail::dcb_stack;
    const auto unit = uint32_t(args.rsi) & 1u;
    const auto dst = uint32_t(args.rdx) & 15u;
    const auto dst_cache = uint32_t(args.rcx) & 3u;
    const auto src = uint8_t(args.r9);
    check_scoped_stack(args.rsp, 48 + sizeof(uint8_t), stack);
    const auto src_cache = dcb_stack<uint8_t>(engine, args.rsp, 8) & 3u;
    const auto source = dcb_stack<uint64_t>(engine, args.rsp, 16);
    const auto size = dcb_stack<uint32_t>(engine, args.rsp, 24) & 0x03ffffffu;
    const auto wait = dcb_stack<uint8_t>(engine, args.rsp, 32) & 1u;
    const auto confirm = dcb_stack<uint8_t>(engine, args.rsp, 40) & 1u;
    const auto block = dcb_stack<uint8_t>(engine, args.rsp, 48) & 1u;
    return scoped_append(engine, args, scoped_detail::dma_packet(false, unit, dst, dst_cache, args.r8,
        src, src_cache, source, size, wait, confirm, block), stack);
}

inline std::vector<uint32_t> scoped_wait_words(cpu::Engine& engine, const cpu::Registers& args,
                                                ScopedStackBounds stack) {
    using scoped_detail::dcb_stack;
    const auto size = uint8_t(args.rsi);
    if (size > 1) return {}; // DCB WriteWait returns nullptr without allocating.
    const auto compare = uint8_t(args.rdx);
    const auto op = uint8_t(args.rcx);
    const auto cache = uint32_t(args.r8) & 3u;
    check_scoped_stack(args.rsp, 24 + sizeof(uint32_t), stack);
    const auto reference = dcb_stack<uint64_t>(engine, args.rsp, 8);
    const auto mask = dcb_stack<uint64_t>(engine, args.rsp, 16);
    const auto interval = dcb_stack<uint32_t>(engine, args.rsp, 24) >> 4;
    return scoped_detail::wait_packet(false, size, compare, op, cache, args.r9, reference, mask, interval);
}

inline uint64_t scoped_wait_reg_mem(cpu::Engine& engine, const cpu::Registers& args,
                                    ScopedStackBounds stack = {}) {
    const auto words = scoped_wait_words(engine, args, stack);
    return words.empty() ? 0 : scoped_append(engine, args, words, stack);
}

namespace scoped_detail {
inline std::vector<uint32_t> write_data_packet(cpu::Engine& engine, const cpu::Registers& args,
                                ScopedStackBounds stack, bool compute) {
    using scoped_detail::dcb_stack;
    const auto dst = uint8_t(args.rsi);
    const auto cache = uint8_t(args.rdx);
    const auto count = uint32_t(args.r9);
    check_scoped_stack(args.rsp, 16 + sizeof(uint8_t), stack);
    const auto increment = dcb_stack<uint8_t>(engine, args.rsp, 8);
    const auto confirm = dcb_stack<uint8_t>(engine, args.rsp, 16);
    if (!args.r8 || !count || count > 0x3ffd || dst > (compute ? 15 : 31) || cache > 3 ||
        increment > 1 || confirm > 1 || (!compute && args.rcx % 4) || (!dst && confirm))
        throw std::runtime_error("invalid_scoped_write_data");

    // Snapshot before appending, even when the payload aliases the output.
    std::vector<uint32_t> packet(count + 4);
    packet[0] = 0xc0003700u | ((count + 2) << 16);
    const auto destination = compute ? uint32_t(dst) << 8 : ((dst & 1u) << 30) | ((dst & 30u) << 7);
    packet[1] = destination | (uint32_t(increment) << 16) |
                (uint32_t(confirm) << 20) | (uint32_t(cache) << 25);
    packet[2] = uint32_t(args.rcx);
    packet[3] = uint32_t(args.rcx >> 32);
    std::span payload(reinterpret_cast<uint8_t*>(packet.data() + 4), count * sizeof(uint32_t));
    if (engine.memory().read(args.r8, payload) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_scoped_write_payload");
    return packet;
}

inline uint64_t append_write_data(cpu::Engine& engine, const cpu::Registers& args,
                                  ScopedStackBounds stack, bool compute) {
    return scoped_append(engine, args, write_data_packet(engine, args, stack, compute), stack);
}
}

inline uint64_t scoped_write_data(cpu::Engine& engine, const cpu::Registers& args,
                                  ScopedStackBounds stack = {}) {
    return scoped_detail::append_write_data(engine, args, stack, false);
}
}
