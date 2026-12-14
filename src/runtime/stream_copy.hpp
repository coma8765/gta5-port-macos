#pragma once
#include "runtime/native_startup.hpp"
#include "services/direct_memory.hpp"

#include <array>
#include <bit>
#include <optional>

namespace ps5::runtime {
// The caller selects the exact memcpy return site. The profile pins the
// stream mapping, its guest pointer slot and the root of the node pool.
inline std::optional<PlatformCall> stream_copy(PlatformCall site, MainCall::StreamLayout layout,
                                               const cpu::Exit& exit,
                                               const services::DirectMemory& direct, cpu::Engine& engine) {
    // The final 32 KiB of the aligned mapping are padding. Only the
    // 300 payloads, excluding link metadata, fit in the guest stream.
    constexpr uint64_t capacity = 300 * 0x2000;
    const auto& r = exit.state;
    const auto sp = r.rsp;
    if (site.service != Service::copy || exit.reason != cpu::Reason::service ||
        !site.trap_pc || exit.trap_pc != site.trap_pc || r.rip != site.trap_pc + 1 ||
        sp != site.rsp || sp > UINT64_MAX - 0x68 || r.rbp != sp + 0x48 ||
        !site.parent_return || !site.options || !site.source || !layout.root ||
        layout.pool_offset > UINT64_MAX - layout.root ||
        !direct.mapped(site.output, site.length) || !engine.gpu_readable(site.output, site.length) ||
        !r.rdx || r.rdx > 0x2000 || r.rdx % 32 || r.rdx > site.length ||
        r.rdi < site.output || r.rdi - site.output > site.length - r.rdx ||
        r.rdi - site.output > capacity - r.rdx) return {};

    auto read = [&]<typename T>(uint64_t address, T) -> std::optional<T> {
        std::array<uint8_t, sizeof(T)> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok) return {};
        return std::bit_cast<T>(bytes);
    };
    auto word = [&](uint64_t address) { return read(address, uint64_t{}); };
    auto dword = [&](uint64_t address) { return read(address, uint32_t{}); };
    const auto pool = layout.root + layout.pool_offset;
    // The allocation count is the final field read from the pool.
    if (pool > UINT64_MAX - 0x261950 - 3) return {};
    const auto index = dword(sp + 0x18);
    const auto cursor = dword(sp + 0x1c);
    if (word(sp + 0x48) != sp + 0x68 || word(sp + 0x50) != site.parent_return ||
        word(site.source) != layout.root || word(sp + 0x38) != pool || word(site.options) != site.output ||
        word(sp + 0x30) != site.output || word(sp + 0x60) != site.output ||
        !index || *index >= 53 || !cursor || dword(sp + 0x2c) != 32u ||
        r.rdi - site.output != uint64_t(*cursor) * 32 || word(sp + 0x20) != r.rdi ||
        word(sp + 0x10) != r.rsi) return {};

    // Nodes are allocated in ascending order. Follow only the selected
    // list, stopping at the requested node or the first invalid link.
    const auto count = dword(pool + 0x261950);
    if (!count || *count > 300) return {};
    auto node = word(pool + 0x261600 + 8 * *index);
    while (node && *node >= pool && *node <= r.rsi) {
        const auto offset = *node - pool;
        if (offset % 0x2080 || offset / 0x2080 >= *count) return {};
        if (*node == r.rsi) {
            if (dword(*node + 0x2008) != r.rdx) return {};
            site.source = r.rsi;
            site.output = r.rdi;
            site.length = r.rdx;
            return site;
        }
        const auto next = word(*node + 0x2000);
        if (!next || *next <= *node) return {};
        node = next;
    }
    return {};
}
}
