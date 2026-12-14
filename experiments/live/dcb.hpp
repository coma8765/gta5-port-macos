#pragma once

#include "runtime/agc_submit.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <utility>

namespace ps5::runtime::live_profile {
inline constexpr uint32_t dcb_slot_offset = 0x2252a10;

// Only inspect the known instruction sites in the pinned execute-only image.
// Compare the relative offsets without following a guest-supplied target.
inline bool verify_dcb_chain(cpu::Engine& engine, uint64_t bias) try {
    static_assert(std::endian::native == std::endian::little);
    if (bias > UINT64_MAX - dcb_slot_offset - 7) return false;
    auto call = [&](uint32_t pc, uint32_t target) {
        std::array<uint8_t, 5> instruction{};
        engine.read(bias + pc, instruction);
        int32_t displacement{};
        std::memcpy(&displacement, instruction.data() + 1, sizeof(displacement));
        return instruction[0] == 0xe8 && int64_t(pc) + 5 + displacement == target;
    };
    if (!call(0x1d27b, 0x1db70) || !call(0x1db9e, 0x22670) || !call(0x226ba, 0x26fa50))
        return false;
    std::array<uint8_t, 6> plt{};
    engine.read(bias + 0x26fa50, plt);
    int32_t displacement{};
    std::memcpy(&displacement, plt.data() + 2, sizeof(displacement));
    return plt[0] == 0xff && plt[1] == 0x25 && 0x26fa56LL + displacement == dcb_slot_offset;
} catch (const std::runtime_error&) {
    return false;
}

// The PLT is immutable, but the guest can change its destination after relocation.
inline bool verify_dcb_slot(cpu::GuestMemory& memory, uint64_t bias, uint64_t submit) {
    std::array<uint8_t, 8> slot{};
    return submit && bias <= UINT64_MAX - dcb_slot_offset - 7 &&
           memory.read(bias + dcb_slot_offset, slot) == cpu::CopyResult::ok &&
           std::bit_cast<uint64_t>(slot) == submit;
}

inline bool verify_dcb_frame(cpu::GuestMemory& memory, const cpu::Registers& r, uint64_t bias,
                             uint64_t stack_begin, uint64_t stack_end) {
    // Both callers retain a frame pointer. Check the complete record before
    // using the descriptor; its last three padding bytes have no defined value.
    std::array<uint64_t, 13> words{};
    if (bias > UINT64_MAX - 0x226bf || r.rsp < stack_begin || r.rsp >= stack_end ||
        (r.rsp & 15) != 8 || stack_end - r.rsp < sizeof(words) || r.rbp != r.rsp + 0x28 || r.rdi != r.rsp + 8 ||
        memory.read(r.rsp, {reinterpret_cast<uint8_t*>(words.data()), sizeof(words)}) != cpu::CopyResult::ok)
        return false;
    // Only establish that the two arguments match the saved registers.
    // The adapter classifies flags and command ranges with precise locations.
    return words[0] == bias + 0x226bf && words[5] == r.rsp + 0x58 &&
           words[6] == bias + 0x1dba3 && words[12] == bias + 0x1d280 &&
           words[1] == r.rsi && uint32_t(words[2]) == uint32_t(r.rdx);
}

inline GraphicsSite dcb_site(cpu::Engine& engine, const loader::Binding& binding, uint64_t submit,
                             uint64_t bias, uint64_t low, uint64_t high) {
    auto site = agc_submit_dcb(engine, binding, submit, bias + 0x226bf);
    site.ranges = [read = std::move(site.ranges), &memory = engine.memory(), bias, low, high,
                   submit](const cpu::Registers& args) {
        auto reject = [&](const char* reason, uint64_t address, size_t size) {
            gpu::Error e{reason, 0, address, size, "metadata"};
            e.submit_pc = submit;
            e.queue_id = 1;
            e.draw_index = 0;
            throw e;
        };
        if (!verify_dcb_slot(memory, bias, submit))
            reject("invalid_dcb_slot", bias + dcb_slot_offset, 8);
        if (!verify_dcb_frame(memory, args, bias, low, high))
            reject("invalid_dcb_frame", args.rsp, 104);
        return read(args);
    };
    return site;
}
}
