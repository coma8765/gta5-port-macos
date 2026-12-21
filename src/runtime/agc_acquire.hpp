#pragma once
#include "runtime/agc_queue.hpp"
#include "runtime/agc_scratch.hpp"

#include <algorithm>
#include <array>

namespace ps5::runtime {
// claimore22/ps5rs 6122a08e05bebf74f997358fa6ed3138e11fedeb,
// data/stubs/by_library/libSceAgc.txt:25.
inline constexpr auto acquire_nid = "57labkp+rSQ";
inline bool acquire_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", acquire_nid);
}

// Snapshot the checked allocation at scratch copy. The guest advances up
// past the template before patching it. Each acquire appends eight dwords.
class AcquireBuffer {
    uint64_t dcb{};
    std::array<uint64_t, 4> expected{};

public:
    void pin(cpu::Engine& engine, uint64_t buffer) {
        std::array<uint8_t, sizeof(expected)> bytes{};
        if (dcb || !buffer || engine.memory().read(buffer, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_acquire_allocation");
        expected = std::bit_cast<decltype(expected)>(bytes);
        if (expected[2] > UINT64_MAX - sizeof(scratch_words))
            throw std::runtime_error("invalid_acquire_cursor");
        expected[2] += sizeof(scratch_words);
        dcb = buffer;
    }

    void verify(cpu::Engine& engine, uint64_t buffer) const {
        std::array<uint8_t, sizeof(expected)> bytes{};
        if (!dcb || buffer != dcb || engine.memory().read(buffer, bytes) != cpu::CopyResult::ok ||
            bytes != std::bit_cast<decltype(bytes)>(expected))
            throw std::runtime_error("changed_acquire_buffer");
    }

    void appended(bool range) {
        if (range) expected[2] += 8 * sizeof(uint32_t);
        else dcb = 0;
    }
};

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbFlow/src/Memory.cpp:13-19 and Command/src/Memory.cpp:10-19.
// Record the two observed ACQUIRE_MEM forms. The caller supplies the aligned
// NOP label for a range acquire and zero for the subsequent global acquire.
inline uint64_t agc_acquire(cpu::Engine& engine, const cpu::Registers& args, uint64_t label,
                            bool surface = false) {
    std::array<uint8_t, 4> poll{};
    if (!args.rsp || args.rsp > UINT64_MAX - 12 ||
        engine.memory().read(args.rsp + 8, poll) != cpu::CopyResult::ok ||
        std::bit_cast<uint32_t>(poll) != 0x190)
        throw std::runtime_error("invalid_agc_acquire_poll");

    using Packet = std::array<uint32_t, 8>;
    if (label) {
        if (args.rsi != 1 || args.rdx || args.rcx != 0x9000 || args.r8 != label || args.r9 != 32 ||
            label % 8 || label > (1ull << 48) - 32 || !engine.gpu_readable(label, 32))
            throw std::runtime_error("invalid_agc_acquire_range");
        // The packet counts all 256-byte blocks touched by the label range.
        const auto blocks = uint32_t(((label & 255) + 32 + 255) >> 8);
        return append_agc_packet(engine, args.rdi, Packet{0xc0065800, 0x80000000, blocks, 0,
            uint32_t(label >> 8), uint32_t(label >> 40), 0x19, 0x9000});
    }
    // Surface synchronization omits the third event and uses a narrower global cache mask.
    const uint32_t mask = surface ? 0x320 : 0xc3a1;
    if (args.rsi || args.rdx != 0x7fc0 || args.rcx != mask || args.r8 != 0x100 || args.r9 != UINT64_MAX)
        throw std::runtime_error("invalid_agc_acquire_global");
    // Whole range starts at block 1 and spans ((1 << 40) - 1) - 1 blocks.
    return append_agc_packet(engine, args.rdi, Packet{0xc0065800, 0x7fc0, 0xfffffffe, 0xff,
        1, 0, 0x19, mask});
}

inline std::array<uint32_t, 8> acquire_mem_packet(uint32_t engine, uint32_t cb_db_op,
        uint32_t gcr_control, uint64_t requested, uint64_t size, uint32_t poll_cycles) {
    using Packet = std::array<uint32_t, 8>;
    constexpr uint64_t last_page = (1ull << 40) - 1;
    const bool whole_range = (cb_db_op & 0x04004000u) != 0;
    const auto page = whole_range ? uint64_t{1} : requested >> 8;
    const auto low = requested & 0xff;
    const auto blocks = !whole_range && size <= (last_page << 8) - low
        ? (size + low + 0xff) >> 8
        : page < last_page ? last_page - page : 0;
    const auto control = (engine & 1u) << 31 | (cb_db_op & 0x06007fc0u);
    const auto gcr = (gcr_control & 0x7ffffu) | ((gcr_control & 0x4000u) << 1);
    return Packet{0xc0065800, control,
        static_cast<uint32_t>(blocks), static_cast<uint32_t>(blocks >> 32) & 0xffu,
        static_cast<uint32_t>(page), static_cast<uint32_t>(page >> 32) & 0xffffffu,
        std::min(poll_cycles >> 4, 0xffffu), gcr};
}

// The standalone command path is the generic WriteAcquireMem ABI and has no
// scratch transaction ownership.
inline uint64_t agc_acquire_standalone(cpu::Engine& engine, const cpu::Registers& args) {
    std::array<uint8_t, 4> poll{};
    if (!args.rsp || args.rsp > UINT64_MAX - 12 ||
        engine.memory().read(args.rsp + 8, poll) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_acquire_poll");
    return append_agc_packet(engine, args.rdi, acquire_mem_packet(uint32_t(args.rsi), uint32_t(args.rdx),
        uint32_t(args.rcx), args.r8, args.r9, std::bit_cast<uint32_t>(poll)));
}
}
