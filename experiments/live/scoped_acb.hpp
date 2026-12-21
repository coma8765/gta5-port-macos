#pragma once

#include "runtime/agc_acquire.hpp"
#include "scoped_dma.hpp"

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8 libSceAgc/Acb/src/{Memory,Sync}.cpp. These compute
// wrappers record into the supplied command buffer without executing it.
inline uint64_t scoped_acb_acquire(cpu::Engine& engine, const cpu::Registers& args,
                                   ScopedStackBounds stack = {}) {
    return scoped_append(engine, args, acquire_mem_packet(0, 0, uint32_t(args.rsi), args.rdx,
                                                          args.rcx, uint32_t(args.r8)), stack);
}

inline uint64_t scoped_acb_write(cpu::Engine& engine, const cpu::Registers& args,
                                 ScopedStackBounds stack = {}) {
    return scoped_detail::append_write_data(engine, args, stack, true);
}

inline uint64_t scoped_acb_dma(cpu::Engine& engine, const cpu::Registers& args,
                               ScopedStackBounds stack = {}) {
    using scoped_detail::dcb_stack;
    check_scoped_stack(args.rsp, 32 + sizeof(uint8_t), stack);
    const auto source = dcb_stack<uint64_t>(engine, args.rsp, 8);
    const auto size = dcb_stack<uint32_t>(engine, args.rsp, 16) & 0x03ffffffu;
    const auto wait = dcb_stack<uint8_t>(engine, args.rsp, 24) & 1u;
    const auto confirm = dcb_stack<uint8_t>(engine, args.rsp, 32) & 1u;
    return scoped_append(engine, args, scoped_detail::dma_packet(true, 0, uint32_t(args.rsi) & 15u,
        uint32_t(args.rdx) & 3u, args.rcx, uint8_t(args.r8), uint32_t(args.r9) & 3u,
        source, size, wait, confirm, 0), stack);
}

inline uint64_t scoped_acb_wait(cpu::Engine& engine, const cpu::Registers& args,
                                ScopedStackBounds stack = {}) {
    using scoped_detail::dcb_stack;
    const auto size = uint8_t(args.rsi);
    if (size > 1) return 0;
    check_scoped_stack(args.rsp, 16 + sizeof(uint32_t), stack);
    const auto mask = dcb_stack<uint64_t>(engine, args.rsp, 8);
    const auto interval = dcb_stack<uint32_t>(engine, args.rsp, 16) >> 4;
    return scoped_detail::append_wait(engine, args, stack, true, size, uint8_t(args.rdx), 0,
                                      uint32_t(args.rcx) & 3u, args.r8, args.r9, mask, interval);
}
}
