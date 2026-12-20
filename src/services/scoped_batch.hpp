#pragma once

#include "ps5/cpu.hpp"

#include <bit>
#include <cstddef>
#include <string_view>

namespace ps5::services {
inline constexpr std::string_view scoped_batch_nid = "2SKEx6bSq-4";

// AnyPS5 7251c7a8 core/libs/SceTypes.hpp:106 and
// prx/libkernel/DirectMemory/Export.cpp:802-881. Only the fixed direct
// operation is supported. Each successful entry remains live on failure.
inline uint32_t scoped_batch(cpu::Engine& engine, const cpu::Registers& r, auto&& map) {
    struct Entry {
        uint64_t start, offset, length;
        uint8_t protection, type;
        uint16_t reserved;
        int32_t operation;
    };
    static_assert(std::endian::native == std::endian::little);
    static_assert(sizeof(Entry) == 32 && offsetof(Entry, operation) == 28);
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, unsupported = 0x8002002d;
    constexpr uint64_t limit = 1ull << 47;
    // Bound per-call work independently of the cumulative mapping budget.
    const auto count = uint32_t(r.rsi);
    if (!r.rdi || count > 8192) return invalid;
    auto& memory = engine.memory();
    using Output = std::array<uint8_t, 4>;
    if (r.rdx) {
        // Do not zero aliased input before the batch has consumed it.
        Output prior{};
        if (r.rdx > limit - sizeof(Output) || memory.read(r.rdx, prior) != cpu::CopyResult::ok ||
            memory.write(r.rdx, prior) != cpu::CopyResult::ok) return fault;
    }

    uint32_t processed = 0, result = 0;
    for (; processed < count; ++processed) {
        const auto offset = processed * sizeof(Entry);
        std::array<uint8_t, sizeof(Entry)> bytes{};
        if (r.rdi > limit - sizeof(Entry) - offset ||
            memory.read(r.rdi + offset, bytes) != cpu::CopyResult::ok) {
            result = fault;
            break;
        }
        const auto entry = std::bit_cast<Entry>(bytes);
        if (!entry.length || entry.operation < 0 || entry.operation > 4 ||
            (entry.operation == 0 && (entry.protection & 8))) {
            result = invalid;
            break;
        }
        if (entry.operation != 0) {
            result = unsupported;
            break;
        }
        // ScopedMap checks and writes the original start slot before mapping.
        // Fixed placement keeps its value, so no second copy-out is needed.
        cpu::Registers args{.rdi = r.rdi + offset, .rsi = entry.length, .rdx = entry.protection,
                            .rcx = 0x10, .r8 = entry.offset, .r9 = 0};
        result = map(args);
        if (result) break;
    }
    if (r.rdx && memory.write(r.rdx, std::bit_cast<Output>(processed)) != cpu::CopyResult::ok)
        return fault;
    return result;
}
}
