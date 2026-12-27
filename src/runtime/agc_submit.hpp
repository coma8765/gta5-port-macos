#pragma once

#include "runtime/agc_submission.hpp"
#include "runtime/generated_startup.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgcDriver.c
inline constexpr auto submit_dcb_nid = "UglJIZjGssM";
inline constexpr auto agc_suspend_point_nid = "h9z6+0hEydk";

inline bool agc_suspend_point_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", agc_suspend_point_nid);
}

inline bool submit_dcb_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgcDriver.prx", submit_dcb_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/SceTypes.hpp:2439-2444
// and prx/libSceAgcDriver/Submit/src/Dcb.cpp:160-163. SubmitDcb takes one
// Packet pointer and uses guest queue zero, represented by PS5S queue one.
inline SubmissionRanges read_submit_dcb(cpu::Engine& engine, uint64_t trap_pc,
                                        const cpu::Registers& args) {
    constexpr gpu::Word queue = 1;
    auto error = [=](const char* reason, uint64_t address, size_t bytes) {
        gpu::Error e{reason, 0, address, bytes, "metadata"};
        e.queue_id = queue;
        e.draw_index = 0;
        e.submit_pc = trap_pc;
        return e;
    };
    struct Packet {
        uint64_t address;
        uint32_t dwords;
        uint8_t flags, padding[3];
    };
    static_assert(sizeof(Packet) == 16 && std::endian::native == std::endian::little);
    std::array<uint8_t, sizeof(Packet)> bytes{};
    if (!args.rdi || args.rdi % alignof(Packet) || args.rdi > UINT64_MAX - bytes.size() ||
        engine.memory().read(args.rdi, bytes) != cpu::CopyResult::ok)
        throw error("invalid_dcb_descriptor", args.rdi, bytes.size());
    const auto p = std::bit_cast<Packet>(bytes);
    if (p.flags)
        throw error("unsupported_dcb_flags", args.rdi, bytes.size());
    const uint64_t length = uint64_t{p.dwords} * sizeof(gpu::Word);
    if (!p.address || p.address % sizeof(gpu::Word) || !p.dwords ||
        p.dwords > gpu::max_submission_words || length > UINT64_MAX - p.address ||
        !engine.gpu_readable(p.address, length))
        throw error("invalid_dcb_range", p.address, length);
    // snapshot_submission owns the checked payload read. No padding,
    // shader pointers, resource references or completion are inferred.
    return SubmissionRanges{queue, {p.address, length}, {}, {}, {}};
}

// The startup owner supplies the verified CALL continuation. run_prepared
// checks its saved value, the trap and binding identity before invoking ranges.
inline GraphicsSite agc_submit_dcb(cpu::Engine& engine, const loader::Binding& binding,
                                  uint64_t trap_pc, uint64_t return_pc) {
    if (!return_pc || !submit_dcb_binding(binding, trap_pc))
        throw std::invalid_argument("invalid_submit_dcb_site");
    return {trap_pc, return_pc, &binding, [&engine, trap_pc](const cpu::Registers& args) {
        return read_submit_dcb(engine, trap_pc, args);
    }};
}
}
