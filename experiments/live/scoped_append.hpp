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
                              std::span<const uint32_t> words, ScopedStackBounds stack = {}) {
    constexpr uint64_t max_storage = 0x400;
    using Descriptor = std::array<uint64_t, 7>;
    const auto dcb = args.rdi;
    auto& memory = engine.memory();
    std::array<uint8_t, sizeof(Descriptor)> bytes{};
    if (!dcb || dcb % 8 || dcb > UINT64_MAX - bytes.size() ||
        memory.read(dcb, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_command_buffer");
    const auto [bottom, top, up, down, callback, user, reserved] = std::bit_cast<Descriptor>(bytes);
    if (bottom < stack.bottom || bottom >= stack.top)
        return append_agc_packet(engine, dcb, words, 0);

    // The descriptor and packet storage must both belong to the active
    // worker frame. Keep the existing inline array contract. An ACB may
    // instead point into a separate dword array before its descriptor.
    const bool in_frame = stack.bottom && args.rsp >= stack.bottom && !(args.rsp % 8) &&
        dcb > args.rsp && dcb - args.rsp <= 0x4000 && dcb + bytes.size() <= stack.top;
    const bool inline_array = bottom == dcb + bytes.size() && top - bottom == max_storage;
    const bool preceding_array = bottom > args.rsp && bottom - args.rsp >= 8 && top <= dcb;
    if (!in_frame || top <= bottom || top > stack.top || top - bottom > max_storage ||
        ((bottom | top) & 3) || (!inline_array && !preceding_array) || down != top ||
        !callback || user || uint32_t(reserved) ||
        engine.gpu_readable(dcb, 1) || engine.gpu_readable(dcb + bytes.size() - 1, 1) ||
        engine.gpu_readable(bottom, 1) || engine.gpu_readable(top - 1, 1))
        throw std::runtime_error("invalid_agc_scratch_descriptor");
    if (up < bottom || up > top || up % 4 || words.empty() || words.size() > (top - up) / 4)
        throw std::runtime_error("invalid_agc_scratch_cursor");

    // Validate the declared array, without reading adjacent stack slots.
    // Each of the two ranges spans at most two 16 KiB protection pages.
    std::array<uint8_t, max_storage> prior;
    if (memory.read(bottom, std::span(prior).first(top - bottom)) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_agc_scratch");
    const auto next = up + words.size_bytes();
    const auto* packet = reinterpret_cast<const uint8_t*>(words.data());
    if (memory.write(up, {packet, words.size_bytes()}) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_packet_unwritable");
    try {
        if (memory.write(dcb + 16, std::bit_cast<std::array<uint8_t, 8>>(next)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_cursor_unwritable");
    } catch (...) {
        if (memory.write(up, std::span(prior).subspan(up - bottom, words.size_bytes())) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_packet_rollback_failed");
        throw;
    }
    return up;
}
}
