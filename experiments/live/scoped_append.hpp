#pragma once

#include "runtime/agc_queue.hpp"

namespace ps5::runtime::live_profile {
struct ScopedStackBounds {
    uint64_t bottom{}, top{};
};

// A mapped neighbor of the paused thread's stack is not part of its ABI
// frame. Check through the final argument's actual width before any reads.
inline void check_scoped_stack(uint64_t rsp, uint64_t extent, ScopedStackBounds stack) {
    if (!stack.bottom && !stack.top) return;
    if (!stack.bottom || rsp < stack.bottom || rsp >= stack.top || extent > stack.top - rsp)
        throw std::runtime_error("invalid_scoped_dcb_stack");
}

// The scoped caller supplies the paused thread's actual stack. Ordinary GPU
// command buffers, including those described on the stack, use the normal
// allocator. The temporary buffer never grows or invokes its callback.
inline uint64_t scoped_append(cpu::Engine& engine, const cpu::Registers& args,
                              std::span<const uint32_t> words, ScopedStackBounds stack = {},
                              size_t preserved = 0) {
    constexpr uint64_t storage = 0x400;
    using Descriptor = std::array<uint64_t, 7>;
    const auto dcb = args.rdi;
    auto& memory = engine.memory();
    std::array<uint8_t, sizeof(Descriptor)> bytes{};
    if (!dcb || dcb % 8 || dcb > UINT64_MAX - bytes.size() ||
        memory.read(dcb, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_command_buffer");
    const auto [bottom, top, up, down, callback, user, reserved] = std::bit_cast<Descriptor>(bytes);
    if (bottom < stack.bottom || bottom >= stack.top)
        return append_agc_packet(engine, dcb, words, preserved);

    // Allow the nested release wrapper but keep the descriptor within one
    // guest page of the active call, strictly above its saved return address.
    if (!stack.bottom || args.rsp < stack.bottom || args.rsp % 8 || dcb <= args.rsp ||
        dcb - args.rsp > 0x4000 || bottom != dcb + bytes.size() ||
        stack.top - bottom < storage || top != bottom + storage || down != top ||
        !callback || user || uint32_t(reserved) || engine.gpu_readable(dcb, 1) ||
        engine.gpu_readable(top - 1, 1))
        throw std::runtime_error("invalid_agc_scratch_descriptor");
    if (up < bottom || up > top || up % 4 || words.empty() || words.size() > (top - up) / 4 ||
        preserved > (top - up) / 4 - words.size())
        throw std::runtime_error("invalid_agc_scratch_cursor");

    // The descriptor and storage span at most two 16 KiB protection pages.
    // Validate the complete frame and keep the overwritten bytes for rollback.
    std::array<uint8_t, storage> prior{};
    if (memory.read(bottom, prior) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_agc_scratch");
    const size_t extent = words.size_bytes() + preserved * sizeof(uint32_t);
    const auto next = up + extent;
    auto packet = prior;
    std::memcpy(packet.data() + (up - bottom), words.data(), words.size_bytes());
    if (memory.write(up, std::span(packet).subspan(up - bottom, extent)) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_packet_unwritable");
    try {
        if (memory.write(dcb + 16, std::bit_cast<std::array<uint8_t, 8>>(next)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_cursor_unwritable");
    } catch (...) {
        if (memory.write(up, std::span(prior).subspan(up - bottom, extent)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_packet_rollback_failed");
        throw;
    }
    return up;
}
}
