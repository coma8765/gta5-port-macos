#pragma once

#include "scoped_thread_exit.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace ps5::runtime::live_profile {
inline constexpr std::array<std::string_view, 2> backtrace_nids{
    "sMko2YZqDNQ", // sceLibcBacktraceGetBufferSize
    "MTnuKt7HiN0"  // sceLibcBacktraceSelf
};

// AnyPS5 7251c7a8 libc/src/Backtrace.cpp:192-231. Records contain a guest
// next pointer, a 32-bit module offset, four reserved bytes and a C string.
// Capture the verified import return first, then the bounded guest RBP
// chain. Stop at the first frame without a usable link or executable owner.
inline uint32_t scoped_backtrace(std::string_view nid, cpu::GuestMemory& memory,
                                 const cpu::Registers& r, uint64_t caller, uint64_t bottom, uint64_t top,
                                 std::span<const loader::Mapping> images) {
    if (nid != backtrace_nids[0] && nid != backtrace_nids[1])
        throw std::runtime_error("invalid_backtrace_operation");
    const bool query = nid == backtrace_nids[0];
    const auto count = query ? r.rsi : r.rcx;
    const auto output = query ? r.rdx : r.rsi;
    if (!count || !output) return 1;
    if (r.rsp < bottom || r.rsp >= top || top - r.rsp < 8)
        throw std::runtime_error("invalid_backtrace_stack");

    constexpr uint32_t maximum = 256;
    const auto limit = std::min(uint32_t(r.rdi), maximum); // Negative limits select all frames.
    uint32_t written = 0;
    uint64_t size = 0, previous = 0;
    std::vector<uint8_t> records;
    auto frame = r.rbp;
    while (written < limit) {
        const auto owner = std::ranges::find_if(images, [&](const auto& image) {
            return ScopedThreadExit::executable(image, caller);
        });
        if (owner == images.end()) {
            if (!written) throw std::runtime_error("unsupported_backtrace_caller");
            break;
        }
        const auto start = std::ranges::min_element(owner->module.segments, {}, &loader::Segment::vaddr);
        const auto offset = caller - owner->bias - start->vaddr;
        if (offset > UINT32_MAX) throw std::runtime_error("unsupported_backtrace_offset");
        std::string_view name = owner->name;
        name.remove_prefix(name.find_last_of("/\\") + 1);
        const uint64_t bytes = (16 + name.size() + 1 + 7) & ~uint64_t{7};
        if (!query) {
            if (bytes > r.rdx - size) break;
            if (bytes > UINT64_MAX - output - size) throw std::runtime_error("invalid_backtrace_output");
            const auto address = output + size;
            const auto relative = uint32_t(offset);
            records.resize(size + bytes);
            if (written) std::memcpy(records.data() + previous, &address, sizeof(address));
            std::memcpy(records.data() + size + 8, &relative, sizeof(relative));
            std::memcpy(records.data() + size + 16, name.data(), name.size());
            previous = size;
        }
        size += bytes;
        ++written;
        if (written == limit || frame <= r.rsp || frame % 8 || frame > top || top - frame < 16) break;
        std::array<uint8_t, 16> pair{};
        if (memory.read(frame, pair) != cpu::CopyResult::ok) break;
        const auto [parent, ret] = std::bit_cast<std::array<uint64_t, 2>>(pair);
        caller = ret;
        frame = parent > frame && parent - frame >= 16 ? parent : 0;
    }

    // GuestMemory preflights each copy. Preserve the original count if the
    // second destination is inaccessible. No guest frame is written piecemeal.
    if (query) {
        const auto total = std::bit_cast<std::array<uint8_t, 8>>(size);
        records.assign(total.begin(), total.end());
    }
    using Count = std::array<uint8_t, 4>;
    Count original{};
    if (memory.read(count, original) != cpu::CopyResult::ok ||
        memory.write(count, std::bit_cast<Count>(written)) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_backtrace_count");
    if (!records.empty() && memory.write(output, records) != cpu::CopyResult::ok) {
        if (memory.write(count, original) != cpu::CopyResult::ok)
            throw std::runtime_error("backtrace_rollback_failed");
        throw std::runtime_error("invalid_backtrace_output");
    }
    return 0;
}
}
